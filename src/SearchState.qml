// Where the photos would be when a search has none to show (#465): why, and what to do about it.
// Loaded by Main.qml for as long as that is so.

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ColumnLayout {
    id: root
    objectName: "searchState"

    property string problem: ""
    property string person: ""
    property var themeObj: null
    property string languageKey: "en"
    property var backendRef: null
    signal diagnosticsRequested()
    signal indexRequested(string kind)

    readonly property color fg: themeObj ? themeObj.foreground : "white"
    readonly property color muted: themeObj ? (themeObj.colors.muted || themeObj.foreground) : "gray"
    readonly property bool needsSetup: ["no-index", "other-version", "no-runtime"].includes(problem)
    readonly property bool needsIndex: needsSetup || problem === "no-text" || problem === "no-faces" || problem === "not-indexed"
    // "" when the index is only made when asked for; else AutoIndex.state.
    readonly property string autoState: !backendRef || backendRef.autoIndex.state === "off" ? "" : backendRef.autoIndex.state
    readonly property bool showsCommand: needsIndex && autoState === ""
    // (Of one photo that isn't indexed yet the heading says so, whatever goes on; the rest is below it.)
    readonly property string shownProblem: !needsIndex || problem === "not-indexed" ? problem
        : autoState === "" ? (action.running ? "auto-working" : problem)
        : autoState === "failed" && backendRef.autoIndex.failure === "" ? "no-uv"
        : action.why !== "" ? "auto-held"
        : autoState === "idle" && action.waitingFor === "" ? problem // nothing was left to do, and still
        : "auto-working"
    // What more photos would help with: also when nothing matches, as not all may have been looked at.
    readonly property string kind: {
        if (problem === "no-text" || problem === "no-faces")
            return problem.slice(3)
        const chips = problem === "" && backendRef ? backendRef.search.chips.map(chip => chip.kind) : []
        return chips.includes("words") ? "text" : chips.includes("person") ? "faces" : ""
    }
    readonly property string onlyPerson: {
        const chips = problem === "" && backendRef && backendRef.search.text === "" ? backendRef.search.chips : []
        return chips.length === 1 && chips[0].kind === "person" ? chips[0].label : ""
    }
    readonly property string absentPlace: problem === "" && backendRef ? backendRef.search.absentPlace : ""
    readonly property string heading: {
        const _lang = root.languageKey
        switch (root.shownProblem) {
        case "": return root.absentPlace !== "" ? qsTr("No photos with a location in %1").arg(root.absentPlace) : qsTr("No photos match")
        case "auto-working": return qsTr("Indexing…")
        case "auto-held": return qsTr("Search isn’t ready yet")
        case "no-index": return qsTr("Your photos aren’t indexed yet")
        case "other-version": return qsTr("Your photos need indexing again after an update")
        case "no-text": return qsTr("Your photos haven’t been indexed for text yet")
        case "no-faces": return qsTr("Your photos haven’t been indexed for faces yet")
        case "not-indexed": return qsTr("This photo isn’t indexed yet")
        case "no-picture": return qsTr("Can’t recognize %1 yet").arg(root.person)
        case "no-uv": return qsTr("Search needs uv")
        case "no-runtime": return qsTr("Search needs to be set up again")
        case "sample-library": return qsTr("The sample library can’t be searched by content")
        default: return qsTr("Couldn’t search your photos")
        }
    }
    readonly property string explanation: {
        const _lang = root.languageKey
        switch (root.shownProblem) {
        case "auto-working": return qsTr("Chitra is indexing your photos. You can keep using it meanwhile, and your photos stay on this computer.")
        case "auto-held": return action.why
        case "": {
            const none = root.onlyPerson !== "" ? qsTr("%1 wasn’t found in any photo indexed so far.").arg(root.onlyPerson)
                                                : qsTr("Try other words, or remove a part of the search.")
            return root.kind !== "" && action.why !== "" ? none + "\n" + action.why : none // not all were looked at
        }
        case "no-index": return qsTr("Chitra indexes your photos once, so you can search by what’s in them. Your photos stay on this computer.")
        case "other-version": return qsTr("Your photos stay on this computer.")
        case "no-text":
        case "no-faces": return qsTr("Your photos stay on this computer.")
        case "not-indexed": return action.why
        case "no-picture": return qsTr("Chitra needs this person’s face picture from iCloud. It arrives as your library syncs.")
        case "no-uv": return qsTr("Chitra indexes your photos with uv, a free tool that isn’t installed yet. Install it with your package manager, then try again.")
        case "no-runtime": return qsTr("Some search files are missing and need to be downloaded again.")
        case "sample-library": return qsTr("Try a date, a place, an album or a type such as videos. In your own library, you can also search by what’s in your photos.")
        default: return qsTr("Try again. If it keeps happening, see Diagnostics for details.")
        }
    }

    spacing: 14

    Label {
        objectName: "searchStateTitle"
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.Wrap
        textFormat: Text.PlainText
        text: root.heading
        font.pixelSize: 20
        font.bold: true
        color: root.fg
    }

    Label {
        objectName: "searchStateText"
        visible: text !== ""
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.Wrap
        textFormat: Text.PlainText
        text: root.explanation
        color: root.muted
    }

    IndexAction {
        id: action
        visible: possible && (root.needsIndex || root.kind !== "")
        Layout.alignment: Qt.AlignHCenter
        namePrefix: "searchState"
        backendRef: root.backendRef
        themeObj: root.themeObj
        languageKey: root.languageKey
        setup: root.needsSetup
        needed: root.needsIndex
        onRequested: root.indexRequested(root.kind)
    }

    Label {
        visible: root.showsCommand && !action.running // which would only say so
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.Wrap
        text: qsTr("Or run this in a terminal:")
        font.pixelSize: 12
        color: root.muted
    }

    CommandBox {
        visible: root.showsCommand && !action.running
        Layout.alignment: Qt.AlignHCenter
        namePrefix: "searchState"
        themeObj: root.themeObj
    }

    // A button, which Tab reaches from the search field too, where D is a letter.
    AbstractButton {
        id: diagnosticsButton
        objectName: "searchStateDiagnostics"
        visible: root.problem === "failed"
        Layout.alignment: Qt.AlignHCenter
        focusPolicy: Qt.TabFocus
        text: qsTr("Diagnostics")
        Accessible.role: Accessible.Button
        Accessible.name: text
        Keys.onReturnPressed: clicked()
        Keys.onEnterPressed: clicked()
        onClicked: root.diagnosticsRequested()
        contentItem: Label {
            text: diagnosticsButton.text
            font.pixelSize: 13
            font.underline: diagnosticsButton.hovered || diagnosticsButton.activeFocus
            color: root.themeObj ? root.themeObj.accent : "white"
        }
    }

    Label {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.Wrap
        objectName: "searchStateEscape"
        text: root.backendRef && root.backendRef.searchFromPeople ? qsTr("Press Esc to go back to People.") : qsTr("Press Esc to go back to your photos.")
        font.pixelSize: 12
        color: root.muted
    }
}

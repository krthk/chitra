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
    readonly property bool needsIndex: needsSetup || problem === "no-text" || problem === "no-faces"
    // "" when the index is only made when asked for; else AutoIndex.state.
    readonly property string autoState: !backendRef || backendRef.autoIndex.state === "off" ? "" : backendRef.autoIndex.state
    readonly property bool showsCommand: needsIndex && autoState === ""
    readonly property string shownProblem: !needsIndex || autoState === "" ? problem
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
    readonly property string heading: {
        const _lang = root.languageKey
        switch (root.shownProblem) {
        case "": return qsTr("No photos match")
        case "auto-working": return qsTr("Search is being prepared")
        case "auto-held": return qsTr("Search isn’t ready yet")
        case "no-index": return qsTr("Search isn’t set up yet")
        case "other-version": return qsTr("The search index is from another version of Chitra")
        case "no-text": return qsTr("The text in your photos hasn’t been read yet")
        case "no-faces": return qsTr("Your photos haven’t been checked for faces yet")
        case "no-picture": return qsTr("Can’t recognize %1 yet").arg(root.person)
        case "no-uv": return qsTr("Search needs uv")
        case "no-runtime": return qsTr("Search needs to be set up again")
        case "sample-library": return qsTr("The sample library can’t be searched by what is in the photos")
        default: return qsTr("The search didn’t work")
        }
    }
    readonly property string explanation: {
        const _lang = root.languageKey
        switch (root.shownProblem) {
        case "auto-working": return qsTr("Chitra looks at each photo once, on this computer. You can go on using it meanwhile, and nothing leaves it.")
        case "auto-held": return action.why
        case "": {
            const none = root.onlyPerson !== "" ? qsTr("Chitra didn’t recognize %1 in any photo it has looked at.").arg(root.onlyPerson)
                                                : qsTr("Try other words, or remove a part of the search.")
            return root.kind !== "" && action.why !== "" ? none + "\n" + action.why : none // not all were looked at
        }
        case "no-index": return qsTr("To find photos by what is in them, Chitra looks at each one once, on this computer. Nothing leaves it.")
        case "other-version": return qsTr("Chitra has to look at your photos again, on this computer.")
        case "no-text":
        case "no-faces": return qsTr("This happens on this computer, and nothing leaves it.")
        case "no-picture": return qsTr("Chitra goes by the pictures of a face that iCloud keeps, and has none here. They arrive as your library syncs.")
        case "no-uv": return qsTr("Chitra looks at your photos with a tool called uv, which isn’t installed. Install it with your package manager, then search again.")
        case "no-runtime": return qsTr("Some of what it runs on is missing, and has to be downloaded again.")
        case "sample-library": return qsTr("Try a date, a place, an album or a kind such as videos. In your own library you can also search for what is in the photos.")
        default: return qsTr("Try again. If it keeps happening, the log says why.")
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

    // A button: the keyboard is in the search field, where D is a letter.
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

// Where the photos would be when a search has none to show (#465): why, and what to do about it.
// Loaded by Main.qml for as long as that is so.

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ColumnLayout {
    id: root
    objectName: "searchState"

    readonly property string indexCommand: "chitra index"
    property string problem: ""
    property string person: ""
    property var themeObj: null
    property string languageKey: "en"
    signal diagnosticsRequested()

    readonly property color fg: themeObj ? themeObj.foreground : "white"
    readonly property color muted: themeObj ? (themeObj.colors.muted || themeObj.foreground) : "gray"
    readonly property color line: themeObj ? themeObj.colors.selection : "#333"
    readonly property bool showsCommand: ["no-index", "other-version", "no-text", "no-faces", "no-runtime"].includes(problem)
    readonly property string heading: {
        const _lang = root.languageKey
        switch (root.problem) {
        case "": return qsTr("No photos match")
        case "no-index": return qsTr("Search isn’t set up yet")
        case "other-version": return qsTr("The search index is from another version of Chitra")
        case "no-text": return qsTr("The text in your photos hasn’t been read yet")
        case "no-faces": return qsTr("Your photos haven’t been checked for faces yet")
        case "no-picture": return qsTr("Can’t recognize %1 yet").arg(root.person)
        case "no-uv": return qsTr("Search needs uv")
        case "no-runtime": return qsTr("Search needs to be set up again")
        case "sample-library": return qsTr("The sample library can only be searched by date")
        default: return qsTr("The search didn’t work")
        }
    }
    readonly property string explanation: {
        const _lang = root.languageKey
        switch (root.problem) {
        case "": return qsTr("Try other words, or remove a part of the search.")
        case "no-index": return qsTr("To find photos by what is in them, Chitra looks at each one once, on this computer. Nothing leaves it. To start, run this in a terminal:")
        case "other-version": return qsTr("To update it, run this in a terminal:")
        case "no-text":
        case "no-faces": return qsTr("This happens on this computer, and nothing leaves it. To start, run this in a terminal:")
        case "no-picture": return qsTr("Chitra goes by the pictures of a face that iCloud keeps, and has none here. They arrive as your library syncs.")
        case "no-uv": return qsTr("Chitra looks at your photos with a tool called uv, which isn’t installed. Install it with your package manager, then search again.")
        case "no-runtime": return qsTr("Some of what it runs on is missing. To download it again, run this in a terminal:")
        case "sample-library": return qsTr("Try a year, or a month and a year. In your own library you can also search for what is in the photos.")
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

    Rectangle {
        visible: root.showsCommand
        Layout.alignment: Qt.AlignHCenter
        implicitWidth: commandRow.implicitWidth + 20
        implicitHeight: 36
        radius: Math.min(6, root.themeObj ? root.themeObj.radius : 6)
        color: root.themeObj ? (root.themeObj.colors.lighter_background || root.themeObj.background) : "black"
        border.width: 1
        border.color: root.line

        RowLayout {
            id: commandRow
            anchors.centerIn: parent
            spacing: 12
            LayoutMirroring.enabled: false // a command reads left to right
            LayoutMirroring.childrenInherit: true

            TextEdit {
                id: command
                objectName: "searchStateCommand"
                readOnly: true
                activeFocusOnPress: false // the keyboard stays with the search
                text: root.indexCommand
                font.family: "monospace"
                font.pixelSize: 13
                color: root.fg
                Accessible.role: Accessible.StaticText
                Accessible.name: text
            }
            AbstractButton {
                id: copyButton
                objectName: "searchStateCopy"
                property bool copied: false
                focusPolicy: Qt.TabFocus
                text: copied ? qsTr("Copied") : qsTr("Copy")
                Accessible.role: Accessible.Button
                Accessible.name: text
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                onClicked: {
                    command.selectAll()
                    command.copy()
                    command.deselect()
                    copied = true
                }
                contentItem: Label {
                    text: copyButton.text
                    font.pixelSize: 13
                    font.underline: copyButton.hovered || copyButton.activeFocus
                    color: root.themeObj ? root.themeObj.accent : "white"
                }
            }
        }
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
        text: qsTr("Press Esc to go back to your photos.")
        font.pixelSize: 12
        color: root.muted
    }
}

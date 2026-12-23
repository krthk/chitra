// A command to run in a terminal, with a button that copies it. For what `chitra index` has to
// do first (SearchState, PeopleView).

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Rectangle {
    id: root

    property string commandText: "chitra index"
    property var themeObj: null
    property string namePrefix: ""

    implicitWidth: commandRow.implicitWidth + 20
    implicitHeight: 36
    radius: Math.min(6, themeObj ? themeObj.radius : 6)
    color: themeObj ? (themeObj.colors.lighter_background || themeObj.background) : "black"
    border.width: 1
    border.color: themeObj ? themeObj.colors.selection : "#333"

    RowLayout {
        id: commandRow
        anchors.centerIn: parent
        spacing: 12
        LayoutMirroring.enabled: false // a command reads left to right
        LayoutMirroring.childrenInherit: true

        TextEdit {
            id: command
            objectName: root.namePrefix + "Command"
            readOnly: true
            activeFocusOnPress: false // the keyboard stays where it is
            text: root.commandText
            font.family: "monospace"
            font.pixelSize: 13
            color: root.themeObj ? root.themeObj.foreground : "white"
            Accessible.role: Accessible.StaticText
            Accessible.name: text
        }
        AbstractButton {
            id: copyButton
            objectName: root.namePrefix + "Copy"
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

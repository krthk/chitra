// Asks for an album's new name, loaded by Main.qml on first open.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ColumnLayout {
    id: root
    objectName: "renameAlbumSheet"

    readonly property alias name: nameField.text
    property string shown: "" // the name it opened with, as the field has it
    readonly property bool canRename: name !== shown && Boolean(backend.albumPicker?.titleOk(name))

    signal confirmed()
    signal cancelled()

    function reset(title: string) {
        nameField.text = title
        shown = nameField.text // the field may have shortened it
        nameField.selectAll()
        nameField.forceActiveFocus(Qt.TabFocusReason)
    }

    spacing: 12

    TextField {
        id: nameField
        objectName: "renameAlbumName"
        Layout.fillWidth: true
        placeholderText: qsTr("Album name")
        maximumLength: 255
        selectByMouse: true
        Accessible.name: qsTr("Album name")
        onAccepted: if (root.canRename) root.confirmed()
    }

    SheetButtonRow {
        SecondaryButton {
            objectName: "renameAlbumCancelButton"
            text: qsTr("Cancel")
            onClicked: root.cancelled()
        }
        PrimaryButton {
            objectName: "renameAlbumConfirmButton"
            text: qsTr("Rename")
            enabled: root.canRename
            opacity: enabled ? 1 : 0.5
            onClicked: root.confirmed()
        }
    }
}

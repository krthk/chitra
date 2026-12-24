// What goes to iCloud and into which new album, loaded by Main.qml on first open.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ColumnLayout {
    id: root
    objectName: "uploadConfirmSheet"

    property bool rightToLeft: false
    signal cancelled()

    function reset() {
        if (uploadConfirmAlbumName.visible) {
            uploadConfirmAlbumName.text = backend.uploads.confirmAlbumName
            uploadConfirmAlbumName.selectAll()
            uploadConfirmAlbumName.forceActiveFocus(Qt.TabFocusReason)
        } else {
            uploadConfirmAddButton.forceActiveFocus(Qt.TabFocusReason)
        }
    }
    function add() {
        if (uploadConfirmAddButton.enabled)
            backend.uploads.confirm(true, uploadConfirmAlbumName.visible ? uploadConfirmAlbumName.text : "")
    }

    spacing: 12
    LayoutMirroring.enabled: root.rightToLeft
    LayoutMirroring.childrenInherit: true
    Label {
        objectName: "uploadConfirmText"
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 13
        font.bold: true
        textFormat: Text.PlainText
        text: backend.uploads.confirmText
    }
    // A new album is named here, before anything is made in iCloud (#237).
    TextField {
        id: uploadConfirmAlbumName
        objectName: "uploadConfirmAlbumName"
        visible: backend.uploads.confirmAlbumName !== ""
        Layout.fillWidth: true
        placeholderText: qsTr("Album name")
        maximumLength: 255
        selectByMouse: true
        Accessible.name: qsTr("Album name")
        onAccepted: root.add()
    }
    Label {
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 13
        color: theme.colors.muted || theme.foreground
        textFormat: Text.PlainText
        text: qsTr("They upload to your iCloud Photos library and appear on your devices. The files on this computer stay where they are.")
    }
    RowLayout {
        Layout.fillWidth: true
        Layout.topMargin: 4
        spacing: 10
        Item { Layout.fillWidth: true }
        SecondaryButton {
            objectName: "uploadConfirmCancelButton"
            text: qsTr("Cancel")
            focusPolicy: Qt.StrongFocus
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            onClicked: root.cancelled()
        }
        PrimaryButton {
            id: uploadConfirmAddButton
            objectName: "uploadConfirmAddButton"
            text: qsTr("Add")
            enabled: !uploadConfirmAlbumName.visible || uploadConfirmAlbumName.text.trim() !== ""
            focusPolicy: Qt.StrongFocus
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            onClicked: root.add()
        }
    }
}

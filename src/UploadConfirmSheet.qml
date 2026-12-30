// What goes to iCloud and into which new album or Shared Album, loaded by Main.qml on first open.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ColumnLayout {
    id: root
    objectName: "uploadConfirmSheet"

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
    SheetText {
        objectName: "uploadConfirmText"
        font.bold: true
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
    SheetText {
        objectName: "uploadConfirmDetail"
        color: theme.colors.muted
        text: backend.uploads.confirmPost
            ? qsTr("They’re also added to your iCloud Photos library.")
            : qsTr("They upload to your iCloud Photos library and appear on your devices. The files on this computer stay where they are.")
    }
    // As the sheet that posts photos of the library says it (#670).
    SheetText {
        id: uploadConfirmAudience
        objectName: "uploadConfirmAudience"
        visible: backend.uploads.confirmPost
        text: qsTr("Everyone in this album will see them.")
    }
    SheetText {
        id: uploadConfirmLocation
        objectName: "uploadConfirmLocation"
        visible: backend.uploads.confirmPost
        text: qsTr("The location saved in a photo is shared with it.")
    }
    SheetButtonRow {
        SecondaryButton {
            objectName: "uploadConfirmCancelButton"
            text: qsTr("Cancel")
            onClicked: root.cancelled()
        }
        PrimaryButton {
            id: uploadConfirmAddButton
            objectName: "uploadConfirmAddButton"
            text: backend.uploads.confirmPost ? qsTr("Post") : qsTr("Add")
            Accessible.description: backend.uploads.confirmPost ? uploadConfirmAudience.text + "\n" + uploadConfirmLocation.text : ""
            enabled: !uploadConfirmAlbumName.visible || uploadConfirmAlbumName.text.trim() !== ""
            onClicked: root.add()
        }
    }
}

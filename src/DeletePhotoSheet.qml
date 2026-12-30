// Confirms moving one photo or video, or a selection, to Recently Deleted, loaded by Main.qml on first open.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts

ColumnLayout {
    id: root
    objectName: "deleteSheet"

    property string filename: ""
    property bool isVideo: false
    property int count: 1 // more than one: a selection
    readonly property bool several: count > 1
    property bool inAlbum: false // one of the user's own is open: they may only want the photo out of it

    signal confirmed()
    signal removeChosen()
    signal cancelled()

    // Cancel has the focus, so Return never deletes anything by itself.
    function focusDefault() {
        deleteCancelButton.forceActiveFocus(Qt.TabFocusReason)
        deleteCancelButton.Accessible.announce(
            root.inAlbum ? deleteDialogText.text + " " + deleteDialogKeeps.text : deleteDialogText.text, Accessible.Assertive)
    }

    spacing: 12

    SheetText {
        id: deleteDialogText
        objectName: "deleteDialogText"
        font.bold: true
        text: root.several
              ? qsTr("Move %Ln photos to Recently Deleted?", "", root.count)
              : root.filename !== ""
              ? qsTr("Move %1 to Recently Deleted?").arg(root.filename)
              : (root.isVideo
                 ? qsTr("Move this video to Recently Deleted?")
                 : qsTr("Move this photo to Recently Deleted?"))
    }

    SheetText {
        color: theme.colors.muted
        text: root.several
              ? qsTr("This removes them from your iCloud Photos library across your devices. You can recover them from Recently Deleted on iCloud.com or an Apple device for 30 days.")
              : qsTr("This removes it from your iCloud Photos library across your devices. You can recover it from Recently Deleted on iCloud.com or an Apple device for 30 days.")
    }

    SheetText {
        id: deleteDialogKeeps
        objectName: "deleteDialogKeeps"
        visible: root.inAlbum
        color: theme.colors.muted
        text: root.several ? qsTr("Remove from Album keeps them in your library.")
                           : qsTr("Remove from Album keeps it in your library.")
    }

    GridLayout {
        id: buttons
        // One below the other where a narrow window has no room for the row.
        readonly property bool stacked: deleteConfirmButton.implicitWidth + deleteCancelButton.implicitWidth + 2 * columnSpacing
                                        + (root.inAlbum ? deleteRemoveButton.implicitWidth + columnSpacing : 0) > root.width
        Layout.fillWidth: true
        Layout.topMargin: 4
        columns: stacked ? 1 : 4
        columnSpacing: 10
        rowSpacing: 8

        Item {
            visible: !buttons.stacked
            Layout.fillWidth: true
        }

        SecondaryButton {
            id: deleteConfirmButton
            objectName: "deleteConfirmButton"
            Layout.fillWidth: buttons.stacked
            text: qsTr("Delete")
            Accessible.description: root.several ? "" : qsTr("Moves this item to iCloud Recently Deleted")
            textColor: theme.colors.red
            onClicked: root.confirmed()
        }

        SecondaryButton {
            id: deleteRemoveButton
            objectName: "deleteRemoveButton"
            Layout.fillWidth: buttons.stacked
            visible: root.inAlbum
            enabled: backend.canAlbums
            text: qsTr("Remove from Album")
            onClicked: root.removeChosen()
        }

        PrimaryButton {
            id: deleteCancelButton
            objectName: "deleteCancelButton"
            Layout.fillWidth: buttons.stacked
            text: qsTr("Cancel")
            Accessible.description: root.several ? "" : qsTr("Keeps this item in your library")
            onClicked: root.cancelled()
        }
    }
}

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
    property bool isBurst: false // all of them are one burst stack, which has one tile in the grid
    property int foldedCount: 0 // those of them that go if its top photo is kept: no favorite, nor one the user picked
    readonly property bool keepsOthers: isBurst && foldedCount > 0 && foldedCount < count - 1
    property bool hasBursts: false // a selection with such stacks
    property bool inAlbum: false // one of the user's own is open: they may only want the photo out of it

    signal confirmed()
    signal keepTopChosen()
    signal removeChosen()
    signal cancelled()

    // Cancel has the focus, so Return never deletes anything by itself.
    function focusDefault() {
        deleteCancelButton.forceActiveFocus(Qt.TabFocusReason)
        deleteCancelButton.Accessible.announce(
            root.inAlbum ? deleteDialogText.text + " " + deleteDialogKeeps.text
            : root.hasBursts ? deleteDialogText.text + " " + deleteDialogBursts.text
            : root.keepsOthers ? deleteDialogText.text + " " + deleteDialogKeepsOthers.text : deleteDialogText.text, Accessible.Assertive)
    }

    spacing: 12

    SheetText {
        id: deleteDialogText
        objectName: "deleteDialogText"
        font.bold: true
        text: root.isBurst
              ? qsTr("Move this burst of %Ln photos to Recently Deleted?", "", root.count)
              : root.several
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
        id: deleteDialogBursts
        objectName: "deleteDialogBursts"
        visible: root.hasBursts
        color: theme.colors.muted
        text: qsTr("This includes every photo of the bursts you selected.")
    }

    SheetText {
        id: deleteDialogKeepsOthers
        objectName: "deleteDialogKeepsOthers"
        visible: root.keepsOthers
        color: theme.colors.muted
        text: qsTr("Keep Only Top Photo also keeps your favorites and the photos you picked.")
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
                                        + (root.inAlbum ? deleteRemoveButton.implicitWidth + columnSpacing : 0)
                                        + (root.foldedCount > 0 && root.isBurst ? deleteKeepTopButton.implicitWidth + columnSpacing : 0) > root.width
        Layout.fillWidth: true
        Layout.topMargin: 4
        columns: stacked ? 1 : 5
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
            text: root.isBurst ? qsTr("Delete All %Ln", "", root.count) : qsTr("Delete")
            Accessible.description: root.several ? "" : qsTr("Moves this item to iCloud Recently Deleted")
            textColor: theme.colors.red
            onClicked: root.confirmed()
        }

        SecondaryButton {
            id: deleteKeepTopButton
            objectName: "deleteKeepTopButton"
            Layout.fillWidth: buttons.stacked
            visible: root.isBurst && root.foldedCount > 0
            text: qsTr("Keep Only Top Photo")
            onClicked: root.keepTopChosen()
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

// Confirms moving one photo or video, or a selection, to Recently Deleted, loaded by Main.qml on first open.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ColumnLayout {
    id: root
    objectName: "deleteSheet"

    property bool rightToLeft: false
    property string filename: ""
    property bool isVideo: false
    property int count: 1 // more than one: a selection
    readonly property bool several: count > 1

    signal confirmed()
    signal cancelled()

    // Cancel has the focus, so Return never deletes anything by itself.
    function focusDefault() {
        deleteCancelButton.forceActiveFocus(Qt.TabFocusReason)
        deleteCancelButton.Accessible.announce(deleteDialogText.text, Accessible.Assertive)
    }

    spacing: 12
    LayoutMirroring.enabled: root.rightToLeft
    LayoutMirroring.childrenInherit: true

    Label {
        id: deleteDialogText
        objectName: "deleteDialogText"
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 13
        font.bold: true
        textFormat: Text.PlainText
        text: root.several
              ? qsTr("Move %Ln photos to Recently Deleted?", "", root.count)
              : root.filename !== ""
              ? qsTr("Move %1 to Recently Deleted?").arg(root.filename)
              : (root.isVideo
                 ? qsTr("Move this video to Recently Deleted?")
                 : qsTr("Move this photo to Recently Deleted?"))
    }

    Label {
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 13
        color: theme.colors.muted || theme.foreground
        textFormat: Text.PlainText
        text: root.several
              ? qsTr("This removes them from your iCloud Photos library across your devices. You can recover them from Recently Deleted on iCloud.com or an Apple device for 30 days.")
              : qsTr("This removes it from your iCloud Photos library across your devices. You can recover it from Recently Deleted on iCloud.com or an Apple device for 30 days.")
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.topMargin: 4
        spacing: 10

        Item { Layout.fillWidth: true }

        SecondaryButton {
            id: deleteConfirmButton
            objectName: "deleteConfirmButton"
            text: qsTr("Delete")
            Accessible.description: root.several ? "" : qsTr("Moves this item to iCloud Recently Deleted")
            focusPolicy: Qt.StrongFocus
            contentItem: Label {
                textFormat: Text.PlainText
                text: deleteConfirmButton.text
                font: deleteConfirmButton.font
                color: theme.colors.red || theme.accent
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                elide: Text.ElideRight
            }
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            onClicked: root.confirmed()
        }

        PrimaryButton {
            id: deleteCancelButton
            objectName: "deleteCancelButton"
            text: qsTr("Cancel")
            Accessible.description: root.several ? "" : qsTr("Keeps this item in your library")
            focusPolicy: Qt.StrongFocus
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            onClicked: root.cancelled()
        }
    }
}

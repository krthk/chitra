// Confirms deleting one of the user's albums, loaded by Main.qml on first open.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ColumnLayout {
    id: root
    objectName: "deleteAlbumSheet"

    property bool rightToLeft: false
    property string albumTitle: ""

    signal confirmed()
    signal cancelled()

    // Cancel has the focus, so Return never deletes anything by itself.
    function focusDefault() {
        deleteAlbumCancelButton.forceActiveFocus(Qt.TabFocusReason)
        deleteAlbumCancelButton.Accessible.announce(deleteAlbumText.text + " " + deleteAlbumDetail.text, Accessible.Assertive)
    }

    spacing: 12
    LayoutMirroring.enabled: root.rightToLeft
    LayoutMirroring.childrenInherit: true

    Label {
        id: deleteAlbumText
        objectName: "deleteAlbumText"
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        maximumLineCount: 4 // a title can be thousands of characters long
        elide: Text.ElideRight
        font.pixelSize: 13
        font.bold: true
        textFormat: Text.PlainText
        text: qsTr("Delete “%1”?").arg(root.albumTitle !== "" ? root.albumTitle : qsTr("Untitled Album"))
    }

    Label {
        id: deleteAlbumDetail
        objectName: "deleteAlbumDetail"
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 13
        color: theme.colors.muted || theme.foreground
        textFormat: Text.PlainText
        text: qsTr("Its photos stay in your library. The album is removed from all your devices, and this can’t be undone.")
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.topMargin: 4
        spacing: 10

        Item { Layout.fillWidth: true }

        SecondaryButton {
            id: deleteAlbumConfirmButton
            objectName: "deleteAlbumConfirmButton"
            text: qsTr("Delete")
            focusPolicy: Qt.StrongFocus
            contentItem: Label {
                textFormat: Text.PlainText
                text: deleteAlbumConfirmButton.text
                font: deleteAlbumConfirmButton.font
                color: theme.colors.red || theme.accent
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                elide: Text.ElideRight
            }
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            onClicked: root.confirmed()
            onDoubleClicked: {} // it can come up under a double click on Delete Album…
        }

        PrimaryButton {
            id: deleteAlbumCancelButton
            objectName: "deleteAlbumCancelButton"
            text: qsTr("Cancel")
            focusPolicy: Qt.StrongFocus
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            onClicked: root.cancelled()
        }
    }
}

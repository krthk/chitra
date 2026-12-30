// Confirms deleting one of the user's albums, loaded by Main.qml on first open.

import QtQuick

QuestionSheet {
    id: root
    objectName: "deleteAlbumSheet"

    property string albumTitle: ""

    announcement: deleteAlbumText.text + " " + deleteAlbumDetail.text
    confirmButton {
        objectName: "deleteAlbumConfirmButton"
        text: qsTr("Delete")
        textColor: theme.colors.red
    }
    cancelButton.objectName: "deleteAlbumCancelButton"

    SheetText {
        id: deleteAlbumText
        objectName: "deleteAlbumText"
        maximumLineCount: 4 // a title can be thousands of characters long
        elide: Text.ElideRight
        font.bold: true
        text: qsTr("Delete “%1”?").arg(root.albumTitle !== "" ? root.albumTitle : qsTr("Untitled Album"))
    }

    SheetText {
        id: deleteAlbumDetail
        objectName: "deleteAlbumDetail"
        color: theme.colors.muted
        text: qsTr("Its photos stay in your library. The album is removed from all your devices, and this can’t be undone.")
    }
}

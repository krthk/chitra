// Confirms removing posts from a Shared Album, loaded by Main.qml on first open.

import QtQuick

QuestionSheet {
    id: root
    objectName: "removePostsSheet"

    readonly property var removal: backend.albumRemoval

    announcement: [removePostsText, removePostsDetail, removePostsLeftOut].filter(line => line.visible).map(line => line.text).join(" ")
    confirmButton {
        objectName: "removePostsConfirmButton"
        text: qsTr("Remove")
        textColor: theme.colors.red
    }
    cancelButton.objectName: "removePostsCancelButton"

    SheetText {
        id: removePostsText
        objectName: "removePostsText"
        font.bold: true
        text: qsTr("Remove %Ln photos from “%1” for everyone?", "", root.removal.count).arg(root.removal.title)
    }

    SheetText {
        id: removePostsDetail
        objectName: "removePostsDetail"
        color: theme.colors.muted
        text: qsTr("This can’t be undone. The photos in your library stay.")
    }

    SheetText {
        id: removePostsLeftOut
        objectName: "removePostsLeftOut"
        visible: root.removal.leftOut > 0 // chosen too, but posted by someone else
        color: theme.colors.muted
        text: qsTr("%Ln photos were posted by someone else and stay.", "", root.removal.leftOut)
    }
}

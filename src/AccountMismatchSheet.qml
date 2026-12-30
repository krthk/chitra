// The question of the "different Apple Account" dialog, loaded by Main.qml on first open.

import QtQuick

QuestionSheet {
    id: root
    objectName: "accountSheet"

    property string appleId: ""

    announcement: accountDialogText.text
    confirmButton {
        objectName: "clearLibraryButton"
        text: qsTr("Clear and Continue")
        Accessible.description: qsTr("Removes the old library from this computer")
    }
    cancelButton {
        objectName: "keepLibraryButton"
        Accessible.description: qsTr("Signs out and keeps the old library")
    }

    SheetText {
        id: accountDialogText
        objectName: "accountDialogText"
        text: qsTr("You signed in as %1, but the photos on this computer belong to a different Apple Account. Chitra works with one account at a time.").arg(root.appleId)
    }

    SheetText {
        text: qsTr("Clear and Continue removes the old library, with its downloaded photos and videos, from this computer. Nothing is deleted from iCloud.")
    }

    SheetText {
        text: qsTr("Cancel signs you out and keeps the old library, so you can still browse it offline.")
    }
}

// The question of the "different Apple Account" dialog, loaded by Main.qml on first open.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ColumnLayout {
    id: root
    objectName: "accountSheet"

    property bool rightToLeft: false
    property string appleId: ""

    signal clearRequested()
    signal keepRequested()

    // Keeping the library is the default, so Return never deletes anything by itself.
    function focusDefault() {
        keepLibraryButton.forceActiveFocus(Qt.TabFocusReason)
        keepLibraryButton.Accessible.announce(accountDialogText.text, Accessible.Assertive)
    }

    spacing: 12
    LayoutMirroring.enabled: root.rightToLeft
    LayoutMirroring.childrenInherit: true

    Label {
        id: accountDialogText
        objectName: "accountDialogText"
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 13
        textFormat: Text.PlainText
        text: qsTr("You signed in as %1, but the photos on this computer belong to a different Apple Account. Chitra works with one account at a time.").arg(root.appleId)
    }

    Label {
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 13
        text: qsTr("Clear and Continue removes the old library, with its downloaded photos and videos, from this computer. Nothing is deleted from iCloud.")
    }

    Label {
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 13
        text: qsTr("Cancel signs you out and keeps the old library, so you can still browse it offline.")
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.topMargin: 4
        spacing: 10

        Item { Layout.fillWidth: true }

        SecondaryButton {
            id: clearLibraryButton
            objectName: "clearLibraryButton"
            text: qsTr("Clear and Continue")
            Accessible.description: qsTr("Removes the old library from this computer")
            focusPolicy: Qt.StrongFocus
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            onClicked: root.clearRequested()
        }

        PrimaryButton {
            id: keepLibraryButton
            objectName: "keepLibraryButton"
            text: qsTr("Cancel")
            Accessible.description: qsTr("Signs out and keeps the old library")
            focusPolicy: Qt.StrongFocus
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            onClicked: root.keepRequested()
        }
    }
}

// Confirms removing posts from a Shared Album, loaded by Main.qml on first open.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ColumnLayout {
    id: root
    objectName: "removePostsSheet"

    property bool rightToLeft: false
    property string albumTitle: ""
    property int count: 0
    property int leftOut: 0 // chosen too, but posted by someone else

    signal confirmed()
    signal cancelled()

    // Cancel has the focus, so Return never removes anything by itself.
    function focusDefault() {
        removePostsCancelButton.forceActiveFocus(Qt.TabFocusReason)
        removePostsCancelButton.Accessible.announce(
            [removePostsText, removePostsDetail, removePostsLeftOut].filter(line => line.visible).map(line => line.text).join(" "),
            Accessible.Assertive)
    }

    spacing: 12
    LayoutMirroring.enabled: root.rightToLeft
    LayoutMirroring.childrenInherit: true

    Label {
        id: removePostsText
        objectName: "removePostsText"
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 13
        font.bold: true
        textFormat: Text.PlainText
        text: qsTr("Remove %Ln photos from “%1” for everyone?", "", root.count).arg(root.albumTitle)
    }

    Label {
        id: removePostsDetail
        objectName: "removePostsDetail"
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 13
        color: theme.colors.muted || theme.foreground
        textFormat: Text.PlainText
        text: qsTr("This can’t be undone. The photos in your library stay.")
    }

    Label {
        id: removePostsLeftOut
        objectName: "removePostsLeftOut"
        visible: root.leftOut > 0
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 13
        color: theme.colors.muted || theme.foreground
        textFormat: Text.PlainText
        text: qsTr("%Ln photos were posted by someone else and stay.", "", root.leftOut)
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.topMargin: 4
        spacing: 10

        Item { Layout.fillWidth: true }

        SecondaryButton {
            id: removePostsConfirmButton
            objectName: "removePostsConfirmButton"
            text: qsTr("Remove")
            focusPolicy: Qt.StrongFocus
            contentItem: Label {
                textFormat: Text.PlainText
                text: removePostsConfirmButton.text
                font: removePostsConfirmButton.font
                color: theme.colors.red || theme.accent
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                elide: Text.ElideRight
            }
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            onClicked: root.confirmed()
            onDoubleClicked: {} // it can come up under a double click on Remove from Album…
        }

        PrimaryButton {
            id: removePostsCancelButton
            objectName: "removePostsCancelButton"
            text: qsTr("Cancel")
            focusPolicy: Qt.StrongFocus
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            onClicked: root.cancelled()
        }
    }
}

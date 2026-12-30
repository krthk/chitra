// The content of About Chitra, which exists only while the dialog is open.

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ColumnLayout {
    id: root
    signal closeRequested()

    Component.onCompleted: aboutCloseButton.forceActiveFocus(Qt.TabFocusReason)
    spacing: 16

    Label {
        objectName: "aboutVersionLabel"
        Layout.fillWidth: true
        textFormat: Text.PlainText
        text: qsTr("Chitra %1").arg(backend.appVersion)
        font.pixelSize: 18
        font.bold: true
    }
    Label {
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        text: qsTr("iCloud Photos for Linux")
    }
    SecondaryButton {
        id: aboutCloseButton
        objectName: "aboutCloseButton"
        Layout.alignment: Qt.AlignRight
        text: qsTr("Close")
        onClicked: root.closeRequested()
    }
}

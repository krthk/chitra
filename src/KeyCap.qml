// A key drawn as a key cap, for shortcut hints: the shortcuts panel (?) and the menus.

import QtQuick
import QtQuick.Controls

Rectangle {
    id: cap
    required property string modelData
    property color bg: "black"
    property color fg: "white"
    property int cornerRadius: 8
    objectName: "keyCap"
    implicitWidth: Math.max(implicitHeight, Math.ceil(capLabel.implicitWidth) + 12)
    implicitHeight: 20
    radius: Math.min(4, cornerRadius)
    color: Qt.tint(bg, Qt.alpha(fg, 0.28))
    // The border shows through as the outer rectangle, thicker at the bottom.
    Rectangle {
        anchors.fill: parent
        anchors.margins: 1
        anchors.bottomMargin: 2
        radius: Math.max(0, cap.radius - 1)
        color: Qt.tint(cap.bg, Qt.alpha(cap.fg, 0.08))
    }
    Label {
        id: capLabel
        anchors.centerIn: parent
        anchors.verticalCenterOffset: -0.5
        text: cap.modelData
        textFormat: Text.PlainText
        font.pixelSize: 11
        font.bold: true
        color: cap.fg
        Accessible.ignored: true // what holds the keys says them
    }
}

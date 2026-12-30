// An on/off switch drawn from rectangles: Material's Switch and CheckBox load image plugins for their indicators.

import QtQuick
import QtQuick.Controls

AbstractButton {
    id: toggle
    property bool on: false
    focusPolicy: Qt.StrongFocus
    implicitWidth: 44
    implicitHeight: 24
    Accessible.role: Accessible.CheckBox
    Accessible.checkable: true
    Accessible.checked: on
    Keys.onReturnPressed: clicked()
    Keys.onEnterPressed: clicked()
    background: Rectangle {
        radius: height / 2
        color: toggle.on ? theme.accent : "transparent"
        opacity: toggle.enabled ? 1 : 0.5
        border.width: toggle.activeFocus ? 2 : 1
        border.color: toggle.activeFocus ? theme.foreground : (toggle.on ? theme.accent : theme.colors.muted)

        Rectangle {
            width: 16
            height: 16
            radius: 8
            anchors.verticalCenter: parent.verticalCenter
            // Mirrored in RTL like the rest of the layout.
            x: toggle.on !== toggle.mirrored ? parent.width - width - 4 : 4
            color: toggle.on ? theme.accentForeground : theme.colors.muted
            Behavior on x { NumberAnimation { duration: 90 } }
        }
    }
}

// One of a few options in a dialog, side by side: filled when it is the one chosen.

import QtQuick
import QtQuick.Controls

AbstractButton {
    id: option
    property bool chosen: false
    focusPolicy: Qt.StrongFocus
    implicitHeight: 30
    implicitWidth: label.implicitWidth + 24
    Accessible.role: Accessible.RadioButton
    Accessible.name: text
    Accessible.checkable: true
    Accessible.checked: chosen
    Keys.onReturnPressed: clicked()
    Keys.onEnterPressed: clicked()
    background: Rectangle {
        radius: Math.min(6, theme.radius)
        color: option.chosen ? theme.accent : (option.down ? theme.colors.selection : "transparent")
        opacity: option.enabled ? 1 : 0.5
        border.width: option.activeFocus ? 2 : 1
        border.color: option.activeFocus ? theme.foreground : option.chosen ? theme.accent : option.hovered ? theme.colors.muted : theme.colors.selection
    }
    contentItem: Label {
        id: label
        text: option.text
        color: option.chosen ? theme.accentForeground : theme.foreground
        font: option.font
        textFormat: Text.PlainText
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
    }
}

// The outlined button of the header and the dialogs.

import QtQuick
import QtQuick.Controls

Button {
    id: secBtn
    implicitHeight: 34
    leftPadding: 12
    rightPadding: 12
    topPadding: 0
    bottomPadding: 0
    focusPolicy: Qt.NoFocus
    background: Rectangle {
        implicitHeight: 34
        radius: Math.min(6, theme.radius)
        color: secBtn.down || secBtn.checked ? theme.colors.selection : theme.background
        border.color: secBtn.activeFocus ? theme.accent : secBtn.hovered ? (theme.colors.muted || theme.foreground) : theme.colors.selection
        border.width: 1
    }
    contentItem: Label {
        textFormat: Text.PlainText
        text: secBtn.text
        font: secBtn.font
        color: theme.foreground
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
    }
}

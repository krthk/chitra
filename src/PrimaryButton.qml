// The filled button of the header and the dialogs: the one to press.

import QtQuick
import QtQuick.Controls

Button {
    id: priBtn
    implicitHeight: 34
    leftPadding: 14
    rightPadding: 14
    topPadding: 0
    bottomPadding: 0
    highlighted: true
    focusPolicy: Qt.NoFocus
    background: Rectangle {
        implicitHeight: 34
        radius: Math.min(6, theme.radius)
        color: theme.accent
        border.width: priBtn.activeFocus ? 2 : 0
        border.color: theme.accentForeground
        opacity: priBtn.down ? 0.85 : (priBtn.hovered ? 0.92 : 1.0)
    }
    contentItem: Label {
        textFormat: Text.PlainText
        text: priBtn.text
        font: priBtn.font
        color: theme.accentForeground
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
    }
}

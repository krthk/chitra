// The outlined button of the header and the dialogs, or (PrimaryButton.qml) the filled one.

import QtQuick
import QtQuick.Controls

Button {
    id: button
    property bool tall: false // painted over its whole height, not less Material's insets
    property color textColor: highlighted ? theme.accentForeground : theme.foreground
    implicitHeight: 34
    topInset: tall ? 0 : 6
    bottomInset: topInset
    leftPadding: 12
    rightPadding: 12
    topPadding: 0
    bottomPadding: 0
    focusPolicy: Qt.StrongFocus
    // Not a held Return, say from the step before, which would press this without being read (#670).
    Keys.onReturnPressed: event => { if (!event.isAutoRepeat) clicked() }
    Keys.onEnterPressed: event => { if (!event.isAutoRepeat) clicked() }
    background: Rectangle {
        implicitHeight: 34
        radius: Math.min(6, theme.radius)
        color: button.highlighted ? theme.accent : button.down || button.checked ? theme.colors.selection : theme.background
        border.width: !button.highlighted ? 1 : button.activeFocus ? 2 : 0
        border.color: button.highlighted ? theme.accentForeground
                      : button.activeFocus ? theme.accent : button.hovered ? theme.colors.muted : theme.colors.selection
        opacity: !button.highlighted ? 1 : button.down ? 0.85 : button.hovered ? 0.92 : 1
    }
    contentItem: Label {
        textFormat: Text.PlainText
        text: button.text
        font: button.font
        color: button.textColor
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
    }
}

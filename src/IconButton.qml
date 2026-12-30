// A button that is only an icon: `tip` says what it does, to the pointer and to a screen reader.

import QtQuick
import QtQuick.Controls

Button {
    id: iconBtn
    property string glyph: ""
    property string glyphFamily: ""
    property string tip: ""
    property int glyphSize: 16
    property bool tintChecked: true
    implicitWidth: 32
    implicitHeight: 32
    padding: 0
    leftPadding: 0 // Material sets these itself, which `padding` doesn't undo
    rightPadding: 0
    topPadding: 0
    bottomPadding: 0
    topInset: 0
    bottomInset: 0
    focusPolicy: Qt.NoFocus
    opacity: enabled ? 1 : 0.5
    Accessible.role: Accessible.Button
    Accessible.name: tip
    ToolTip.visible: hovered && tip !== ""
    ToolTip.delay: 400
    ToolTip.text: tip
    background: Rectangle {
        radius: Math.min(6, theme.radius)
        readonly property bool lit: iconBtn.checked && iconBtn.tintChecked
        readonly property color tint: lit ? theme.accent : theme.foreground
        color: Qt.rgba(tint.r, tint.g, tint.b, (lit ? 0.16 : 0) + (iconBtn.down ? 0.2 : iconBtn.hovered ? 0.1 : 0))
        border.width: iconBtn.activeFocus ? 1 : 0
        border.color: theme.accent
    }
    contentItem: Text {
        text: iconBtn.glyph
        font.family: iconBtn.glyphFamily
        font.pixelSize: iconBtn.glyphSize
        color: iconBtn.checked ? theme.accent : theme.foreground
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        Accessible.ignored: true
    }
}

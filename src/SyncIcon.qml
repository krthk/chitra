import QtQuick

// Small theme-colored vector glyphs using QtQuick already loaded by the app.
Canvas {
    id: glyph
    property string kind: "connected"
    property color color: theme.foreground
    property bool animate: false
    implicitWidth: 19
    implicitHeight: 19
    Accessible.ignored: true
    onKindChanged: requestPaint()
    onColorChanged: requestPaint()
    onWidthChanged: requestPaint()
    onHeightChanged: requestPaint()
    onPaint: {
        const ctx = getContext("2d")
        ctx.reset()
        ctx.scale(width / 24, height / 24)
        ctx.strokeStyle = color
        ctx.lineWidth = 1.8
        ctx.lineCap = "round"
        ctx.lineJoin = "round"
        ctx.beginPath()
        if (kind === "syncing") {
            ctx.moveTo(20, 7); ctx.lineTo(20, 12); ctx.lineTo(15, 12)
            ctx.moveTo(4, 17); ctx.lineTo(4, 12); ctx.lineTo(9, 12)
            ctx.moveTo(6.1, 6.1); ctx.bezierCurveTo(11, 1.3, 19, 4.4, 20, 12)
            ctx.moveTo(4, 12); ctx.bezierCurveTo(5, 19.6, 13, 22.7, 17.9, 17.9)
        } else if (kind === "paused") {
            ctx.arc(12, 12, 9, 0, 2 * Math.PI)
            ctx.moveTo(9, 8); ctx.lineTo(9, 16)
            ctx.moveTo(15, 8); ctx.lineTo(15, 16)
        } else if (kind === "pause") {
            // The action, without the circle that marks the paused state.
            ctx.moveTo(8, 5); ctx.lineTo(8, 19)
            ctx.moveTo(16, 5); ctx.lineTo(16, 19)
        } else if (kind === "attention") {
            ctx.moveTo(10.3, 4); ctx.quadraticCurveTo(12, 1, 13.7, 4)
            ctx.lineTo(21.7, 18); ctx.quadraticCurveTo(23.4, 21, 20, 21)
            ctx.lineTo(4, 21); ctx.quadraticCurveTo(0.6, 21, 2.3, 18)
            ctx.closePath()
            ctx.moveTo(12, 9); ctx.lineTo(12, 13)
            ctx.moveTo(12, 17); ctx.lineTo(12.01, 17)
        } else {
            // Connected and unreachable share exactly the same cloud outline.
            ctx.moveTo(7, 19)
            ctx.bezierCurveTo(0.3, 19, 0.3, 9, 7.7, 9.05)
            ctx.bezierCurveTo(9, 1, 20, 3.5, 20, 12)
            ctx.bezierCurveTo(24.5, 13.2, 23, 19, 18.5, 19)
            ctx.closePath()
            if (kind === "unreachable") {
                ctx.moveTo(3, 3); ctx.lineTo(21, 21)
            }
        }
        ctx.stroke()
    }
    NumberAnimation on rotation {
        from: 0
        to: 360
        duration: 1800
        loops: Animation.Infinite
        running: glyph.animate && glyph.visible
        onRunningChanged: if (!running) glyph.rotation = 0
    }
}

import QtQuick

// Drawn rather than a font glyph: ♥ and ♡ change shape and sit off-centre depending on
// which fallback font the system picks.
Canvas {
    id: heart
    property bool filled: false
    property color color: theme.foreground
    implicitWidth: 16
    implicitHeight: 16
    Accessible.ignored: true
    onFilledChanged: requestPaint()
    onColorChanged: requestPaint()
    onPaint: {
        const ctx = getContext("2d")
        ctx.reset()
        ctx.scale(width / 24, height / 24)
        ctx.strokeStyle = color
        ctx.fillStyle = color
        ctx.lineWidth = 2
        ctx.lineJoin = "round"
        ctx.beginPath()
        ctx.moveTo(12, 21)
        ctx.bezierCurveTo(5, 15.5, 2, 12.5, 2, 8.5)
        ctx.bezierCurveTo(2, 5.3, 4.4, 3, 7.3, 3)
        ctx.bezierCurveTo(9.3, 3, 11, 4, 12, 5.8)
        ctx.bezierCurveTo(13, 4, 14.7, 3, 16.7, 3)
        ctx.bezierCurveTo(19.6, 3, 22, 5.3, 22, 8.5)
        ctx.bezierCurveTo(22, 12.5, 19, 15.5, 12, 21)
        ctx.closePath()
        if (filled)
            ctx.fill()
        ctx.stroke()
    }
}

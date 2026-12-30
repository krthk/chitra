// A tooltip that shows its text as it is, for names from the library (people, places, albums, searches): the
// attached one reads text as HTML, where an <img> in a name would be fetched. Drawn as the app's menus.

import QtQuick
import QtQuick.Controls

ToolTip {
    id: tip

    property real maxWidth: 400 // and then more lines

    contentWidth: Math.min(tipText.implicitWidth, maxWidth)
    contentItem: Text {
        id: tipText
        objectName: "plainToolTipText"
        text: tip.text
        textFormat: Text.PlainText
        font: tip.font
        wrapMode: Text.Wrap
        color: theme.foreground
    }
    background: Rectangle {
        radius: Math.min(6, theme.radius)
        color: theme.colors.lighter_background
        border.width: 1
        border.color: theme.colors.selection
    }
}

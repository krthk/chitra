// A tooltip that shows its text as it is, for names from the library (people, places, albums, searches): the
// attached one reads text as HTML, where an <img> in a name would be fetched. Drawn as the app's menus.

import QtQuick
import QtQuick.Controls

ToolTip {
    id: tip

    property var themeObj: null
    property real maxWidth: 400 // and then more lines

    contentWidth: Math.min(tipText.implicitWidth, maxWidth)
    contentItem: Text {
        id: tipText
        objectName: "plainToolTipText"
        text: tip.text
        textFormat: Text.PlainText
        font: tip.font
        wrapMode: Text.Wrap
        color: tip.themeObj ? tip.themeObj.foreground : "white"
    }
    background: Rectangle {
        radius: Math.min(6, tip.themeObj ? tip.themeObj.radius : 6)
        color: tip.themeObj ? (tip.themeObj.colors.lighter_background || tip.themeObj.background) : "#222"
        border.width: 1
        border.color: tip.themeObj ? (tip.themeObj.colors.selection || tip.themeObj.foreground) : "gray"
    }
}

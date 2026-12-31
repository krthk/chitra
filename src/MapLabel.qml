// A name on the offline map, at native screen resolution: a country, state, city (with a dot), sea or landform.
// Its position is the place's; the name goes around it. Used by Places and by the map in Info.

import QtQuick

Item {
    id: root

    required property int labelKind // Basemap::LabelKind
    required property int labelSize // 0 is the largest
    required property string labelText
    property bool nameBelow: false // a city's name, which is above its dot otherwise
    property real nameShift: 0 // further down than usual
    property bool dotShown: isCity

    readonly property bool isCountry: labelKind === 0
    readonly property bool isState: labelKind === 1
    readonly property bool isCity: labelKind === 2
    readonly property bool isMarine: labelKind === 3
    readonly property bool isLandform: labelKind === 4
    readonly property color landHaloColor: theme.light ? "#C2F2F0EB" : "#C41B222A"
    readonly property color oceanHaloColor: theme.light ? "#B8C8DBEC" : "#BA0D1622"

    width: 0
    height: 0

    // Crisp city dot anchored right on coordinates
    Rectangle {
        visible: root.dotShown
        readonly property real dotSize: root.labelSize === 0 ? 5.5 : (root.labelSize === 1 ? 4.5 : 3.5)
        width: dotSize
        height: dotSize
        radius: dotSize * 0.5
        x: -width * 0.5
        y: -height * 0.5
        color: theme.light ? "#3C4A58" : "#B5C8DB"
        border.color: theme.light ? "#F2F0EB" : "#232A32"
        border.width: 1
    }

    Text {
        text: root.labelText
        // Hinted glyphs: the default distance-field text looks soft at label sizes.
        renderType: Text.NativeRendering
        horizontalAlignment: Text.AlignHCenter
        x: Math.round(-implicitWidth * 0.5)
        y: root.isCity
           ? Math.round(root.nameShift + (root.nameBelow ? gap : -implicitHeight - gap))
           : Math.round(-implicitHeight * 0.5)
        readonly property int gap: root.labelSize === 0 ? 5 : 4
        style: Text.Outline
        styleColor: root.isMarine ? root.oceanHaloColor : root.landHaloColor
        font.italic: root.isMarine || root.isLandform
        font.weight: {
            if (root.isCountry) return Font.Medium
            if (root.isCity && root.labelSize === 0) return Font.DemiBold
            if (root.isState || root.isMarine || root.isLandform) return Font.Medium
            return Font.Normal
        }
        font.pixelSize: {
            if (root.isCountry) return root.labelSize === 0 ? 11 : (root.labelSize === 1 ? 10 : 9)
            if (root.isMarine) return root.labelSize === 0 ? 12 : 10
            if (root.isLandform) return root.labelSize === 0 ? 11 : 10
            if (root.isState) return 9
            return root.labelSize === 0 ? 12 : 11
        }
        font.letterSpacing: {
            if (root.isMarine) return root.labelSize === 0 ? 1.8 : 1.0
            if (root.isCountry) return 0.6
            if (root.isLandform) return 0.9
            if (root.isState) return 0.7
            return 0.0
        }
        color: {
            if (root.isMarine) return theme.light ? "#9E486C90" : "#96769CC0"
            if (root.isLandform) return theme.light ? "#946C767E" : "#8C8A98A6"
            if (root.isCountry) return theme.light ? "#4B5968" : "#A5B8CC"
            if (root.isState) return theme.light ? "#6E7D8C" : "#798DA2"
            if (root.labelSize === 0) return theme.light ? "#1E2833" : "#DCE6F0"
            return theme.light ? "#465361" : "#A5B7C9"
        }
    }
}

// Info drawer (F1.4): beside the grid or the viewer, never over the photo. Shows the
// details InfoPanel (C++) gathered for one photo, or a summary of a selection.
// Empty rows are hidden; nothing says "Unknown".

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Rectangle {
    id: root
    objectName: "infoPanel"

    property var details: ({})
    // What is drawn. A photo's location, albums and camera arrive a moment after the rest, so
    // the previous photo stays up until they do instead of collapsing and refilling.
    property var shown: ({})
    property var themeObj: null
    property bool lightTheme: false
    property string languageKey: "en"
    property real surfaceScale: 1.0

    signal copyCoordinates()
    signal showOnMap(real latitude, real longitude)

    readonly property bool hasSubject: !!shown && shown.key !== undefined
    readonly property bool multi: hasSubject && !!shown.multi
    readonly property bool hasLocation: hasSubject && shown.latitude !== undefined && shown.longitude !== undefined
    readonly property bool hasCamera: hasSubject && (!!shown.camera || !!shown.aperture || !!shown.shutter || !!shown.iso)
    readonly property color fg: themeObj ? themeObj.foreground : "white"
    readonly property color muted: themeObj ? (themeObj.colors.muted || themeObj.foreground) : "gray"
    readonly property color line: themeObj ? themeObj.colors.selection : "#333"
    readonly property int cornerRadius: themeObj ? themeObj.radius : 6

    function follow() {
        const partial = !!details && details.multi === false && !details.ready
        if (!partial || !shown.key)
            shown = details
    }
    onDetailsChanged: follow()
    Component.onCompleted: follow()

    color: themeObj ? (themeObj.colors.lighter_background || themeObj.background) : "#151518"
    Accessible.role: Accessible.Pane
    Accessible.name: qsTr("Info")

    component SectionTitle: Label {
        font.pixelSize: 11
        color: root.muted
        Layout.topMargin: 4
    }

    component Divider: Rectangle {
        Layout.fillWidth: true
        Layout.topMargin: 6
        Layout.bottomMargin: 6
        implicitHeight: 1
        color: root.line
    }

    component InfoRow: RowLayout {
        id: infoRow
        property string label: ""
        property string value: ""
        visible: value !== ""
        Layout.fillWidth: true
        spacing: 12
        Label {
            text: infoRow.label
            color: root.muted
            font.pixelSize: 13
            Layout.alignment: Qt.AlignTop
        }
        Label {
            textFormat: Text.PlainText
            text: infoRow.value
            color: root.fg
            font.pixelSize: 13
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignRight
            Layout.fillWidth: true
        }
    }

    // The offline basemap around one spot, centred. `loaded` once every tile in view is drawn.
    component MapTiles: Item {
        id: tileLayer
        property var spot: null
        signal loaded()

        readonly property int zoom: 11
        readonly property int tiles: Math.pow(2, zoom)
        // One value, so a new spot moves both axes at once: separate x and y bindings would let a
        // tile ask for a half-updated position in between. NaN without a spot, so a tile created
        // before this is evaluated for a new spot has nothing in view and requests nothing.
        readonly property point origin: {
            if (!spot)
                return Qt.point(NaN, NaN)
            const lat = Math.max(-85, Math.min(85, spot.latitude)) * Math.PI / 180
            return Qt.point((spot.longitude + 180) / 360 * tiles * 256 - width / 2,
                            (1 - Math.log(Math.tan(lat) + 1 / Math.cos(lat)) / Math.PI) / 2 * tiles * 256 - height / 2)
        }

        function check() {
            if (!spot || repeater.count === 0)
                return
            for (let i = 0; i < repeater.count; ++i) {
                const tile = repeater.itemAt(i) as Image
                if (!tile || tile.status === Image.Loading)
                    return
            }
            loaded()
        }
        onSpotChanged: Qt.callLater(check)

        Repeater {
            id: repeater
            readonly property int cols: Math.max(2, Math.ceil(tileLayer.width / 256) + 1)
            readonly property int rows: Math.max(2, Math.ceil(tileLayer.height / 256) + 1)
            model: tileLayer.spot && tileLayer.width > 0 && tileLayer.height > 0 ? cols * rows : 0
            delegate: Image {
                required property int index
                // The tile's column and row as one value, for the same reason as `origin`.
                readonly property point cell: Qt.point(Math.floor(tileLayer.origin.x / 256) + index % repeater.cols,
                                                       Math.floor(tileLayer.origin.y / 256) + Math.floor(index / repeater.cols))
                readonly property bool inView: cell.y >= 0 && cell.y < tileLayer.tiles
                                               && cell.x * 256 - tileLayer.origin.x < tileLayer.width
                x: cell.x * 256 - tileLayer.origin.x
                y: cell.y * 256 - tileLayer.origin.y
                width: 256
                height: 256
                visible: inView
                asynchronous: true
                cache: false
                sourceSize: Qt.size(256, 256)
                source: inView
                    ? "image://maptile/" + (root.lightTheme ? "light" : "dark") + "/" + tileLayer.zoom
                      + "/" + (((cell.x % tileLayer.tiles) + tileLayer.tiles) % tileLayer.tiles) + "/" + cell.y
                    : ""
                onStatusChanged: Qt.callLater(tileLayer.check)
            }
        }
    }

    // Left edge line between the drawer and the content it sits beside.
    Rectangle {
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        width: 1
        color: root.line
    }

    Label {
        objectName: "infoEmpty"
        visible: !root.hasSubject
        anchors.centerIn: parent
        width: parent.width - 32
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.Wrap
        text: { const _lang = root.languageKey; return qsTr("Select a photo to see its details") }
        color: root.muted
    }

    Flickable {
        id: flick
        objectName: "infoPanelScroll"
        visible: root.hasSubject
        anchors.fill: parent
        anchors.leftMargin: 17
        anchors.rightMargin: 16
        anchors.topMargin: 14
        contentHeight: body.implicitHeight + 16
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

        WheelScroller {
            id: infoWheelScroller
            objectName: "infoPanelWheelScroller"
            flickable: flick
        }

        ColumnLayout {
            id: body
            width: flick.width
            spacing: 3

            // ---- Selection summary ----
            ColumnLayout {
                objectName: "infoSummary"
                visible: root.multi
                Layout.fillWidth: true
                spacing: 3
                Label {
                    objectName: "infoSummaryCount"
                    text: { const _lang = root.languageKey; return qsTr("%Ln items", "", root.shown.count || 0) }
                    color: root.fg
                    font.pixelSize: 15
                    font.bold: true
                }
                Label {
                    text: {
                        const _lang = root.languageKey
                        const parts = []
                        if (root.shown.photos > 0)
                            parts.push(qsTr("%Ln photos", "", root.shown.photos))
                        if (root.shown.videos > 0)
                            parts.push(qsTr("%Ln videos", "", root.shown.videos))
                        return parts.join(", ")
                    }
                    color: root.muted
                    font.pixelSize: 12
                }
                Divider {}
                InfoRow { label: { const _lang = root.languageKey; return qsTr("Dates") } value: root.multi ? (root.shown.dateRange || "") : "" }
                InfoRow { label: { const _lang = root.languageKey; return qsTr("Places") } value: root.multi ? (root.shown.places || "") : "" }
            }

            // ---- One photo: when and where ----
            ColumnLayout {
                visible: root.hasSubject && !root.multi
                Layout.fillWidth: true
                spacing: 3

                Label {
                    objectName: "infoTitle"
                    Layout.fillWidth: true
                    text: root.shown.place || root.shown.dateText || ""
                    color: root.fg
                    font.pixelSize: 15
                    font.bold: true
                    wrapMode: Text.Wrap
                }
                Label {
                    objectName: "infoWhen"
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    text: {
                        const d = root.shown
                        const parts = []
                        if (d.place && d.dateText)
                            parts.push(d.dateText)
                        if (d.timeText)
                            parts.push(d.timeText + (d.offsetText ? " " + d.offsetText : ""))
                        return parts.join(" · ")
                    }
                    visible: text !== ""
                    color: root.muted
                    font.pixelSize: 12
                }

                // Offline basemap around the photo; a click opens Places there.
                Item {
                    id: mapThumb
                    objectName: "infoMap"
                    visible: root.hasLocation
                    Layout.fillWidth: true
                    Layout.topMargin: 6
                    Layout.preferredHeight: root.surfaceScale > 1.0
                        ? Math.round(104 + (Math.max(104, Math.min(180, flick.width * 0.45)) - 104) * Math.min(1, (root.surfaceScale - 1.0) / 0.25))
                        : 104
                    implicitHeight: Layout.preferredHeight
                    clip: true

                    // Two layers: a new spot loads in the hidden one, which then swaps in, so the
                    // old map stays up until the new one is drawn.
                    property MapTiles front: mapA
                    property MapTiles next: mapA
                    readonly property var spot: root.hasLocation
                        ? ({ latitude: root.shown.latitude, longitude: root.shown.longitude }) : null
                    function load() {
                        if (!spot) {
                            mapA.spot = null
                            mapB.spot = null
                            return
                        }
                        next = front === mapA ? mapB : mapA
                        next.spot = spot
                    }
                    onSpotChanged: load()
                    Component.onCompleted: load()

                    Rectangle {
                        anchors.fill: parent
                        radius: Math.min(6, root.cornerRadius)
                        color: root.line
                    }
                    MapTiles {
                        id: mapA
                        anchors.fill: parent
                        opacity: mapThumb.front === mapA ? 1 : 0
                        onLoaded: if (mapThumb.next === mapA) mapThumb.front = mapA
                    }
                    MapTiles {
                        id: mapB
                        anchors.fill: parent
                        opacity: mapThumb.front === mapB ? 1 : 0
                        onLoaded: if (mapThumb.next === mapB) mapThumb.front = mapB
                    }
                    Rectangle {
                        width: 12
                        height: 12
                        radius: 6
                        x: mapThumb.width / 2 - 6
                        y: mapThumb.height / 2 - 6
                        color: root.themeObj ? root.themeObj.accent : "gold"
                        border.color: root.themeObj ? root.themeObj.background : "black"
                        border.width: 2
                    }
                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor
                        onClicked: root.showOnMap(root.shown.latitude, root.shown.longitude)
                    }
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Show in Places")
                    Accessible.onPressAction: root.showOnMap(root.shown.latitude, root.shown.longitude)
                }

                RowLayout {
                    visible: root.hasLocation
                    Layout.fillWidth: true
                    spacing: 8
                    Label {
                        objectName: "infoGps"
                        text: root.shown.gpsText || ""
                        color: root.muted
                        font.pixelSize: 12
                        Layout.fillWidth: true
                        elide: Text.ElideRight
                    }
                    Button {
                        id: copyGps
                        objectName: "infoCopyGps"
                        text: { const _lang = root.languageKey; return qsTr("Copy") }
                        focusPolicy: Qt.NoFocus
                        implicitHeight: 24
                        leftPadding: 8
                        rightPadding: 8
                        topPadding: 0
                        bottomPadding: 0
                        font.pixelSize: 11
                        background: Rectangle {
                            radius: Math.min(4, root.cornerRadius)
                            color: copyGps.down ? root.line : "transparent"
                            border.color: root.line
                        }
                        contentItem: Label {
                            text: copyGps.text
                            font: copyGps.font
                            color: root.fg
                            horizontalAlignment: Text.AlignHCenter
                            verticalAlignment: Text.AlignVCenter
                        }
                        Accessible.name: qsTr("Copy coordinates")
                        onClicked: root.copyCoordinates()
                    }
                }
            }

            // ---- Camera ----
            ColumnLayout {
                objectName: "infoCamera"
                visible: root.hasCamera && !root.multi
                Layout.fillWidth: true
                spacing: 3
                Divider {}
                SectionTitle { text: { const _lang = root.languageKey; return qsTr("Camera") } }
                Label {
                    textFormat: Text.PlainText
                    text: root.shown.camera || ""
                    visible: text !== ""
                    color: root.fg
                    font.pixelSize: 13
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                }
                Label {
                    textFormat: Text.PlainText
                    text: root.shown.lens || ""
                    visible: text !== ""
                    color: root.muted
                    font.pixelSize: 12
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                }
                // ISO · focal length · exposure bias · aperture · shutter, as one strip.
                Rectangle {
                    id: exposureStrip
                    objectName: "infoExposure"
                    readonly property var parts: [root.shown.iso, root.shown.focal, root.shown.bias,
                                                  root.shown.aperture, root.shown.shutter].filter(p => !!p)
                    visible: parts.length > 0
                    Layout.fillWidth: true
                    Layout.topMargin: 4
                    implicitHeight: 28
                    radius: Math.min(6, root.cornerRadius)
                    color: "transparent"
                    border.color: root.line
                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 8
                        anchors.rightMargin: 8
                        spacing: 4
                        Repeater {
                            model: exposureStrip.parts
                            delegate: Label {
                                id: exposurePart
                                required property string modelData
                                textFormat: Text.PlainText
                                text: modelData
                                color: root.fg
                                font.pixelSize: 12
                                fontSizeMode: Text.HorizontalFit
                                minimumPixelSize: 10
                                elide: Text.ElideRight
                                horizontalAlignment: Text.AlignHCenter
                                Layout.fillWidth: true
                                HoverHandler { id: exposureHover }
                                PlainToolTip {
                                    objectName: "infoExposureTip"
                                    themeObj: root.themeObj
                                    text: exposurePart.text
                                    visible: exposureHover.hovered && exposurePart.truncated
                                    delay: 400
                                }
                            }
                        }
                    }
                }
            }

            // ---- File ----
            ColumnLayout {
                visible: root.hasSubject && !root.multi
                Layout.fillWidth: true
                spacing: 3
                Divider {}
                SectionTitle { text: { const _lang = root.languageKey; return qsTr("File") } }
                Label {
                    objectName: "infoFilename"
                    textFormat: Text.PlainText
                    text: root.shown.filename || ""
                    visible: text !== ""
                    color: root.fg
                    font.pixelSize: 13
                    Layout.fillWidth: true
                    wrapMode: Text.WrapAnywhere
                }
                InfoRow { label: { const _lang = root.languageKey; return qsTr("Size") } value: root.shown.sizeText || "" }
                InfoRow { label: { const _lang = root.languageKey; return qsTr("Format") } value: root.shown.formatText || "" }
                InfoRow { label: { const _lang = root.languageKey; return qsTr("Duration") } value: root.shown.durationText || "" }
                InfoRow { label: { const _lang = root.languageKey; return qsTr("Added") } value: root.shown.addedText || "" }
                InfoRow {
                    label: { const _lang = root.languageKey; return qsTr("Status") }
                    value: {
                        const _lang = root.languageKey
                        const d = root.shown
                        const f = []
                        if (d.isFavorite) f.push(qsTr("Favorite"))
                        if (d.isLivePhoto) f.push(qsTr("Live Photo"))
                        if (d.isEdited) f.push(qsTr("Edited"))
                        return f.join(", ")
                    }
                }
            }

            // ---- Library ----
            ColumnLayout {
                visible: root.hasSubject && !root.multi && (!!root.shown.library || !!root.shown.albums)
                Layout.fillWidth: true
                spacing: 3
                Divider {}
                SectionTitle { text: { const _lang = root.languageKey; return qsTr("Library") } }
                Label {
                    objectName: "infoLibrary"
                    text: {
                        const _lang = root.languageKey
                        if (root.shown.library === "shared") return qsTr("Shared Library")
                        if (root.shown.library === "personal") return qsTr("Personal Library")
                        return ""
                    }
                    visible: text !== ""
                    color: root.fg
                    font.pixelSize: 13
                }
                InfoRow { label: { const _lang = root.languageKey; return qsTr("Albums") } value: root.shown.albums || "" }
            }
        }
    }
}

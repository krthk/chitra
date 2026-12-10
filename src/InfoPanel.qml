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
    property var themeObj: null
    property bool lightTheme: false
    property string languageKey: "en"

    signal copyCoordinates()
    signal showOnMap(real latitude, real longitude)

    readonly property bool hasSubject: !!details && details.key !== undefined
    readonly property bool multi: hasSubject && !!details.multi
    readonly property bool hasLocation: hasSubject && details.latitude !== undefined && details.longitude !== undefined
    readonly property bool hasCamera: hasSubject && (!!details.camera || !!details.aperture || !!details.shutter || !!details.iso)
    readonly property color fg: themeObj ? themeObj.foreground : "white"
    readonly property color muted: themeObj ? (themeObj.colors.muted || themeObj.foreground) : "gray"
    readonly property color line: themeObj ? themeObj.colors.selection : "#333"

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
            text: infoRow.value
            color: root.fg
            font.pixelSize: 13
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignRight
            Layout.fillWidth: true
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
        visible: root.hasSubject
        anchors.fill: parent
        anchors.leftMargin: 17
        anchors.rightMargin: 16
        anchors.topMargin: 14
        contentHeight: body.implicitHeight + 16
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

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
                    text: { const _lang = root.languageKey; return qsTr("%Ln items", "", root.details.count || 0) }
                    color: root.fg
                    font.pixelSize: 15
                    font.bold: true
                }
                Label {
                    text: {
                        const _lang = root.languageKey
                        const parts = []
                        if (root.details.photos > 0)
                            parts.push(qsTr("%Ln photos", "", root.details.photos))
                        if (root.details.videos > 0)
                            parts.push(qsTr("%Ln videos", "", root.details.videos))
                        return parts.join(", ")
                    }
                    color: root.muted
                    font.pixelSize: 12
                }
                Divider {}
                InfoRow { label: { const _lang = root.languageKey; return qsTr("Dates") } value: root.multi ? (root.details.dateRange || "") : "" }
                InfoRow { label: { const _lang = root.languageKey; return qsTr("Places") } value: root.multi ? (root.details.places || "") : "" }
            }

            // ---- One photo: when and where ----
            ColumnLayout {
                visible: root.hasSubject && !root.multi
                Layout.fillWidth: true
                spacing: 3

                Label {
                    objectName: "infoTitle"
                    Layout.fillWidth: true
                    text: root.details.place || root.details.dateText || ""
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
                        const d = root.details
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
                    implicitHeight: 104
                    clip: true

                    readonly property int zoom: 11
                    readonly property real worldPx: Math.pow(2, zoom) * 256
                    readonly property real px: root.hasLocation ? (root.details.longitude + 180) / 360 * worldPx : 0
                    readonly property real py: {
                        if (!root.hasLocation)
                            return 0
                        const lat = Math.max(-85, Math.min(85, root.details.latitude)) * Math.PI / 180
                        return (1 - Math.log(Math.tan(lat) + 1 / Math.cos(lat)) / Math.PI) / 2 * worldPx
                    }
                    readonly property real originX: px - width / 2
                    readonly property real originY: py - height / 2
                    readonly property int firstTileX: Math.floor(originX / 256)
                    readonly property int firstTileY: Math.floor(originY / 256)

                    Rectangle {
                        anchors.fill: parent
                        radius: 6
                        color: root.line
                    }
                    Repeater {
                        // Up to 3 x 2 tiles cover a 300 x 104 window.
                        model: mapThumb.visible && mapThumb.width > 0 ? 6 : 0
                        delegate: Image {
                            required property int index
                            readonly property int tx: mapThumb.firstTileX + index % 3
                            readonly property int ty: mapThumb.firstTileY + Math.floor(index / 3)
                            readonly property int tiles: Math.pow(2, mapThumb.zoom)
                            x: tx * 256 - mapThumb.originX
                            y: ty * 256 - mapThumb.originY
                            width: 256
                            height: 256
                            visible: ty >= 0 && ty < tiles && x < mapThumb.width
                            asynchronous: true
                            cache: false
                            sourceSize: Qt.size(256, 256)
                            source: visible
                                ? "image://maptile/" + (root.lightTheme ? "light" : "dark") + "/" + mapThumb.zoom
                                  + "/" + (((tx % tiles) + tiles) % tiles) + "/" + ty
                                : ""
                        }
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
                        onClicked: root.showOnMap(root.details.latitude, root.details.longitude)
                    }
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Show in Places")
                    Accessible.onPressAction: root.showOnMap(root.details.latitude, root.details.longitude)
                }

                RowLayout {
                    visible: root.hasLocation
                    Layout.fillWidth: true
                    spacing: 8
                    Label {
                        objectName: "infoGps"
                        text: root.details.gpsText || ""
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
                            radius: 4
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
                    text: root.details.camera || ""
                    visible: text !== ""
                    color: root.fg
                    font.pixelSize: 13
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                }
                Label {
                    text: root.details.lens || ""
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
                    readonly property var parts: [root.details.iso, root.details.focal, root.details.bias,
                                                  root.details.aperture, root.details.shutter].filter(p => !!p)
                    visible: parts.length > 0
                    Layout.fillWidth: true
                    Layout.topMargin: 4
                    implicitHeight: 28
                    radius: 6
                    color: "transparent"
                    border.color: root.line
                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 8
                        anchors.rightMargin: 8
                        spacing: 0
                        Repeater {
                            model: exposureStrip.parts
                            delegate: Label {
                                required property string modelData
                                text: modelData
                                color: root.fg
                                font.pixelSize: 12
                                horizontalAlignment: Text.AlignHCenter
                                Layout.fillWidth: true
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
                    text: root.details.filename || ""
                    visible: text !== ""
                    color: root.fg
                    font.pixelSize: 13
                    Layout.fillWidth: true
                    wrapMode: Text.WrapAnywhere
                }
                InfoRow { label: { const _lang = root.languageKey; return qsTr("Size") } value: root.details.sizeText || "" }
                InfoRow { label: { const _lang = root.languageKey; return qsTr("Format") } value: root.details.formatText || "" }
                InfoRow { label: { const _lang = root.languageKey; return qsTr("Duration") } value: root.details.durationText || "" }
                InfoRow { label: { const _lang = root.languageKey; return qsTr("Added") } value: root.details.addedText || "" }
                InfoRow {
                    label: { const _lang = root.languageKey; return qsTr("Status") }
                    value: {
                        const _lang = root.languageKey
                        const d = root.details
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
                visible: root.hasSubject && !root.multi && (!!root.details.library || !!root.details.albums)
                Layout.fillWidth: true
                spacing: 3
                Divider {}
                SectionTitle { text: { const _lang = root.languageKey; return qsTr("Library") } }
                Label {
                    objectName: "infoLibrary"
                    text: {
                        const _lang = root.languageKey
                        if (root.details.library === "shared") return qsTr("Shared Library")
                        if (root.details.library === "personal") return qsTr("Personal Library")
                        return ""
                    }
                    visible: text !== ""
                    color: root.fg
                    font.pixelSize: 13
                }
                InfoRow { label: { const _lang = root.languageKey; return qsTr("Albums") } value: root.details.albums || "" }
            }
        }
    }
}

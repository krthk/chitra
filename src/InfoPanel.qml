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
    property real surfaceScale: 1.0
    property int mapZoom: 0

    property bool fileOpen: false

    signal copyCoordinates()
    signal showOnMap(real latitude, real longitude)
    signal copyText(string text)
    signal openLink(string url)
    signal openPerson(string id, string name)
    signal openTogether(var people)
    signal openAlbum(string sourceId, string albumId)
    signal openTown(string town, int firstDay, int lastDay)
    signal fileToggled()

    // The person pointed at or focused, whose face the viewer outlines: {key, name, box, aspect}, or null.
    readonly property var litPerson: litRow >= 0 && litRow < people.length && people[litRow].box
        ? ({ key: shown.key, name: people[litRow].name, box: people[litRow].box, aspect: shown.boxAspect }) : null
    // Pointing goes before the focus, which has its outline again once the pointer is gone.
    readonly property int litRow: pointedRow >= 0 ? pointedRow : focusedRow
    property int pointedRow: -1
    property int focusedRow: -1
    // Return and Space are for the focused control, but the text has no use for them.
    readonly property bool textFocused: photoText.activeFocus

    // The lists of `shown`, which keep their rows (and the focus in one) when the details come again with the same ones.
    property var people: []
    property var links: []
    property var albums: []
    property var years: []
    property var cameras: []

    readonly property bool hasSubject: !!shown && shown.key !== undefined
    readonly property bool multi: hasSubject && !!shown.multi
    readonly property bool hasLocation: hasSubject && shown.latitude !== undefined && shown.longitude !== undefined
    readonly property bool hasCamera: hasSubject && (!!shown.camera || !!shown.aperture || !!shown.shutter || !!shown.iso)

    function follow() {
        const partial = !!details && details.multi === false && !details.ready
        if (partial && shown.key)
            return
        if (!details || details.key !== shown.key)
            photoText.expanded = false
        shown = details
        for (const list of ["people", "links", "albums", "years", "cameras"]) {
            const next = details?.[list] || []
            if (JSON.stringify(next) !== JSON.stringify(root[list]))
                root[list] = next
        }
    }
    onDetailsChanged: follow()
    Component.onCompleted: follow()

    color: theme.colors.lighter_background
    Accessible.role: Accessible.Pane
    Accessible.name: qsTr("Info")

    component SectionTitle: Label {
        font.pixelSize: 11
        color: theme.colors.muted
        Layout.topMargin: 4
    }

    component InfoLine: Label {
        visible: text !== ""
        Layout.fillWidth: true
        textFormat: Text.PlainText
        horizontalAlignment: Text.AlignLeft
        wrapMode: Text.Wrap
        color: theme.colors.muted
        font.pixelSize: 12
    }

    component Divider: Rectangle {
        Layout.fillWidth: true
        Layout.topMargin: 6
        Layout.bottomMargin: 6
        implicitHeight: 1
        color: theme.colors.selection
    }

    // Something to press in the panel. By pointer it leaves the keyboard where it was.
    component PanelButton: Button {
        id: panelButton
        focusPolicy: Qt.TabFocus
        padding: 0
        leftPadding: 0
        rightPadding: 0
        topPadding: 0
        bottomPadding: 0
        topInset: 0
        bottomInset: 0
        font.pixelSize: 13
        Accessible.role: Accessible.Button
        Accessible.name: text
        Keys.onReturnPressed: event => { if (!event.isAutoRepeat) clicked() }
        Keys.onEnterPressed: event => { if (!event.isAutoRepeat) clicked() }
        onActiveFocusChanged: if (activeFocus) root.reveal(panelButton)
        HoverHandler { cursorShape: Qt.PointingHandCursor }
        background: Rectangle {
            anchors.fill: parent
            anchors.margins: -3
            radius: Math.min(6, theme.radius)
            color: panelButton.down || panelButton.hovered ? theme.colors.selection : "transparent"
            opacity: panelButton.down || !panelButton.hovered ? 1 : 0.5
            border.width: panelButton.activeFocus ? 1 : 0
            border.color: theme.accent
        }
    }

    // One that leads somewhere, as text in the accent color.
    component LinkButton: PanelButton {
        id: linkButton
        contentItem: Label {
            textFormat: Text.PlainText
            text: linkButton.text
            font: linkButton.font
            color: theme.accent
            elide: Text.ElideRight
            verticalAlignment: Text.AlignVCenter
        }
    }

    component CopyButton: PanelButton {
        id: copyButton
        text: qsTr("Copy")
        implicitHeight: 24
        leftPadding: 8
        rightPadding: 8
        font.pixelSize: 11
        background: Rectangle {
            radius: Math.min(4, theme.radius)
            color: copyButton.down ? theme.colors.selection : "transparent"
            border.color: copyButton.activeFocus ? theme.accent : theme.colors.selection
        }
        contentItem: Label {
            text: copyButton.text
            font: copyButton.font
            color: theme.foreground
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
    }

    // A person or an album: its picture, its name and how many photos.
    component SubjectRow: PanelButton {
        id: subjectRow
        required property var modelData
        required property int index
        property bool round: false
        property string count: ""
        readonly property int side: round ? 34 : 26
        text: modelData.name
        Accessible.description: count
        Layout.fillWidth: true
        implicitHeight: side + 6
        contentItem: RowLayout {
            spacing: 10
            Rectangle {
                visible: subjectRow.round || picture.source.toString() !== ""
                Layout.preferredWidth: subjectRow.side
                Layout.preferredHeight: subjectRow.side
                radius: subjectRow.round ? width / 2 : 0
                color: theme.colors.selection
                Label {
                    anchors.centerIn: parent
                    visible: subjectRow.round && picture.status !== Image.Ready
                    textFormat: Text.PlainText
                    text: Array.from(subjectRow.text)[0]?.toLocaleUpperCase() ?? ""
                    font.pixelSize: 15
                    color: theme.colors.muted
                }
                Image {
                    id: picture
                    objectName: "picture"
                    anchors.fill: parent
                    fillMode: Image.PreserveAspectCrop
                    asynchronous: true
                    source: subjectRow.modelData.picture
                    sourceSize: Qt.size(96, 96)
                }
            }
            Label {
                Layout.fillWidth: true
                textFormat: Text.PlainText
                text: subjectRow.text
                font: subjectRow.font
                color: theme.foreground
                horizontalAlignment: Text.AlignLeft // by its picture from right to left too, whatever the name's letters
                elide: Text.ElideRight
            }
            Label {
                objectName: "count"
                visible: text !== ""
                text: subjectRow.count
                font: subjectRow.font
                color: theme.colors.muted
            }
        }
    }

    // Scrolls to what the keyboard reached.
    function reveal(item) {
        const top = item.mapToItem(body, 0, 0).y - 8
        const bottom = top + item.height + 16
        if (top < flick.contentY)
            flick.contentY = Math.max(0, top)
        else if (bottom > flick.contentY + flick.height)
            flick.contentY = Math.min(Math.max(0, flick.contentHeight - flick.height), bottom - flick.height)
    }

    component InfoRow: RowLayout {
        id: infoRow
        property string label: ""
        property string value: ""
        visible: value !== ""
        Layout.fillWidth: true
        spacing: 12
        Label {
            textFormat: Text.PlainText
            text: infoRow.label
            color: theme.colors.muted
            font.pixelSize: 13
            Layout.alignment: Qt.AlignTop
        }
        Label {
            textFormat: Text.PlainText
            text: infoRow.value
            color: theme.foreground
            font.pixelSize: 13
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignRight
            Layout.fillWidth: true
        }
    }

    // The offline basemap around one spot, centred, with the names of towns there is room for. `loaded`
    // once every tile in view is drawn.
    component MapTiles: Item {
        id: tileLayer
        property var spot: null
        signal loaded()

        readonly property int tiles: Math.pow(2, root.mapZoom)
        // The part of the world in view, in pixels. One value, so a new spot or size changes all of it
        // at once: separate bindings would let a tile ask for a half-updated position in between. NaN
        // without a spot, so a tile created before this is evaluated for a new spot has nothing in
        // view and requests nothing.
        readonly property rect view: {
            if (!spot)
                return Qt.rect(NaN, NaN, 0, 0)
            const lat = Math.max(-85, Math.min(85, spot.latitude)) * Math.PI / 180
            return Qt.rect((spot.longitude + 180) / 360 * tiles * 256 - width / 2,
                           (1 - Math.log(Math.tan(lat) + 1 / Math.cos(lat)) / Math.PI) / 2 * tiles * 256 - height / 2,
                           width, height)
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
                // The tile's column and row as one value, for the same reason as `view`.
                readonly property point cell: Qt.point(Math.floor(tileLayer.view.x / 256) + index % repeater.cols,
                                                       Math.floor(tileLayer.view.y / 256) + Math.floor(index / repeater.cols))
                readonly property bool inView: cell.y >= 0 && cell.y < tileLayer.tiles
                                               && cell.x * 256 - tileLayer.view.x < tileLayer.view.width
                                               && cell.y * 256 - tileLayer.view.y < tileLayer.view.height
                x: cell.x * 256 - tileLayer.view.x
                y: cell.y * 256 - tileLayer.view.y
                width: 256
                height: 256
                visible: inView
                asynchronous: true
                cache: false
                sourceSize: Qt.size(256, 256)
                source: inView
                    ? "image://maptile/" + (theme.light ? "light" : "dark") + "/" + root.mapZoom
                      + "/" + (((cell.x % tileLayer.tiles) + tileLayer.tiles) % tileLayer.tiles) + "/" + cell.y
                    : ""
                onStatusChanged: Qt.callLater(tileLayer.check)
            }
        }

        // Where the camera looked. North is up on the map.
        Canvas {
            objectName: "infoDirection"
            visible: tileLayer.spot?.direction !== undefined
            width: 88
            height: 88
            x: tileLayer.width / 2 - 44
            y: tileLayer.height / 2 - 44
            rotation: tileLayer.spot?.direction || 0
            readonly property color tint: theme.accent
            onTintChanged: requestPaint()
            onPaint: {
                const ctx = getContext("2d")
                ctx.reset()
                ctx.fillStyle = Qt.rgba(tint.r, tint.g, tint.b, 0.45)
                ctx.beginPath()
                ctx.moveTo(44, 44)
                ctx.arc(44, 44, 44, -Math.PI / 2 - 0.42, -Math.PI / 2 + 0.42)
                ctx.closePath()
                ctx.fill()
            }
        }

        // As wide as the widest style of a name.
        FontMetrics {
            id: nameMetrics
            font.pixelSize: 12
            font.weight: Font.DemiBold
        }
        // The names that fit, each clear of the map's edges, the pin and the names before it. One by the pin
        // moves up or down to make room for it.
        readonly property var names: {
            const placed = []
            if (!spot || width <= 0)
                return placed
            const box = (x, halfWidth, top, bottom) => ({ left: x - halfWidth, right: x + halfWidth, top: top, bottom: bottom })
            const pinX = width / 2, pinY = height / 2, pinReach = 8, gap = 4
            const taken = [box(pinX, pinReach, pinY - pinReach, pinY + pinReach)]
            const free = (area, apart) => area.left >= 2 && area.right <= width - 2 && area.top >= 0 && area.bottom <= height
                && !taken.some(o => area.left < o.right + apart && area.right > o.left - apart && area.top < o.bottom && area.bottom > o.top)
            for (const town of spot.towns) {
                const x = Math.round(pinX + town.x), y = Math.round(pinY + town.y)
                const half = nameMetrics.advanceWidth(town.name) / 2 + 2, tall = nameMetrics.height + 1
                const byPin = Math.abs(town.x) < half + pinReach + 4 && Math.abs(town.y) < pinReach + gap
                const underPin = Math.abs(town.x) < pinReach + 3 && Math.abs(town.y) < pinReach + 3
                const dot = box(x, 3, y - 3, y + 3)
                if (!underPin && !free(dot, 0))
                    continue
                for (const below of [false, true]) {
                    const away = pinReach - gap
                    const nameY = !byPin ? y : Math.round(below ? Math.max(y, pinY + away) : Math.min(y, pinY - away))
                    const area = below ? box(x, half, nameY + gap, nameY + gap + tall) : box(x, half, nameY - gap - tall, nameY - gap)
                    if (!free(area, 4))
                        continue
                    taken.push(area)
                    if (!underPin)
                        taken.push(dot)
                    placed.push({ name: town.name, size: town.size, x: x, y: y, below: below, shift: nameY - y, dot: !underPin })
                    break
                }
                if (placed.length === 5)
                    break
            }
            return placed
        }
        Repeater {
            model: tileLayer.names
            delegate: MapLabel {
                required property var modelData
                objectName: "infoMapName"
                x: modelData.x
                y: modelData.y
                labelKind: 2
                labelSize: modelData.size
                labelText: modelData.name
                nameBelow: modelData.below
                nameShift: modelData.shift
                dotShown: modelData.dot
            }
        }
    }

    // Left edge line between the drawer and the content it sits beside.
    Rectangle {
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        width: 1
        color: theme.colors.selection
    }

    Label {
        objectName: "infoEmpty"
        visible: !root.hasSubject
        anchors.centerIn: parent
        width: parent.width - 32
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.Wrap
        text: qsTr("Select a photo to see its details")
        color: theme.colors.muted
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
                    text: qsTr("%Ln items", "", root.shown.count || 0)
                    color: theme.foreground
                    font.pixelSize: 15
                    font.bold: true
                }
                Label {
                    text: {
                        const parts = []
                        if (root.shown.photos > 0)
                            parts.push(qsTr("%Ln photos", "", root.shown.photos))
                        if (root.shown.videos > 0)
                            parts.push(qsTr("%Ln videos", "", root.shown.videos))
                        return parts.join(", ")
                    }
                    color: theme.colors.muted
                    font.pixelSize: 12
                }
                Divider {}
                InfoRow { label: qsTr("Dates"); value: root.multi ? (root.shown.dateRange || "") : "" }
                InfoRow { label: qsTr("Places"); value: root.multi ? (root.shown.places || "") : "" }
            }

            // ---- One photo: when and where ----
            ColumnLayout {
                visible: root.hasSubject && !root.multi
                Layout.fillWidth: true
                spacing: 3

                Label {
                    objectName: "infoTitle"
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    horizontalAlignment: Text.AlignLeft
                    text: root.shown.place || root.shown.dateText || ""
                    color: theme.foreground
                    font.pixelSize: 15
                    font.bold: true
                    wrapMode: Text.Wrap
                }
                InfoLine {
                    objectName: "infoWhen"
                    readonly property string time: root.shown.timeText || ""
                    text: [root.shown.place ? root.shown.dateText : "",
                           time !== "" && root.shown.offsetText ? time + " " + root.shown.offsetText : time].filter(p => !!p).join(" · ")
                }
                InfoLine {
                    objectName: "infoAddedBy"
                    text: {
                        const members = root.shown.addedBy || []
                        if (members.length === 0)
                            return ""
                        return members.length === 1 && members[0].me ? qsTr("Added by you")
                                                                     : qsTr("Added by %1").arg(members.map(m => m.name).join(", "))
                    }
                }
            }

            // ---- People: in the photo, or in most of those selected ----
            ColumnLayout {
                objectName: "infoPeople"
                visible: root.people.length > 0
                Layout.fillWidth: true
                spacing: 2
                Divider {}
                RowLayout {
                    Layout.fillWidth: true
                    SectionTitle {
                        Layout.fillWidth: true
                        text: qsTr("People")
                    }
                    LinkButton {
                        objectName: "infoTogether"
                        visible: !root.multi && root.people.length > 1
                        text: qsTr("Together")
                        font.pixelSize: 12
                        onClicked: root.openTogether(root.people)
                    }
                }
                Repeater {
                    model: root.people
                    delegate: SubjectRow {
                        id: personRow
                        objectName: "infoPerson"
                        round: true
                        count: modelData.count > 0 ? qsTr("in %Ln", "", modelData.count) : ""
                        onClicked: root.openPerson(modelData.id, modelData.name)
                        onHoveredChanged: {
                            if (hovered)
                                root.pointedRow = index
                            else if (root.pointedRow === index)
                                root.pointedRow = -1
                        }
                        onActiveFocusChanged: {
                            if (activeFocus)
                                root.focusedRow = index
                            else if (root.focusedRow === index)
                                root.focusedRow = -1
                        }
                        Component.onDestruction: {
                            if (root && root.pointedRow === personRow.index)
                                root.pointedRow = -1
                            if (root && root.focusedRow === personRow.index)
                                root.focusedRow = -1
                        }
                    }
                }
            }

            // ---- Albums ----
            ColumnLayout {
                objectName: "infoAlbums"
                visible: root.albums.length > 0
                Layout.fillWidth: true
                spacing: 2
                Divider {}
                SectionTitle { text: qsTr("Albums") }
                Repeater {
                    model: root.albums
                    delegate: SubjectRow {
                        objectName: "infoAlbum"
                        count: {
                            const _lang = translator.language // a bare number has no qsTr to follow it
                            const n = modelData.count
                            return root.multi && n === root.shown.count ? qsTr("all %Ln", "", n) : n.toLocaleString(Qt.locale(), "f", 0)
                        }
                        onClicked: root.openAlbum(modelData.source, modelData.id)
                    }
                }
            }

            // ---- Place ----
            ColumnLayout {
                objectName: "infoPlace"
                visible: root.hasLocation && !root.multi
                Layout.fillWidth: true
                spacing: 6
                Divider { Layout.bottomMargin: 2 }
                SectionTitle { text: qsTr("Place") }

                // Offline basemap around the photo; a click opens Places there.
                Item {
                    id: mapThumb
                    objectName: "infoMap"
                    Layout.fillWidth: true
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
                        ? ({ latitude: root.shown.latitude, longitude: root.shown.longitude,
                             direction: root.shown.direction, towns: root.shown.townsAround || [] }) : null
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
                        radius: Math.min(6, theme.radius)
                        color: theme.colors.selection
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
                        objectName: "infoPin"
                        width: 12
                        height: 12
                        radius: 6
                        x: mapThumb.width / 2 - 6
                        y: mapThumb.height / 2 - 6
                        color: theme.accent
                        border.color: theme.background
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
                    Layout.fillWidth: true
                    spacing: 8
                    Label {
                        objectName: "infoGps"
                        text: root.shown.gpsText || ""
                        color: theme.colors.muted
                        font.pixelSize: 12
                        Layout.fillWidth: true
                        elide: Text.ElideRight
                    }
                    CopyButton {
                        objectName: "infoCopyGps"
                        Accessible.name: qsTr("Copy coordinates")
                        onClicked: root.copyCoordinates()
                    }
                }

                LinkButton {
                    objectName: "infoThatDay"
                    visible: root.shown.thatDay > 1
                    implicitHeight: 22
                    text: qsTr("%Ln photos here that day", "", root.shown.thatDay || 0)
                    onClicked: root.openTown(root.shown.town, root.shown.day, root.shown.day)
                }
                Flow {
                    objectName: "infoYears"
                    visible: root.years.length > 0
                    Layout.fillWidth: true
                    spacing: 6 // also between the lines, so the rest of the gap in one is padding
                    Label {
                        height: 22
                        rightPadding: 6
                        text: qsTr("Also here in")
                        color: theme.colors.muted
                        font.pixelSize: 13
                        verticalAlignment: Text.AlignVCenter
                    }
                    Repeater {
                        model: root.years
                        delegate: LinkButton {
                            required property int modelData
                            objectName: "infoYear"
                            implicitHeight: 22
                            rightPadding: 6
                            text: String(modelData)
                            onClicked: root.openTown(root.shown.town, modelData * 10000 + 101, modelData * 10000 + 1231)
                        }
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
                SectionTitle { text: qsTr("Camera") }
                InfoLine {
                    text: root.shown.camera || ""
                    font.pixelSize: 13
                    color: theme.foreground
                }
                InfoLine {
                    text: root.shown.lens || ""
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
                    radius: Math.min(6, theme.radius)
                    color: "transparent"
                    border.color: theme.colors.selection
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
                                color: theme.foreground
                                font.pixelSize: 12
                                fontSizeMode: Text.HorizontalFit
                                minimumPixelSize: 10
                                elide: Text.ElideRight
                                horizontalAlignment: Text.AlignHCenter
                                Layout.fillWidth: true
                                HoverHandler { id: exposureHover }
                                PlainToolTip {
                                    objectName: "infoExposureTip"
                                    text: exposurePart.text
                                    visible: exposureHover.hovered && exposurePart.truncated
                                    delay: 400
                                }
                            }
                        }
                    }
                }
            }

            // ---- Cameras of those selected ----
            ColumnLayout {
                objectName: "infoCameras"
                visible: root.cameras.length > 0
                Layout.fillWidth: true
                spacing: 3
                Divider {}
                SectionTitle { text: qsTr("Cameras") }
                Repeater {
                    model: root.cameras
                    delegate: InfoRow {
                        required property var modelData
                        objectName: "infoCameraRow"
                        label: modelData.name
                        value: {
                            const _lang = translator.language
                            return modelData.count.toLocaleString(Qt.locale(), "f", 0)
                        }
                    }
                }
            }

            // ---- File: its name, and the rest on demand ----
            ColumnLayout {
                visible: root.hasSubject && !root.multi
                Layout.fillWidth: true
                spacing: 3
                Divider {}
                PanelButton {
                    id: fileButton
                    objectName: "infoFile"
                    Layout.fillWidth: true
                    implicitHeight: 24
                    text: root.shown.filename || qsTr("File")
                    Accessible.description: fileMore.text
                    onClicked: root.fileToggled()
                    contentItem: RowLayout {
                        spacing: 12
                        Label {
                            objectName: "infoFilename"
                            Layout.fillWidth: true
                            textFormat: Text.PlainText
                            horizontalAlignment: Text.AlignLeft
                            text: fileButton.text
                            color: theme.foreground
                            font: fileButton.font
                            elide: Text.ElideMiddle
                        }
                        Label {
                            id: fileMore
                            text: root.fileOpen ? qsTr("Less") : qsTr("Details")
                            color: theme.colors.muted
                            font: fileButton.font
                        }
                    }
                }
                ColumnLayout {
                    objectName: "infoFileDetails"
                    visible: root.fileOpen
                    Layout.fillWidth: true
                    spacing: 3
                    InfoRow { label: qsTr("Size"); value: root.shown.sizeText || "" }
                    InfoRow { label: qsTr("Format"); value: root.shown.formatText || "" }
                    InfoRow { label: qsTr("Duration"); value: root.shown.durationText || "" }
                    InfoRow { label: qsTr("Added"); value: root.shown.addedText || "" }
                    InfoRow {
                        label: qsTr("Status")
                        value: {
                            const d = root.shown
                            const f = []
                            if (d.isFavorite) f.push(qsTr("Favorite"))
                            if (d.isLivePhoto) f.push(qsTr("Live Photo"))
                            if (d.isEdited) f.push(qsTr("Edited"))
                            return f.join(", ")
                        }
                    }
                    InfoRow {
                        objectName: "infoLibrary"
                        label: qsTr("Library")
                        value: {
                            if (root.shown.library === "shared") return qsTr("Shared Library")
                            if (root.shown.library === "personal") return qsTr("Personal Library")
                            return ""
                        }
                    }
                }
            }

            // ---- Text the index read in it: last, as it can be long ----
            ColumnLayout {
                objectName: "infoTextSection"
                visible: !!root.shown.text && !root.multi
                Layout.fillWidth: true
                spacing: 4
                Divider {}
                RowLayout {
                    Layout.fillWidth: true
                    SectionTitle {
                        Layout.fillWidth: true
                        text: qsTr("Text")
                    }
                    CopyButton {
                        objectName: "infoCopyText"
                        Accessible.name: qsTr("Copy text")
                        onClicked: root.copyText(root.shown.text)
                    }
                }
                Item {
                    Layout.fillWidth: true
                    implicitHeight: photoText.expanded ? photoText.contentHeight : photoText.cut
                    clip: !photoText.expanded
                    TextEdit {
                        id: photoText
                        objectName: "infoText"
                        // The most that can fit in the lines shown: a page of text takes long to lay out.
                        readonly property int glance: 1000
                        readonly property int lines: 6
                        readonly property string all: root.multi ? "" : root.shown.text || ""
                        property bool expanded: false
                        readonly property bool longer: lineCount > lines || (!expanded && all.length > glance)
                        // The height of the first lines, which aren't all as high as each other.
                        readonly property real cut: {
                            let bottom = contentHeight
                            if (lineCount > lines) {
                                bottom = 0
                                for (let i = 0; i < lines; ++i) {
                                    const line = positionToRectangle(positionAt(0, bottom + 1))
                                    bottom = line.y + line.height
                                }
                            }
                            return bottom
                        }
                        width: parent.width
                        textFormat: TextEdit.PlainText
                        text: expanded ? all : all.slice(0, glance)
                        readOnly: true
                        selectByMouse: true
                        wrapMode: TextEdit.Wrap
                        color: theme.foreground
                        selectionColor: theme.accent
                        selectedTextColor: theme.accentForeground
                        font.pixelSize: 13
                        Accessible.role: Accessible.StaticText
                        Accessible.name: all
                        // Ctrl+C is the selected text's, and else the photo's as everywhere.
                        Keys.onShortcutOverride: event => {
                            event.accepted = (event.matches(StandardKey.Copy) && selectedText !== "") || event.matches(StandardKey.SelectAll)
                        }
                        Keys.onPressed: event => {
                            if (event.matches(StandardKey.Copy) && selectedText !== "") {
                                root.copyText(selectedText)
                                event.accepted = true
                            } else if (event.matches(StandardKey.SelectAll)) {
                                selectAll()
                                event.accepted = true
                            }
                        }
                    }
                }
                LinkButton {
                    objectName: "infoTextMore"
                    visible: photoText.longer
                    font.pixelSize: 12
                    text: photoText.expanded ? qsTr("Show Less") : qsTr("Show All")
                    onClicked: photoText.expanded = !photoText.expanded
                }
                Repeater {
                    model: root.links
                    delegate: LinkButton {
                        id: link
                        required property var modelData
                        objectName: "infoLink"
                        // All of an address that is cut off: its end may be what tells where it leads.
                        PlainToolTip {
                            visible: (link.hovered || link.activeFocus) && link.width < link.implicitWidth
                            delay: 300
                            text: link.text
                        }
                        Layout.fillWidth: true
                        Layout.maximumWidth: implicitWidth
                        implicitHeight: 22
                        text: modelData.label
                        Accessible.role: Accessible.Link
                        onClicked: root.openLink(modelData.url)
                    }
                }
            }
        }
    }
}

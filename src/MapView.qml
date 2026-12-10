import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// Lazy-loaded via Loader in Main.qml when Places (Map) is opened:
// zero startup cost, zero idle RAM, and zero network calls until opened.
Item {
    id: root
    objectName: "mapView"

    property var controller: null
    property var backendRef: null
    property color backgroundColor: "#141414"
    property color surfaceColor: "#1E1E1E"
    property color foregroundColor: "#FFFFFF"
    property color mutedColor: "#9A9A9A"
    property color selectionColor: "#333333"
    property color accentColor: "#4DA3FF"
    property color accentForegroundColor: "#000000"
    property bool lightTheme: false
    property int cornerRadius: 8
    property string languageKey: "en"

    property int thumbRetryRev: 0

    readonly property string tileStyle: root.lightTheme ? "light" : "dark"
    readonly property color oceanColor: root.lightTheme ? "#D8E5F0" : "#121C26"
    readonly property color gridLineColor: root.lightTheme ? "#22000000" : "#22FFFFFF"

    function formatClusterCount(n) {
        if (n >= 1000000)
            return (n / 1000000).toFixed(1) + "M"
        if (n >= 1000)
            return (n / 1000).toFixed(1) + "k"
        return String(n)
    }

    Connections {
        target: root.backendRef
        function onAssetThumbReady(key) {
            root.thumbRetryRev += 1
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // Top toolbar matching Grid view header height (48px)
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 48
            color: root.backgroundColor

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 16
                anchors.rightMargin: 16
                spacing: 10

                Label {
                    objectName: "mapHeading"
                    text: {
                        const _l = root.languageKey
                        return qsTr("Places")
                    }
                    font.pixelSize: 16
                    font.bold: true
                    color: root.foregroundColor
                }

                Label {
                    objectName: "mapCountLabel"
                    text: {
                        const _l = root.languageKey
                        return qsTr("%Ln geotagged photos", "", root.controller ? root.controller.totalGeoCount : 0)
                    }
                    font.pixelSize: 13
                    color: root.mutedColor
                }

                // Clickable pill to browse all photos currently visible in the map viewport
                Button {
                    id: visiblePhotosBtn
                    objectName: "mapVisiblePhotosButton"
                    visible: root.controller && root.controller.visiblePhotoCount > 0
                    implicitHeight: 28
                    leftPadding: 10
                    rightPadding: 10
                    focusPolicy: Qt.NoFocus
                    Accessible.role: Accessible.Button
                    Accessible.name: text
                    text: {
                        const _l = root.languageKey
                        return qsTr("View %Ln in area", "", root.controller ? root.controller.visiblePhotoCount : 0)
                    }
                    onClicked: {
                        if (root.controller)
                            root.controller.openVisiblePhotosDrawer()
                    }
                    background: Rectangle {
                        radius: Math.min(14, root.cornerRadius + 6)
                        color: visiblePhotosBtn.hovered ? root.selectionColor : root.surfaceColor
                        border.color: root.selectionColor
                        border.width: 1
                    }
                    contentItem: Label {
                        text: visiblePhotosBtn.text
                        font.pixelSize: 12
                        color: root.accentColor
                        font.bold: true
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                }

                Item { Layout.fillWidth: true }

                Button {
                    id: tilesToggleBtn
                    objectName: "mapTilesToggleButton"
                    visible: root.controller && root.controller.hasCustomTileSource
                    enabled: root.controller && !root.controller.offline
                    implicitHeight: 32
                    leftPadding: 10
                    rightPadding: 10
                    focusPolicy: Qt.NoFocus
                    Accessible.role: Accessible.Button
                    Accessible.name: text
                    text: {
                        const _l = root.languageKey
                        if (!root.controller || root.controller.offline)
                            return qsTr("Offline map")
                        return root.controller.tilesEnabled ? qsTr("Map tiles: On") : qsTr("Map tiles: Off")
                    }
                    onClicked: {
                        if (root.controller)
                            root.controller.tilesEnabled = !root.controller.tilesEnabled
                    }
                    background: Rectangle {
                        radius: Math.min(6, root.cornerRadius)
                        color: tilesToggleBtn.down ? root.selectionColor : root.backgroundColor
                        border.color: tilesToggleBtn.hovered ? root.mutedColor : root.selectionColor
                        border.width: 1
                    }
                    contentItem: Label {
                        text: tilesToggleBtn.text
                        font.pixelSize: 12
                        color: tilesToggleBtn.enabled ? root.foregroundColor : root.mutedColor
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                }

                Button {
                    id: fitAllBtn
                    objectName: "mapFitAllButton"
                    visible: root.controller && root.controller.totalGeoCount > 0
                    implicitHeight: 32
                    leftPadding: 10
                    rightPadding: 10
                    focusPolicy: Qt.NoFocus
                    Accessible.role: Accessible.Button
                    Accessible.name: text
                    text: {
                        const _l = root.languageKey
                        return qsTr("Fit All")
                    }
                    onClicked: {
                        if (root.controller)
                            root.controller.fitAllPhotos()
                    }
                    background: Rectangle {
                        radius: Math.min(6, root.cornerRadius)
                        color: fitAllBtn.down ? root.selectionColor : root.backgroundColor
                        border.color: fitAllBtn.hovered ? root.mutedColor : root.selectionColor
                        border.width: 1
                    }
                    contentItem: Label {
                        text: fitAllBtn.text
                        font.pixelSize: 12
                        color: root.foregroundColor
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                }
            }
        }

        // Divider under top toolbar
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 1
            color: root.selectionColor
        }

        // Map viewport + slide-up cluster photo drawer
        Item {
            id: mapStage
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true

            // Interactive map surface
            Item {
                id: mapViewport
                objectName: "mapViewport"
                anchors.top: parent.top
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: clusterDrawer.visible ? clusterDrawer.top : parent.bottom
                clip: true

                onWidthChanged: {
                    if (root.controller && width > 0)
                        root.controller.viewportWidth = width
                    graticuleCanvas.requestPaint()
                }
                onHeightChanged: {
                    if (root.controller && height > 0)
                        root.controller.viewportHeight = height
                    graticuleCanvas.requestPaint()
                }
                Component.onCompleted: {
                    if (root.controller) {
                        if (width > 0)
                            root.controller.viewportWidth = width
                        if (height > 0)
                            root.controller.viewportHeight = height
                    }
                }

                // Ocean/base backdrop
                Rectangle {
                    anchors.fill: parent
                    color: root.oceanColor
                }

                // Crisp offline / loading graticule backdrop
                Canvas {
                    id: graticuleCanvas
                    anchors.fill: parent
                    renderStrategy: Canvas.Cooperative

                    Connections {
                        target: root.controller
                        function onViewportChanged() {
                            graticuleCanvas.requestPaint()
                        }
                    }

                    onPaint: {
                        const ctx = getContext("2d")
                        ctx.clearRect(0, 0, width, height)
                        if (!root.controller || width <= 0 || height <= 0)
                            return

                        const z = root.controller.zoom
                        const worldPx = 256.0 * Math.pow(2.0, z)
                        const centerLat = root.controller.centerLat
                        const centerLon = root.controller.centerLon
                        const rad = Math.max(-85.0511, Math.min(85.0511, centerLat)) * Math.PI / 180.0
                        const s = Math.sin(rad)
                        const centerWY = 0.5 - Math.log((1 + s) / (1 - s)) / (4 * Math.PI)
                        const centerWX = (centerLon + 180.0) / 360.0

                        // Pick clean degree spacing based on zoom level
                        let stepDeg = 30
                        if (z >= 12) stepDeg = 0.05
                        else if (z >= 9) stepDeg = 0.5
                        else if (z >= 6) stepDeg = 2
                        else if (z >= 4) stepDeg = 10

                        ctx.strokeStyle = root.gridLineColor
                        ctx.lineWidth = 1
                        ctx.beginPath()

                        // Vertical meridians
                        const halfDegLon = Math.min(180, (width / worldPx) * 180.0 + stepDeg)
                        const startLon = Math.floor((centerLon - halfDegLon) / stepDeg) * stepDeg
                        const endLon = centerLon + halfDegLon
                        for (let lon = startLon; lon <= endLon; lon += stepDeg) {
                            const wx = (lon + 180.0) / 360.0
                            const sx = width * 0.5 + (wx - centerWX) * worldPx
                            if (sx >= -2 && sx <= width + 2) {
                                ctx.moveTo(Math.round(sx) + 0.5, 0)
                                ctx.lineTo(Math.round(sx) + 0.5, height)
                            }
                        }

                        // Horizontal parallels
                        for (let lat = -80; lat <= 80; lat += stepDeg) {
                            const lrad = lat * Math.PI / 180.0
                            const ls = Math.sin(lrad)
                            const wy = 0.5 - Math.log((1 + ls) / (1 - ls)) / (4 * Math.PI)
                            const sy = height * 0.5 + (wy - centerWY) * worldPx
                            if (sy >= -2 && sy <= height + 2) {
                                ctx.moveTo(0, Math.round(sy) + 0.5)
                                ctx.lineTo(width, Math.round(sy) + 0.5)
                            }
                        }
                        ctx.stroke()
                    }
                }

                // Slippy Map tile layer (bundled offline basemap by default; optional custom online tiles)
                Item {
                    id: tileLayer
                    objectName: "mapTileLayer"
                    anchors.fill: parent
                    visible: root.controller !== null

                    Repeater {
                        model: root.controller ? root.controller.visibleTiles : []
                        delegate: Image {
                            required property var modelData
                            readonly property int pxX: Math.round(modelData.screenX)
                            readonly property int pxY: Math.round(modelData.screenY)
                            x: pxX
                            y: pxY
                            width: Math.max(1, Math.round(modelData.screenX + modelData.tileSize) - pxX)
                            height: Math.max(1, Math.round(modelData.screenY + modelData.tileSize) - pxY)
                            asynchronous: true
                            cache: false
                            smooth: true
                            fillMode: Image.Stretch
                            source: "image://maptile/" + root.tileStyle + "/"
                                    + modelData.z + "/" + modelData.x + "/" + modelData.y
                                    + (root.controller && root.controller.tileRevision > 0
                                       ? "?v=" + root.controller.tileRevision : "")
                        }
                    }
                }

                // Pan / wheel zoom / double-click zoom surface
                MouseArea {
                    id: mapPanArea
                    objectName: "mapPanArea"
                    anchors.fill: parent
                    acceptedButtons: Qt.LeftButton
                    hoverEnabled: false
                    cursorShape: pressed ? Qt.ClosedHandCursor : Qt.OpenHandCursor

                    property real lastX: 0
                    property real lastY: 0

                    onPressed: function(mouse) {
                        lastX = mouse.x
                        lastY = mouse.y
                    }
                    onPositionChanged: function(mouse) {
                        if (!pressed || !root.controller)
                            return
                        const dx = mouse.x - lastX
                        const dy = mouse.y - lastY
                        lastX = mouse.x
                        lastY = mouse.y
                        if (Math.abs(dx) > 0.1 || Math.abs(dy) > 0.1)
                            root.controller.panByPixels(dx, dy)
                    }
                    onDoubleClicked: function(mouse) {
                        if (root.controller)
                            root.controller.zoomAt(1.5, mouse.x, mouse.y)
                    }
                    onWheel: function(wheel) {
                        if (!root.controller)
                            return
                        const delta = wheel.angleDelta.y !== 0
                            ? (wheel.angleDelta.y / 120.0) * 0.65
                            : (wheel.pixelDelta.y / 120.0) * 0.5
                        if (Math.abs(delta) > 0.001) {
                            root.controller.zoomAt(delta, wheel.x, wheel.y)
                            wheel.accepted = true
                        }
                    }
                }

                // Clustered Photo Pins layer (Apple Photos / Google Photos style)
                Item {
                    id: pinsLayer
                    objectName: "mapPinsLayer"
                    anchors.fill: parent

                    Repeater {
                        id: pinsRepeater
                        objectName: "mapPinsRepeater"
                        model: root.controller ? root.controller.clusters : []

                        delegate: Item {
                            id: pinRoot
                            required property var modelData
                            required property int index
                            objectName: "mapPin_" + index

                            readonly property bool isCluster: modelData.count > 1
                            readonly property bool isSelected: Boolean(modelData.selected)
                            readonly property bool isHovered: pinMouse.containsMouse

                            width: 62
                            height: 68
                            x: Math.round(modelData.x - width * 0.5)
                            y: Math.round(modelData.y - height)
                            z: isHovered ? 20 : (isSelected ? 15 : (isCluster ? 5 : 2))
                            scale: isHovered ? 1.08 : 1.0
                            transformOrigin: Item.Bottom

                            Accessible.role: Accessible.Button
                            Accessible.name: {
                                const _l = root.languageKey
                                if (pinRoot.isCluster)
                                    return qsTr("%Ln photos at this location", "", pinRoot.modelData.count)
                                return pinRoot.modelData.coverFilename || qsTr("Photo on map")
                            }

                            Behavior on scale {
                                NumberAnimation { duration: 110; easing.type: Easing.OutCubic }
                            }

                            // Subtle stacked card behind multi-photo clusters
                            Rectangle {
                                visible: pinRoot.isCluster
                                x: 6
                                y: 0
                                width: 54
                                height: 54
                                radius: Math.min(10, root.cornerRadius + 4)
                                color: root.surfaceColor
                                border.color: "#88FFFFFF"
                                border.width: 1.5
                                rotation: 5
                                opacity: 0.9
                            }

                            // Pointer triangle anchored at bottom center
                            Rectangle {
                                anchors.horizontalCenter: parent.horizontalCenter
                                y: 54
                                width: 12
                                height: 12
                                rotation: 45
                                color: pinRoot.isSelected ? root.accentColor : "#FFFFFF"
                                border.color: "#44000000"
                                border.width: 1
                            }

                            // Main photo thumbnail frame
                            Rectangle {
                                id: pinFrame
                                x: 3
                                y: 4
                                width: 56
                                height: 56
                                radius: Math.min(10, root.cornerRadius + 4)
                                color: root.surfaceColor
                                border.color: pinRoot.isSelected ? root.accentColor : "#FFFFFF"
                                border.width: pinRoot.isSelected ? 3 : 2.5

                                Rectangle {
                                    anchors.fill: parent
                                    anchors.margins: 2.5
                                    radius: Math.max(2, pinFrame.radius - 2)
                                    clip: true
                                    color: root.selectionColor

                                    Image {
                                        anchors.fill: parent
                                        asynchronous: true
                                        cache: false
                                        fillMode: Image.PreserveAspectCrop
                                        source: pinRoot.modelData.coverThumbUrl
                                                ? (pinRoot.modelData.coverThumbUrl + (root.thumbRetryRev > 0 ? "?v=" + root.thumbRetryRev : ""))
                                                : ""
                                        sourceSize: Qt.size(
                                            Math.ceil(56 * Screen.devicePixelRatio),
                                            Math.ceil(56 * Screen.devicePixelRatio)
                                        )
                                    }

                                    // Small video indicator
                                    Rectangle {
                                        visible: Boolean(pinRoot.modelData.isVideo)
                                        anchors.bottom: parent.bottom
                                        anchors.left: parent.left
                                        anchors.margins: 3
                                        width: 16
                                        height: 16
                                        radius: 8
                                        color: "#AA000000"
                                        Label {
                                            anchors.centerIn: parent
                                            anchors.horizontalCenterOffset: 1
                                            text: "▶"
                                            font.pixelSize: 8
                                            color: "#FFFFFF"
                                        }
                                    }
                                }
                            }

                            // Multi-photo cluster count badge pill
                            Rectangle {
                                visible: pinRoot.isCluster
                                anchors.top: parent.top
                                anchors.right: parent.right
                                height: 20
                                width: Math.max(22, countBadgeLabel.implicitWidth + 10)
                                radius: 10
                                color: root.accentColor
                                border.color: "#FFFFFF"
                                border.width: 1.5

                                Label {
                                    id: countBadgeLabel
                                    anchors.centerIn: parent
                                    text: root.formatClusterCount(pinRoot.modelData.count)
                                    font.pixelSize: 10
                                    font.bold: true
                                    color: root.accentForegroundColor
                                }
                            }

                            MouseArea {
                                id: pinMouse
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    if (root.controller)
                                        root.controller.activateCluster(pinRoot.modelData.clusterIndex)
                                }
                            }
                        }
                    }
                }

                // Floating Zoom + Fit controls (bottom-right)
                Rectangle {
                    id: zoomControls
                    objectName: "mapZoomControls"
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    anchors.margins: 16
                    z: 30
                    width: 38
                    height: 114
                    radius: Math.min(8, root.cornerRadius + 2)
                    color: root.backgroundColor
                    border.color: root.selectionColor
                    border.width: 1

                    ColumnLayout {
                        anchors.fill: parent
                        spacing: 0

                        Button {
                            id: zoomInBtn
                            objectName: "mapZoomInButton"
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            focusPolicy: Qt.NoFocus
                            Accessible.role: Accessible.Button
                            Accessible.name: qsTr("Zoom in")
                            text: "+"
                            onClicked: {
                                if (root.controller)
                                    root.controller.zoomIn()
                            }
                            background: Rectangle {
                                radius: Math.min(7, root.cornerRadius + 1)
                                color: zoomInBtn.down ? root.selectionColor : (zoomInBtn.hovered ? root.surfaceColor : "transparent")
                            }
                            contentItem: Label {
                                text: zoomInBtn.text
                                font.pixelSize: 18
                                font.bold: true
                                color: root.foregroundColor
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                            }
                        }

                        Rectangle {
                            Layout.fillWidth: true
                            Layout.preferredHeight: 1
                            color: root.selectionColor
                        }

                        Button {
                            id: zoomOutBtn
                            objectName: "mapZoomOutButton"
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            focusPolicy: Qt.NoFocus
                            Accessible.role: Accessible.Button
                            Accessible.name: qsTr("Zoom out")
                            text: "−"
                            onClicked: {
                                if (root.controller)
                                    root.controller.zoomOut()
                            }
                            background: Rectangle {
                                color: zoomOutBtn.down ? root.selectionColor : (zoomOutBtn.hovered ? root.surfaceColor : "transparent")
                            }
                            contentItem: Label {
                                text: zoomOutBtn.text
                                font.pixelSize: 18
                                font.bold: true
                                color: root.foregroundColor
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                            }
                        }

                        Rectangle {
                            Layout.fillWidth: true
                            Layout.preferredHeight: 1
                            color: root.selectionColor
                        }

                        Button {
                            id: zoomFitBtn
                            objectName: "mapZoomFitButton"
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            focusPolicy: Qt.NoFocus
                            Accessible.role: Accessible.Button
                            Accessible.name: qsTr("Fit all photos")
                            text: "◎"
                            onClicked: {
                                if (root.controller)
                                    root.controller.fitAllPhotos()
                            }
                            background: Rectangle {
                                radius: Math.min(7, root.cornerRadius + 1)
                                color: zoomFitBtn.down ? root.selectionColor : (zoomFitBtn.hovered ? root.surfaceColor : "transparent")
                            }
                            contentItem: Label {
                                text: zoomFitBtn.text
                                font.pixelSize: 14
                                color: root.foregroundColor
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                            }
                        }
                    }
                }

                // Subtle basemap attribution badge
                Rectangle {
                    visible: root.controller !== null
                    anchors.left: parent.left
                    anchors.bottom: parent.bottom
                    anchors.margins: 10
                    z: 25
                    radius: 4
                    color: root.lightTheme ? "#CCFFFFFF" : "#AA000000"
                    width: attrLabel.implicitWidth + 12
                    height: attrLabel.implicitHeight + 6

                    Label {
                        id: attrLabel
                        objectName: "mapAttributionLabel"
                        anchors.centerIn: parent
                        text: {
                            const _l = root.languageKey
                            if (root.controller && root.controller.hasCustomTileSource && root.controller.tilesEnabled)
                                return qsTr("Custom map tiles")
                            return "Natural Earth"
                        }
                        font.pixelSize: 10
                        color: root.lightTheme ? "#333333" : "#CCCCCC"
                    }
                }

                // Loading indicator while geo index loads off-thread
                Rectangle {
                    visible: root.controller && root.controller.loading
                    anchors.horizontalCenter: parent.horizontalCenter
                    anchors.top: parent.top
                    anchors.topMargin: 16
                    z: 35
                    radius: 16
                    color: root.surfaceColor
                    border.color: root.selectionColor
                    border.width: 1
                    width: loadingRow.implicitWidth + 24
                    height: 34

                    RowLayout {
                        id: loadingRow
                        anchors.centerIn: parent
                        spacing: 8
                        BusyIndicator {
                            running: parent.visible
                            implicitWidth: 16
                            implicitHeight: 16
                        }
                        Label {
                            text: {
                                const _l = root.languageKey
                                return qsTr("Loading photo locations…")
                            }
                            font.pixelSize: 12
                            color: root.foregroundColor
                        }
                    }
                }

                // Empty state when no geotagged photos exist yet
                Rectangle {
                    objectName: "mapEmptyState"
                    visible: root.controller && !root.controller.loading && root.controller.totalGeoCount === 0
                    anchors.centerIn: parent
                    z: 30
                    width: Math.min(380, parent.width - 48)
                    height: emptyCol.implicitHeight + 36
                    radius: Math.min(12, root.cornerRadius + 4)
                    color: root.backgroundColor
                    border.color: root.selectionColor
                    border.width: 1

                    ColumnLayout {
                        id: emptyCol
                        anchors.fill: parent
                        anchors.margins: 18
                        spacing: 8

                        Label {
                            Layout.fillWidth: true
                            horizontalAlignment: Text.AlignHCenter
                            text: {
                                const _l = root.languageKey
                                return qsTr("No photos with location yet")
                            }
                            font.pixelSize: 16
                            font.bold: true
                            color: root.foregroundColor
                        }

                        Label {
                            Layout.fillWidth: true
                            horizontalAlignment: Text.AlignHCenter
                            wrapMode: Text.Wrap
                            font.pixelSize: 12
                            color: root.mutedColor
                            text: {
                                const _l = root.languageKey
                                return qsTr("Photos with GPS coordinates from iCloud appear here automatically as your library syncs.")
                            }
                        }
                    }
                }
            }

            // Bottom Cluster Photo Drawer (opens when clicking a cluster or "View in area")
            Rectangle {
                id: clusterDrawer
                objectName: "mapClusterDrawer"
                visible: root.controller && root.controller.drawerOpen
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: Math.min(236, Math.max(170, parent.height * 0.38))
                color: root.backgroundColor
                z: 40

                Rectangle {
                    anchors.top: parent.top
                    anchors.left: parent.left
                    anchors.right: parent.right
                    height: 1
                    color: root.selectionColor
                }

                ColumnLayout {
                    anchors.fill: parent
                    anchors.topMargin: 1
                    spacing: 0

                    // Drawer header bar
                    RowLayout {
                        Layout.fillWidth: true
                        Layout.preferredHeight: 38
                        Layout.leftMargin: 14
                        Layout.rightMargin: 10
                        spacing: 8

                        Label {
                            objectName: "mapDrawerTitle"
                            text: root.controller ? root.controller.drawerTitle : ""
                            font.pixelSize: 13
                            font.bold: true
                            color: root.foregroundColor
                            Layout.fillWidth: true
                            elide: Text.ElideRight
                        }

                        Button {
                            id: closeDrawerBtn
                            objectName: "mapDrawerCloseButton"
                            implicitWidth: 28
                            implicitHeight: 28
                            focusPolicy: Qt.NoFocus
                            Accessible.role: Accessible.Button
                            Accessible.name: qsTr("Close")
                            text: "×"
                            onClicked: {
                                if (root.controller)
                                    root.controller.closeDrawer()
                            }
                            background: Rectangle {
                                radius: Math.min(6, root.cornerRadius)
                                color: closeDrawerBtn.hovered ? root.selectionColor : "transparent"
                            }
                            contentItem: Label {
                                text: closeDrawerBtn.text
                                font.pixelSize: 16
                                color: root.foregroundColor
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                            }
                        }
                    }

                    // Horizontal strip / grid of photos inside the selected cluster
                    ListView {
                        id: drawerList
                        objectName: "mapDrawerList"
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        Layout.leftMargin: 12
                        Layout.rightMargin: 12
                        Layout.bottomMargin: 10
                        orientation: ListView.Horizontal
                        clip: true
                        spacing: 8
                        model: root.controller ? root.controller.drawerPhotos : []

                        delegate: Rectangle {
                            id: drawerTile
                            required property var modelData
                            required property int index
                            objectName: "mapDrawerTile_" + index

                            width: Math.max(96, ListView.view.height - 8)
                            height: ListView.view.height - 4
                            radius: Math.min(6, root.cornerRadius)
                            clip: true
                            color: root.surfaceColor
                            border.color: drawerTileMouse.containsMouse ? root.accentColor : root.selectionColor
                            border.width: drawerTileMouse.containsMouse ? 2 : 1

                            Accessible.role: Accessible.Button
                            Accessible.name: modelData.filename || qsTr("Open photo")

                            Image {
                                anchors.fill: parent
                                asynchronous: true
                                cache: false
                                fillMode: Image.PreserveAspectCrop
                                source: drawerTile.modelData.thumbUrl
                                        ? (drawerTile.modelData.thumbUrl + (root.thumbRetryRev > 0 ? "?v=" + root.thumbRetryRev : ""))
                                        : ""
                                sourceSize: Qt.size(
                                    Math.ceil(drawerTile.width * Screen.devicePixelRatio),
                                    Math.ceil(drawerTile.height * Screen.devicePixelRatio)
                                )
                            }

                            // Subtle bottom gradient caption
                            Rectangle {
                                anchors.left: parent.left
                                anchors.right: parent.right
                                anchors.bottom: parent.bottom
                                height: 24
                                color: "#99000000"

                                Label {
                                    anchors.fill: parent
                                    anchors.leftMargin: 6
                                    anchors.rightMargin: 6
                                    verticalAlignment: Text.AlignVCenter
                                    text: drawerTile.modelData.dateText || drawerTile.modelData.filename || ""
                                    font.pixelSize: 10
                                    color: "#FFFFFF"
                                    elide: Text.ElideRight
                                }
                            }

                            // Video badge
                            Rectangle {
                                visible: Boolean(drawerTile.modelData.isVideo)
                                anchors.top: parent.top
                                anchors.left: parent.left
                                anchors.margins: 5
                                radius: 4
                                color: "#B3000000"
                                width: vidLbl.implicitWidth + 8
                                height: 16
                                Label {
                                    id: vidLbl
                                    anchors.centerIn: parent
                                    text: {
                                        const _l = root.languageKey
                                        return qsTr("VIDEO")
                                    }
                                    font.pixelSize: 9
                                    font.bold: true
                                    color: "#FFFFFF"
                                }
                            }

                            MouseArea {
                                id: drawerTileMouse
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    if (root.controller)
                                        root.controller.openDrawerPhoto(drawerTile.index)
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

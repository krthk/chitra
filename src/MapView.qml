import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import QtQuick.Templates as T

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
    readonly property color badgeFill: "#8C000000" // as Main.qml's
    property string languageKey: "en"
    property real surfaceScale: 1.0
    // Shown after a link out of a photo's context (Show on map) lands here.
    property string backText: ""
    // Extra room at the start of the header for the window's "Show sidebar" button.
    property int headerInset: 0

    property var searchResults: []
    property bool searchPopupOpen: false
    property int searchIndex: 0 // the result Enter opens
    // The place the search field was used to go to, while the field has its name: the map has no room for the names of
    // many towns, states and even countries at the zoom they are shown at, and of some at any (#899).
    property var pickedPlace: null
    property bool narrowSearchExpanded: false
    readonly property bool compactSearch: root.width < 520
    onCompactSearchChanged: {
        if (compactSearch)
            narrowSearchExpanded = placeSearchInput.activeFocus || searchPopupOpen
        else
            narrowSearchExpanded = false
    }
    readonly property bool searchInputFocused: placeSearchInput.activeFocus
    readonly property bool searchOpen: searchInputFocused || searchPopupOpen || narrowSearchExpanded

    readonly property int maxPinDecodePx: Math.ceil(62 * Math.max(1.0, Screen.devicePixelRatio || 1.0))
    readonly property int maxDrawerDecodeW: Math.ceil(280 * Math.max(1.0, Screen.devicePixelRatio || 1.0))
    readonly property int maxDrawerDecodeH: Math.ceil(260 * Math.max(1.0, Screen.devicePixelRatio || 1.0))

    function focusSearch() {
        if (root.compactSearch)
            root.narrowSearchExpanded = true
        placeSearchInput.forceActiveFocus(Qt.ShortcutFocusReason)
        placeSearchInput.selectAll()
    }

    function dismissSearch() {
        root.searchPopupOpen = false
        root.narrowSearchExpanded = false
        placeSearchInput.focus = false
        root.forceActiveFocus()
    }

    readonly property string tileStyle: root.lightTheme ? "light" : "dark"
    readonly property color oceanColor: root.lightTheme ? "#CBDCED" : "#101B29"
    readonly property color hudBg: root.lightTheme ? "#EBFFFFFF" : "#E6161C24"
    readonly property color drawerBg: root.lightTheme ? "#F7FFFFFF" : "#F5161C24"
    readonly property color hudBorder: root.lightTheme ? "#260F172A" : "#29FFFFFF"
    readonly property color landHaloColor: root.lightTheme ? "#C2F2F0EB" : "#C41B222A"
    readonly property color oceanHaloColor: root.lightTheme ? "#B8C8DBEC" : "#BA0D1622"

    // Request tiles matched to the display's physical DPR, snapped to clean buckets
    // (384 at 1x, 512 up to 2x, 768 above 2x) so tiles stay crisp without inflating GPU RAM.
    readonly property int tileRequestPx: {
        const dpr = Math.max(1.0, Screen.devicePixelRatio || 1.0)
        if (dpr <= 1.25) return 384
        if (dpr <= 2.25) return 512
        return 768
    }

    function formatClusterCount(n) {
        if (n >= 1000000)
            return (n / 1000000).toFixed(1) + "M"
        if (n >= 1000)
            return (n / 1000).toFixed(1) + "k"
        return String(n)
    }

    function placeKindLabel(kind) {
        const _l = root.languageKey
        if (kind === "country") return qsTr("Country")
        if (kind === "state" || kind === "region") return qsTr("Region")
        return qsTr("City")
    }

    function runPlaceSearch(text) {
        root.pickedPlace = null
        if (!root.controller || !text || text.trim().length < 2) {
            root.searchResults = []
            root.searchPopupOpen = false
            return
        }
        const hits = root.controller.searchPlaces(text)
        root.searchResults = hits
        root.searchIndex = 0
        searchResultsWheel.stop()
        searchResultsFlick.contentY = 0
        root.searchPopupOpen = true // also to say that there are none
    }

    onSearchIndexChanged: {
        if (!searchResultsFlick || !root.searchPopupOpen)
            return
        searchResultsWheel.stop()
        const rowStride = 32
        const top = searchIndex * rowStride
        const bottom = top + 30
        if (top < searchResultsFlick.contentY)
            searchResultsFlick.contentY = Math.max(0, top)
        else if (bottom > searchResultsFlick.contentY + searchResultsFlick.height)
            searchResultsFlick.contentY = Math.min(Math.max(0, searchResultsFlick.contentHeight - searchResultsFlick.height),
                                                   bottom - searchResultsFlick.height)
    }

    // Lists the results again once it is known where each one is. The highlight stays on its
    // place; if that was a repeated town, now gone, it goes to the one of that name next to it.
    Connections {
        target: root.controller
        function onPlaceDetailsReady() {
            if (!root.searchPopupOpen)
                return
            const chosen = root.searchResults[root.searchIndex]
            const hits = root.controller.searchPlaces(placeSearchInput.text)
            const away = hit => chosen && hit.kind === chosen.kind && hit.name === chosen.name
                ? Math.abs(hit.lat - chosen.lat) + Math.abs(hit.lon - chosen.lon) : Infinity
            root.searchResults = hits
            root.searchIndex = hits.reduce((best, hit, i) => away(hit) < away(hits[best]) ? i : best, 0)
        }
    }

    function jumpToSearchResult(item) {
        if (!root.controller || !item)
            return
        root.searchPopupOpen = false
        root.narrowSearchExpanded = false
        placeSearchInput.text = item.name
        placeSearchInput.focus = false
        if (root.backendRef)
            root.backendRef.recordNavigation()
        root.controller.jumpToPlace(item.lat, item.lon, item.zoom)
        root.pickedPlace = item
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // Top toolbar matching Grid view header height (48px at baseline, scales with surfaceScale)
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: Math.round(48 + (root.surfaceScale - 1.0) * 16)
            color: root.backgroundColor
            z: 60

            RowLayout {
                id: toolbarRow
                anchors.fill: parent
                anchors.leftMargin: 16 + root.headerInset
                anchors.rightMargin: 16
                spacing: 10

                // The way back to the photo (or grid) the user came from; Alt+← does the same.
                Button {
                    id: mapBackChip
                    objectName: "mapBackChip"
                    readonly property string thumbUrl: root.backendRef && root.backendRef.backTarget.thumbUrl
                                                       ? String(root.backendRef.backTarget.thumbUrl) : ""
                    visible: Boolean(root.backendRef && root.backendRef.backOffered)
                    Layout.maximumWidth: 260
                    implicitHeight: 32
                    leftPadding: thumbUrl !== "" ? 4 : 10
                    rightPadding: 12
                    topPadding: 0
                    bottomPadding: 0
                    focusPolicy: Qt.NoFocus
                    text: root.backText
                    Accessible.name: text
                    onClicked: root.backendRef.goBack()
                    background: Rectangle {
                        radius: Math.min(16, root.cornerRadius * 2)
                        color: mapBackChip.down ? root.selectionColor : root.hudBg
                        border.color: mapBackChip.hovered ? root.accentColor : root.hudBorder
                        border.width: 1
                    }
                    contentItem: RowLayout {
                        spacing: 8
                        Image {
                            objectName: "mapBackChipThumb"
                            visible: mapBackChip.thumbUrl !== ""
                            source: mapBackChip.thumbUrl
                            Layout.preferredWidth: 24
                            Layout.preferredHeight: 24
                            sourceSize.width: 48
                            sourceSize.height: 48
                            fillMode: Image.PreserveAspectCrop
                            asynchronous: true
                        }
                        Label {
                            // ← in left-to-right languages, → in right-to-left ones.
                            text: Application.layoutDirection === Qt.RightToLeft ? "→" : "←"
                            color: root.foregroundColor
                            font.pixelSize: 14
                        }
                        Label {
                            textFormat: Text.PlainText
                            text: mapBackChip.text
                            color: root.foregroundColor
                            font.pixelSize: 13
                            elide: Text.ElideRight
                            Layout.fillWidth: true
                        }
                    }
                }

                Label {
                    objectName: "mapHeading"
                    visible: !(root.compactSearch && root.narrowSearchExpanded)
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
                    visible: root.width >= 680
                    text: {
                        const _l = root.languageKey
                        return qsTr("%Ln photos with a location", "", root.controller ? root.controller.totalGeoCount : 0)
                    }
                    font.pixelSize: 13
                    color: root.mutedColor
                }

                // Clickable pill to browse all photos currently visible in the map viewport
                Button {
                    id: visiblePhotosBtn
                    objectName: "mapVisiblePhotosButton"
                    visible: root.controller && root.controller.visiblePhotoCount > 0
                             && !(root.compactSearch && root.narrowSearchExpanded)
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
                        radius: Math.min(14, root.cornerRadius)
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

                T.Button {
                    id: mapSearchToggleButton
                    objectName: "mapSearchToggleButton"
                    visible: root.compactSearch && !root.narrowSearchExpanded
                    onVisibleChanged: if (!visible && activeFocus) root.forceActiveFocus()
                    implicitWidth: 30
                    implicitHeight: 30
                    padding: 0
                    hoverEnabled: true
                    focusPolicy: Qt.TabFocus
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Search places…")
                    ToolTip.visible: hovered
                    ToolTip.delay: 400
                    ToolTip.text: Accessible.name + " (/)"
                    Keys.onReturnPressed: event => { if (!event.isAutoRepeat) clicked() }
                    Keys.onEnterPressed: event => { if (!event.isAutoRepeat) clicked() }
                    onClicked: root.focusSearch()
                    background: Rectangle {
                        radius: Math.min(8, root.cornerRadius)
                        color: mapSearchToggleButton.down ? root.selectionColor
                                                          : (mapSearchToggleButton.hovered ? root.surfaceColor : "transparent")
                        border.color: mapSearchToggleButton.activeFocus ? root.accentColor : root.hudBorder
                        border.width: 1
                    }
                    contentItem: Item {
                        Rectangle {
                            width: 11; height: 11; radius: 5.5
                            x: 8; y: 8
                            color: "transparent"
                            border.width: 1.5
                            border.color: root.foregroundColor
                        }
                        Rectangle {
                            width: 6; height: 1.5; radius: 0.75
                            x: 16; y: 18
                            rotation: 45
                            color: root.foregroundColor
                        }
                    }
                }

                // Offline place search (backed by bundled Natural Earth + GeoNames labels)
                Item {
                    id: searchContainer
                    Layout.fillWidth: root.compactSearch && root.narrowSearchExpanded
                    Layout.minimumWidth: root.compactSearch ? 120 : 140
                    Layout.preferredWidth: root.compactSearch ? 220 : Math.min(360, Math.max(140, root.width * 0.24))
                    Layout.preferredHeight: 30
                    visible: !root.compactSearch || root.narrowSearchExpanded
                    onVisibleChanged: if (!visible && placeSearchInput.activeFocus) root.forceActiveFocus()

                    Rectangle {
                        id: searchBox
                        objectName: "mapSearchBox"
                        anchors.fill: parent
                        radius: Math.min(8, root.cornerRadius)
                        color: root.lightTheme ? "#FFFFFF" : root.surfaceColor
                        border.color: placeSearchInput.activeFocus ? root.accentColor : root.hudBorder
                        border.width: 1

                        // Widens the field's click target; the field itself is the control.
                        MouseArea {
                            anchors.fill: parent
                            cursorShape: Qt.IBeamCursor
                            onClicked: placeSearchInput.forceActiveFocus()
                            Accessible.ignored: true
                        }

                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: 9
                            anchors.rightMargin: 6
                            spacing: 4

                            T.TextField {
                                id: placeSearchInput
                                objectName: "mapSearchInput"
                                Layout.fillWidth: true
                                Layout.fillHeight: true
                                padding: 0
                                leftPadding: 0
                                rightPadding: 0
                                topPadding: 0
                                bottomPadding: 0
                                clip: true
                                selectByMouse: true
                                horizontalAlignment: TextInput.AlignLeft
                                verticalAlignment: TextInput.AlignVCenter
                                font.pixelSize: 12
                                color: root.foregroundColor
                                selectionColor: root.accentColor
                                selectedTextColor: root.accentForegroundColor
                                placeholderTextColor: root.mutedColor
                                placeholderText: {
                                    const _l = root.languageKey
                                    return qsTr("Search places…")
                                }
                                Accessible.role: Accessible.EditableText
                                Accessible.name: placeholderText
                                background: Item {}

                                Text {
                                    objectName: "mapSearchPlaceholder"
                                    anchors.fill: parent
                                    verticalAlignment: Text.AlignVCenter
                                    horizontalAlignment: Text.AlignLeft
                                    text: placeSearchInput.placeholderText
                                    font: placeSearchInput.font
                                    color: placeSearchInput.placeholderTextColor
                                    elide: Text.ElideRight
                                    visible: !placeSearchInput.length && !placeSearchInput.preeditText
                                }

                                onActiveFocusChanged: {
                                    if (activeFocus && root.controller)
                                        root.controller.preparePlaceSearch()
                                }
                                onTextEdited: root.runPlaceSearch(text)
                                onAccepted: {
                                    if (root.searchResults.length > 0)
                                        root.jumpToSearchResult(root.searchResults[root.searchIndex])
                                }
                                Keys.onUpPressed: root.searchIndex = Math.max(0, root.searchIndex - 1)
                                Keys.onDownPressed: root.searchIndex = Math.max(0, Math.min(root.searchResults.length - 1, root.searchIndex + 1))
                                Keys.onEscapePressed: root.dismissSearch()
                            }

                            T.Button {
                                objectName: "mapSearchClearButton"
                                visible: placeSearchInput.text.length > 0
                                Layout.preferredWidth: 18
                                Layout.preferredHeight: 18
                                Layout.alignment: Qt.AlignVCenter
                                padding: 0
                                focusPolicy: Qt.NoFocus
                                text: "×"
                                Accessible.role: Accessible.Button
                                Accessible.name: qsTr("Close")
                                onClicked: {
                                    placeSearchInput.text = ""
                                    root.pickedPlace = null
                                    root.searchResults = []
                                    root.searchPopupOpen = false
                                }
                                background: Item {}
                                contentItem: Label {
                                    text: "×"
                                    font.pixelSize: 13
                                    color: root.mutedColor
                                    horizontalAlignment: Text.AlignHCenter
                                    verticalAlignment: Text.AlignVCenter
                                }
                            }
                        }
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

        // Full-bleed Map viewport with overlay photo tray (never shrinks mapViewport -> zero jump!)
        Item {
            id: mapStage
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true

            // Interactive map surface
            Item {
                id: mapViewport
                objectName: "mapViewport"
                anchors.fill: parent
                clip: true
                Accessible.role: Accessible.Graphic
                Accessible.name: {
                    const _l = root.languageKey
                    return qsTr("Places")
                }

                function syncMetrics() {
                    if (root.controller && width > 0 && height > 0)
                        root.controller.setDisplayMetrics(width, height, Math.max(1.0, Screen.devicePixelRatio || 1.0))
                }

                onWidthChanged: syncMetrics()
                onHeightChanged: syncMetrics()
                Component.onCompleted: syncMetrics()

                // Ocean backdrop matching bathymetry palette seamlessly
                Rectangle {
                    anchors.fill: parent
                    color: root.oceanColor
                }

                // Keep outgoing tile delegates underneath until visible replacements are ready.
                Item {
                    id: tileLayer
                    objectName: "mapTileLayer"
                    anchors.fill: parent
                    visible: root.controller !== null

                    function retireReadyFallback() {
                        let targetZoom = -1
                        for (let i = 0; i < tileRepeater.count; ++i) {
                            const tile = tileRepeater.itemAt(i) as MapTileImage
                            if (!tile)
                                return
                            if (tile.tileRetained)
                                continue
                            targetZoom = tile.tileZ
                            if (tile.x < width && tile.x + tile.width > 0
                                    && tile.y < height && tile.y + tile.height > 0
                                    && tile.status !== Image.Ready)
                                return
                        }
                        if (targetZoom >= 0 && root.controller)
                            root.controller.finishTileTransition(targetZoom)
                    }

                    Repeater {
                        id: tileRepeater
                        model: root.controller ? root.controller.tileModel : null
                        onCountChanged: Qt.callLater(tileLayer.retireReadyFallback)
                        delegate: MapTileImage {}
                    }

                    component MapTileImage: Image {
                        required property int tileZ
                        required property int tileX
                        required property int tileY
                        required property double screenX
                        required property double screenY
                        required property double tileSize
                        required property string tileKey
                        required property bool tileRetained
                        objectName: "mapTile_" + tileKey
                        z: tileRetained ? 0 : 1
                        readonly property int pxX: Math.round(screenX)
                        readonly property int pxY: Math.round(screenY)
                        x: pxX
                        y: pxY
                        // The neighbour's edge is a separately computed double: rounding both to nearest left a
                        // 1 px seam on half pixels (#298). Round up, so tiles overlap by at most a pixel instead.
                        width: Math.max(1, Math.ceil(screenX + tileSize) - pxX)
                        height: Math.max(1, Math.ceil(screenY + tileSize) - pxY)
                        asynchronous: true
                        cache: false
                        retainWhileLoading: true
                        smooth: true
                        fillMode: Image.Stretch
                        sourceSize: Qt.size(root.tileRequestPx, root.tileRequestPx)
                        source: "image://maptile/" + root.tileStyle + "/"
                                + tileZ + "/" + tileX + "/" + tileY
                        onStatusChanged: Qt.callLater(tileLayer.retireReadyFallback)
                        Component.onCompleted: Qt.callLater(tileLayer.retireReadyFallback)
                    }
                }

                // Native screen-DPI cartographic labels overlay (countries, states, cities, oceans, landforms)
                Item {
                    id: labelLayer
                    objectName: "mapLabelLayer"
                    anchors.fill: parent
                    visible: root.controller !== null
                    z: 8

                    Repeater {
                        model: root.controller ? root.controller.labelModel : null
                        delegate: Item {
                            id: lblRoot
                            required property int labelKind
                            required property int labelSize
                            required property double screenX
                            required property double screenY
                            required property string labelText

                            readonly property bool isCountry: labelKind === 0
                            readonly property bool isState: labelKind === 1
                            readonly property bool isCity: labelKind === 2
                            readonly property bool isMarine: labelKind === 3
                            readonly property bool isLandform: labelKind === 4

                            x: Math.round(screenX)
                            y: Math.round(screenY)
                            width: 0
                            height: 0
                            // The picked place's name is on its marker.
                            visible: !(root.pickedPlace && labelText.toUpperCase() === root.pickedPlace.name.toUpperCase()
                                       && Math.abs(x - pickedPlaceMarker.x) < 2 && Math.abs(y - pickedPlaceMarker.y) < 2)
                            z: isCity ? 4 : (isCountry ? 3 : (isState ? 2 : 1))

                            // Crisp city dot anchored right on coordinates
                            Rectangle {
                                visible: lblRoot.isCity
                                readonly property real dotSize: lblRoot.labelSize === 0 ? 5.5 : (lblRoot.labelSize === 1 ? 4.5 : 3.5)
                                width: dotSize
                                height: dotSize
                                radius: dotSize * 0.5
                                x: -width * 0.5
                                y: -height * 0.5
                                color: root.lightTheme ? "#3C4A58" : "#B5C8DB"
                                border.color: root.lightTheme ? "#F2F0EB" : "#232A32"
                                border.width: 1
                            }

                            Text {
                                text: lblRoot.labelText
                                // Hinted glyphs: the default distance-field text looks soft at label sizes.
                                renderType: Text.NativeRendering
                                horizontalAlignment: Text.AlignHCenter
                                x: Math.round(-implicitWidth * 0.5)
                                y: lblRoot.isCity
                                   ? Math.round(-implicitHeight - (lblRoot.labelSize === 0 ? 5 : 4))
                                   : Math.round(-implicitHeight * 0.5)
                                style: Text.Outline
                                styleColor: lblRoot.isMarine ? root.oceanHaloColor : root.landHaloColor
                                font.italic: lblRoot.isMarine || lblRoot.isLandform
                                font.weight: {
                                    if (lblRoot.isCountry) return Font.Medium
                                    if (lblRoot.isCity && lblRoot.labelSize === 0) return Font.DemiBold
                                    if (lblRoot.isState || lblRoot.isMarine || lblRoot.isLandform) return Font.Medium
                                    return Font.Normal
                                }
                                font.pixelSize: {
                                    if (lblRoot.isCountry) return lblRoot.labelSize === 0 ? 11 : (lblRoot.labelSize === 1 ? 10 : 9)
                                    if (lblRoot.isMarine) return lblRoot.labelSize === 0 ? 12 : 10
                                    if (lblRoot.isLandform) return lblRoot.labelSize === 0 ? 11 : 10
                                    if (lblRoot.isState) return 9
                                    return lblRoot.labelSize === 0 ? 12 : 11
                                }
                                font.letterSpacing: {
                                    if (lblRoot.isMarine) return lblRoot.labelSize === 0 ? 1.8 : 1.0
                                    if (lblRoot.isCountry) return 0.6
                                    if (lblRoot.isLandform) return 0.9
                                    if (lblRoot.isState) return 0.7
                                    return 0.0
                                }
                                color: {
                                    if (lblRoot.isMarine) return root.lightTheme ? "#9E486C90" : "#96769CC0"
                                    if (lblRoot.isLandform) return root.lightTheme ? "#946C767E" : "#8C8A98A6"
                                    if (lblRoot.isCountry) return root.lightTheme ? "#4B5968" : "#A5B8CC"
                                    if (lblRoot.isState) return root.lightTheme ? "#6E7D8C" : "#798DA2"
                                    if (lblRoot.labelSize === 0) return root.lightTheme ? "#1E2833" : "#DCE6F0"
                                    return root.lightTheme ? "#465361" : "#A5B7C9"
                                }
                            }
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
                    z: 10

                    property real lastX: 0
                    property real lastY: 0

                    onPressed: function(mouse) {
                        root.searchPopupOpen = false
                        root.narrowSearchExpanded = false
                        placeSearchInput.focus = false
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
                    // Zoom applied by the latest touchpad scroll gesture, so a pinch can undo it.
                    property real scrollZoom: 0
                    property real scrollAnchorX: 0
                    property real scrollAnchorY: 0
                    property double scrollLastMs: 0
                    property double testClockMs: -1 // as in WheelScroller.qml
                    function inputTime() {
                        return testClockMs >= 0 ? testClockMs : Date.now()
                    }

                    onWheel: function(wheel) {
                        if (!root.controller)
                            return
                        if (wheel.phase !== Qt.NoScrollPhase) {
                            const now = mapPanArea.inputTime()
                            if (now - scrollLastMs > 150)
                                scrollZoom = 0
                            scrollLastMs = now
                        }
                        const delta = wheel.angleDelta.y !== 0
                            ? (wheel.angleDelta.y / 120.0) * 0.3
                            : (wheel.pixelDelta.y / 120.0) * 0.5
                        if (Math.abs(delta) > 0.001) {
                            const before = root.controller.zoom
                            root.controller.zoomAt(delta, wheel.x, wheel.y)
                            if (wheel.phase !== Qt.NoScrollPhase) {
                                scrollZoom += root.controller.zoom - before
                                scrollAnchorX = wheel.x
                                scrollAnchorY = wheel.y
                            }
                            wheel.accepted = true
                        }
                    }

                    // Touchpad pinch (a native zoom gesture on Wayland) zooms around the fingers.
                    FingerPinchHandler {
                        property real lastScale: 1
                        onActiveChanged: {
                            lastScale = 1
                            // libinput often reads the first ~100 ms of a pinch as a two-finger
                            // scroll, which zooms the map (often the wrong way) just before the
                            // pinch starts. Take that zoom back.
                            if (active && root.controller && mapPanArea.inputTime() - mapPanArea.scrollLastMs < 100
                                    && mapPanArea.scrollZoom !== 0) {
                                root.controller.zoomAt(-mapPanArea.scrollZoom,
                                                       mapPanArea.scrollAnchorX, mapPanArea.scrollAnchorY)
                            }
                            mapPanArea.scrollZoom = 0
                        }
                        onFingerScaleChanged: {
                            if (!active || !root.controller || fingerScale <= 0)
                                return
                            root.controller.zoomAt(Math.log2(fingerScale / lastScale),
                                                   centroid.position.x, centroid.position.y)
                            lastScale = fingerScale
                        }
                    }
                }

                // Clustered Photo Pins layer (per-pin thumbnail retry -> zero flicker!)
                Item {
                    id: pinsLayer
                    objectName: "mapPinsLayer"
                    anchors.fill: parent
                    z: 15

                    Repeater {
                        id: pinsRepeater
                        objectName: "mapPinsRepeater"
                        model: root.controller ? root.controller.pinModel : null

                        delegate: Item {
                            id: pinRoot
                            required property int index
                            required property string pinKey
                            required property int clusterIndex
                            required property real screenX
                            required property real screenY
                            required property int pinCount
                            required property string coverThumbUrl
                            required property string coverFilename
                            required property double focusX
                            required property double focusY
                            required property bool isVideo
                            required property bool selected
                            objectName: "mapPin_" + index

                            readonly property bool isCluster: pinCount > 1
                            readonly property bool isSelected: selected
                            readonly property bool isHovered: pinMouse.containsMouse
                            readonly property int framePx: isCluster
                                ? Math.round(52 + (root.surfaceScale - 1.0) * 28)
                                : Math.round(44 + (root.surfaceScale - 1.0) * 22)
                            property int thumbRetryRev: 0

                            width: framePx + 8
                            height: framePx + 14
                            x: Math.round(screenX - width * 0.5)
                            y: Math.round(screenY - height)
                            z: isHovered ? 20 : (isSelected ? 15 : (isCluster ? 5 : 2))
                            scale: isHovered ? 1.08 : 1.0
                            transformOrigin: Item.Bottom

                            Accessible.role: Accessible.Button
                            Accessible.name: {
                                const _l = root.languageKey
                                if (pinRoot.isCluster)
                                    return qsTr("%Ln photos at this location", "", pinRoot.pinCount)
                                return pinRoot.coverFilename || qsTr("Photo on map")
                            }

                            Behavior on scale {
                                NumberAnimation { duration: 110; easing.type: Easing.OutCubic }
                            }

                            Connections {
                                target: root.backendRef
                                enabled: pinRoot.visible && pinThumbImg.status !== Image.Ready
                                function onAssetThumbReady(key) {
                                    if (key === pinRoot.pinKey && pinThumbImg.status !== Image.Ready)
                                        pinRoot.thumbRetryRev += 1
                                }
                            }

                            // Soft drop shadow
                            Rectangle {
                                x: 4
                                y: 8
                                width: pinRoot.framePx
                                height: pinRoot.framePx
                                radius: Math.min(10, root.cornerRadius)
                                color: "#4D000000"
                            }

                            // Subtle stacked card behind multi-photo clusters
                            Rectangle {
                                visible: pinRoot.isCluster
                                x: 6
                                y: 1
                                width: pinRoot.framePx - 2
                                height: pinRoot.framePx - 2
                                radius: Math.min(10, root.cornerRadius)
                                color: root.surfaceColor
                                border.color: "#B3FFFFFF"
                                border.width: 1.5
                                rotation: 5
                                opacity: 0.92
                            }

                            // Pointer triangle anchored at bottom center
                            Rectangle {
                                anchors.horizontalCenter: parent.horizontalCenter
                                y: pinRoot.framePx + 1
                                width: 10
                                height: 10
                                rotation: 45
                                color: pinRoot.isSelected ? root.accentColor : "#FFFFFF"
                                border.color: "#44000000"
                                border.width: 1
                            }

                            // Main photo thumbnail frame
                            Rectangle {
                                id: pinFrame
                                x: 4
                                y: 4
                                width: pinRoot.framePx
                                height: pinRoot.framePx
                                radius: Math.min(10, root.cornerRadius)
                                color: root.surfaceColor
                                border.color: pinRoot.isSelected ? root.accentColor : "#FFFFFF"
                                border.width: pinRoot.isSelected ? 3 : 2.5

                                Rectangle {
                                    anchors.fill: parent
                                    anchors.margins: 2.5
                                    radius: Math.max(2, pinFrame.radius - 2)
                                    clip: true
                                    color: root.selectionColor

                                    CoverImage {
                                        id: pinThumbImg
                                        objectName: "mapPinPicture"
                                        anchors.fill: parent
                                        asynchronous: true
                                        cache: false
                                        retainWhileLoading: true
                                        clip: false // the frame clips
                                        focusX: pinRoot.focusX
                                        focusY: pinRoot.focusY
                                        source: pinRoot.coverThumbUrl
                                                ? (pinRoot.coverThumbUrl + (pinRoot.thumbRetryRev > 0 ? "&v=" + pinRoot.thumbRetryRev : ""))
                                                : ""
                                        sourceSize: Qt.size(root.maxPinDecodePx, root.maxPinDecodePx)
                                    }

                                    // Small video indicator
                                    Rectangle {
                                        visible: pinRoot.isVideo
                                        anchors.bottom: parent.bottom
                                        anchors.left: parent.left
                                        anchors.margins: 3
                                        width: 16
                                        height: 16
                                        radius: 8
                                        color: root.badgeFill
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

                            // High-contrast dark pill count badge (accent when selected)
                            Rectangle {
                                visible: pinRoot.isCluster
                                anchors.top: parent.top
                                anchors.right: parent.right
                                height: 20
                                width: Math.max(22, countBadgeLabel.implicitWidth + 10)
                                radius: 10
                                color: pinRoot.isSelected ? root.accentColor : "#EB0F141C"
                                border.color: "#F2FFFFFF"
                                border.width: 1.5

                                Label {
                                    id: countBadgeLabel
                                    anchors.centerIn: parent
                                    text: root.formatClusterCount(pinRoot.pinCount)
                                    font.pixelSize: 10
                                    font.bold: true
                                    color: pinRoot.isSelected ? root.accentForegroundColor : "#FFFFFF"
                                }
                            }

                            MouseArea {
                                id: pinMouse
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    if (root.controller)
                                        root.controller.activateCluster(pinRoot.clusterIndex)
                                }
                            }
                        }
                    }
                }

                // The picked place: a dot on a town and its name below it, as photo pins stand above theirs. A country
                // or state is no spot on the map, so it has only its name.
                Item {
                    id: pickedPlaceMarker
                    objectName: "mapPickedPlace"
                    readonly property bool isTown: root.pickedPlace !== null && root.pickedPlace.kind === "city"
                    readonly property point place: {
                        if (!root.controller || !root.pickedPlace)
                            return Qt.point(0, 0)
                        // What toViewport() goes by.
                        const _v = [root.controller.centerLat, root.controller.centerLon, root.controller.zoom,
                                    root.controller.viewportWidth, root.controller.viewportHeight]
                        return root.controller.toViewport(root.pickedPlace.lat, root.pickedPlace.lon)
                    }
                    visible: root.pickedPlace !== null
                    x: Math.round(place.x)
                    y: Math.round(place.y)
                    z: 16
                    Accessible.role: Accessible.StaticText
                    Accessible.name: pickedPlaceName.text

                    Rectangle {
                        objectName: "mapPickedPlaceDot"
                        visible: pickedPlaceMarker.isTown
                        width: 12
                        height: 12
                        radius: 6
                        x: -6
                        y: -6
                        color: root.accentColor
                        border.color: root.lightTheme ? "#FFFFFF" : "#0F141C"
                        border.width: 2
                    }

                    Rectangle {
                        width: pickedPlaceName.width + 16
                        height: pickedPlaceName.implicitHeight + 6
                        x: Math.round(-width * 0.5)
                        y: pickedPlaceMarker.isTown ? 10 : Math.round(-height * 0.5)
                        radius: Math.min(height * 0.5, root.cornerRadius)
                        color: root.hudBg
                        border.color: root.hudBorder
                        border.width: 1

                        Text {
                            id: pickedPlaceName
                            objectName: "mapPickedPlaceName"
                            textFormat: Text.PlainText
                            text: root.pickedPlace ? root.pickedPlace.name : ""
                            width: Math.min(implicitWidth, 240)
                            elide: Text.ElideRight
                            x: 8
                            y: 3
                            font.pixelSize: Math.round(12 * root.surfaceScale)
                            font.weight: Font.DemiBold
                            color: root.foregroundColor
                        }
                    }
                }

                // Floating Zoom + Fit controls (bottom-right; shifts cleanly above overlay drawer).
                // Icons are drawn from rectangles, not glyphs: font glyphs for + − ◎ differ in
                // weight and sit off their visual centre, so the column looked misaligned.
                Rectangle {
                    id: zoomControls
                    objectName: "mapZoomControls"
                    readonly property int buttonSize: Math.round(17 + (root.surfaceScale - 1.0) * 6) * 2
                    readonly property real innerRadius: Math.max(0, radius - 1)
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    anchors.rightMargin: 16
                    anchors.bottomMargin: clusterDrawer.visible ? (clusterDrawer.height + 26) : 16
                    z: 30
                    width: buttonSize + 2
                    height: zoomColumn.implicitHeight + 2
                    radius: Math.min(10, root.cornerRadius)
                    color: root.hudBg
                    border.color: root.hudBorder
                    border.width: 1

                    component MapHudButton: AbstractButton {
                        id: hudButton
                        // 0 = top, 1 = middle, 2 = bottom: only the outer corners are rounded.
                        property int slot: 1
                        Layout.preferredWidth: zoomControls.buttonSize
                        Layout.preferredHeight: zoomControls.buttonSize
                        focusPolicy: Qt.NoFocus
                        hoverEnabled: true
                        Accessible.role: Accessible.Button
                        Accessible.name: text
                        background: Rectangle {
                            topLeftRadius: hudButton.slot === 0 ? zoomControls.innerRadius : 0
                            topRightRadius: topLeftRadius
                            bottomLeftRadius: hudButton.slot === 2 ? zoomControls.innerRadius : 0
                            bottomRightRadius: bottomLeftRadius
                            color: hudButton.down ? root.selectionColor
                                                  : (hudButton.hovered ? root.surfaceColor : "transparent")
                        }
                    }

                    component HudSeparator: Rectangle {
                        Layout.preferredWidth: zoomControls.buttonSize
                        Layout.preferredHeight: 1
                        color: root.hudBorder
                    }

                    ColumnLayout {
                        id: zoomColumn
                        anchors.centerIn: parent
                        spacing: 0

                        MapHudButton {
                            id: zoomInBtn
                            objectName: "mapZoomInButton"
                            slot: 0
                            text: qsTr("Zoom in")
                            onClicked: {
                                if (root.controller)
                                    root.controller.zoomIn()
                            }
                            contentItem: Item {
                                Rectangle {
                                    anchors.centerIn: parent
                                    width: 12; height: 2; radius: 1
                                    color: root.foregroundColor
                                }
                                Rectangle {
                                    anchors.centerIn: parent
                                    width: 2; height: 12; radius: 1
                                    color: root.foregroundColor
                                }
                            }
                        }

                        HudSeparator {}

                        MapHudButton {
                            id: zoomOutBtn
                            objectName: "mapZoomOutButton"
                            text: qsTr("Zoom out")
                            onClicked: {
                                if (root.controller)
                                    root.controller.zoomOut()
                            }
                            contentItem: Item {
                                Rectangle {
                                    anchors.centerIn: parent
                                    width: 12; height: 2; radius: 1
                                    color: root.foregroundColor
                                }
                            }
                        }

                        HudSeparator {}

                        MapHudButton {
                            id: zoomFitBtn
                            objectName: "mapZoomFitButton"
                            slot: 2
                            text: qsTr("Fit all photos")
                            onClicked: {
                                if (root.controller)
                                    root.controller.fitAllPhotos()
                            }
                            // Four corner brackets: "fit to frame".
                            contentItem: Item {
                                Repeater {
                                    model: 4
                                    delegate: Item {
                                        id: bracket
                                        required property int index
                                        readonly property bool isRight: index % 2 === 1
                                        readonly property bool isBottom: index >= 2
                                        width: 5; height: 5
                                        x: parent.width / 2 + (isRight ? 2 : -7)
                                        y: parent.height / 2 + (isBottom ? 2 : -7)
                                        Rectangle {
                                            x: 0; y: bracket.isBottom ? 3 : 0
                                            width: 5; height: 2; radius: 1
                                            color: root.foregroundColor
                                        }
                                        Rectangle {
                                            x: bracket.isRight ? 3 : 0; y: 0
                                            width: 2; height: 5; radius: 1
                                            color: root.foregroundColor
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                // Bottom-left scale bar + attribution (shifts cleanly above overlay drawer)
                Row {
                    anchors.left: parent.left
                    anchors.bottom: parent.bottom
                    anchors.leftMargin: 12
                    anchors.bottomMargin: clusterDrawer.visible ? (clusterDrawer.height + 24) : 12
                    spacing: 8
                    z: 25
                    visible: root.controller !== null

                    // Metric scale bar
                    Rectangle {
                        objectName: "mapScaleBar"
                        radius: Math.min(5, root.cornerRadius)
                        color: root.hudBg
                        border.color: root.hudBorder
                        border.width: 1
                        width: Math.max(scaleText.implicitWidth, root.controller ? root.controller.scaleBarPixels : 72) + 14
                        height: 24

                        Column {
                            anchors.centerIn: parent
                            spacing: 2

                            Label {
                                id: scaleText
                                text: root.controller ? root.controller.scaleBarText : ""
                                font.pixelSize: 10
                                color: root.mutedColor
                                anchors.horizontalCenter: parent.horizontalCenter
                            }

                            Item {
                                width: root.controller ? root.controller.scaleBarPixels : 72
                                height: 4
                                anchors.horizontalCenter: parent.horizontalCenter
                                Rectangle {
                                    anchors.left: parent.left
                                    anchors.right: parent.right
                                    anchors.bottom: parent.bottom
                                    height: 1.5
                                    color: root.mutedColor
                                }
                                Rectangle {
                                    anchors.left: parent.left
                                    anchors.top: parent.top
                                    anchors.bottom: parent.bottom
                                    width: 1.5
                                    color: root.mutedColor
                                }
                                Rectangle {
                                    anchors.right: parent.right
                                    anchors.top: parent.top
                                    anchors.bottom: parent.bottom
                                    width: 1.5
                                    color: root.mutedColor
                                }
                            }
                        }
                    }

                    // Attribution pill
                    Rectangle {
                        radius: Math.min(5, root.cornerRadius)
                        color: root.hudBg
                        border.color: root.hudBorder
                        border.width: 1
                        width: attrLabel.implicitWidth + 14
                        height: 24

                        Label {
                            id: attrLabel
                            objectName: "mapAttributionLabel"
                            anchors.centerIn: parent
                            text: "Natural Earth · GeoNames"
                            font.pixelSize: 10
                            color: root.mutedColor
                        }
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
                    color: root.hudBg
                    border.color: root.hudBorder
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
                    radius: Math.min(12, root.cornerRadius)
                    color: root.hudBg
                    border.color: root.hudBorder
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
                                return qsTr("No photos with a location yet")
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
                                return qsTr("Photos with a location appear here as your library syncs.")
                            }
                        }
                    }
                }
            }

            // Floating overlay Cluster Photo Tray (overlays mapViewport -> zero map jump/flicker!)
            Rectangle {
                id: clusterDrawer
                objectName: "mapClusterDrawer"
                visible: root.controller && root.controller.drawerOpen
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.bottom: parent.bottom
                anchors.bottomMargin: 12
                width: Math.min(parent.width - 24, 1600)
                height: Math.min(Math.round(220 + (root.surfaceScale - 1.0) * 228),
                                 Math.max(132, Math.round(parent.height * 0.30)))
                radius: Math.min(14, root.cornerRadius)
                color: root.drawerBg
                border.color: root.hudBorder
                border.width: 1
                z: 40

                onVisibleChanged: {
                    if (root.controller)
                        root.controller.bottomInset = visible ? (height + 24) : 0
                }
                onHeightChanged: {
                    if (root.controller && visible)
                        root.controller.bottomInset = height + 24
                }

                ColumnLayout {
                    anchors.fill: parent
                    spacing: 0

                    // Tray header bar with reverse-geocoded place title + photo count & date span
                    RowLayout {
                        Layout.fillWidth: true
                        Layout.preferredHeight: 38
                        Layout.leftMargin: 14
                        Layout.rightMargin: 10
                        spacing: 8

                        Label {
                            objectName: "mapDrawerTitle"
                            Layout.fillWidth: true
                            Layout.maximumWidth: implicitWidth + 1
                            Layout.minimumWidth: 60
                            textFormat: Text.PlainText
                            text: root.controller ? root.controller.drawerTitle : ""
                            font.pixelSize: 13
                            font.bold: true
                            color: root.foregroundColor
                            elide: Text.ElideRight
                        }

                        Label {
                            objectName: "mapDrawerSubtitle"
                            visible: text.length > 0
                            textFormat: Text.PlainText
                            text: root.controller ? root.controller.drawerSubtitle : ""
                            font.pixelSize: 12
                            color: root.mutedColor
                            Layout.fillWidth: true
                            Layout.minimumWidth: 40
                            elide: Text.ElideRight
                        }

                        Item {
                            visible: !(root.controller && root.controller.drawerSubtitle.length > 0)
                            Layout.fillWidth: true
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

                    Rectangle {
                        Layout.fillWidth: true
                        Layout.preferredHeight: 1
                        color: root.hudBorder
                    }

                    // Horizontal filmstrip of photos inside the selected cluster (per-tile thumb retry -> zero flicker!)
                    ListView {
                        id: drawerList
                        objectName: "mapDrawerList"
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        Layout.leftMargin: 12
                        Layout.rightMargin: 12
                        Layout.topMargin: 8
                        Layout.bottomMargin: 10
                        orientation: ListView.Horizontal
                        clip: true
                        spacing: 8
                        model: root.controller ? root.controller.drawerPhotos : []

                        WheelScroller {
                            id: drawerWheelScroller
                            objectName: "mapDrawerWheelScroller"
                            flickable: drawerList
                            scrollOrientation: Qt.Horizontal
                        }

                        WheelHandler {
                            orientation: Qt.Horizontal
                            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                            enabled: drawerWheelScroller.enabled
                            onWheel: function(event) { drawerWheelScroller.scroll(event) }
                        }

                        Connections {
                            target: root.controller
                            function onDrawerChanged() { drawerWheelScroller.stop() }
                        }

                        delegate: Rectangle {
                            id: drawerTile
                            required property var modelData
                            required property int index
                            objectName: "mapDrawerTile_" + index

                            property int thumbRetryRev: 0

                            width: Math.max(96, Math.round(ListView.view.height * 1.08))
                            height: Math.max(72, ListView.view.height - 2)
                            radius: Math.min(8, root.cornerRadius)
                            clip: true
                            color: root.surfaceColor
                            border.color: drawerTileMouse.containsMouse ? root.accentColor : root.selectionColor
                            border.width: drawerTileMouse.containsMouse ? 2 : 1

                            Accessible.role: Accessible.Button
                            Accessible.name: modelData.filename || qsTr("Open photo")

                            Connections {
                                target: root.backendRef
                                enabled: drawerTile.visible && drawerImg.status !== Image.Ready
                                function onAssetThumbReady(key) {
                                    if (key === drawerTile.modelData.compositeKey && drawerImg.status !== Image.Ready)
                                        drawerTile.thumbRetryRev += 1
                                }
                            }

                            CoverImage {
                                id: drawerImg
                                objectName: "mapDrawerPicture"
                                anchors.fill: parent
                                asynchronous: true
                                cache: false
                                retainWhileLoading: true
                                clip: false // the tile frame clips
                                focusX: drawerTile.modelData.focusX
                                focusY: drawerTile.modelData.focusY
                                source: drawerTile.modelData.thumbUrl
                                        ? (drawerTile.modelData.thumbUrl + (drawerTile.thumbRetryRev > 0 ? "&v=" + drawerTile.thumbRetryRev : ""))
                                        : ""
                                sourceSize: Qt.size(root.maxDrawerDecodeW, root.maxDrawerDecodeH)
                            }

                            // Subtle bottom caption
                            Rectangle {
                                anchors.left: parent.left
                                anchors.right: parent.right
                                anchors.bottom: parent.bottom
                                height: 22
                                color: "#99000000"

                                Label {
                                    anchors.fill: parent
                                    anchors.leftMargin: 6
                                    anchors.rightMargin: 6
                                    verticalAlignment: Text.AlignVCenter
                                    textFormat: Text.PlainText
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
                                radius: Math.min(height / 2, root.cornerRadius)
                                color: root.badgeFill
                                width: vidLbl.implicitWidth + 8
                                height: 16
                                Label {
                                    id: vidLbl
                                    anchors.centerIn: parent
                                    text: {
                                        const _l = root.languageKey
                                        return qsTr("VIDEO")
                                    }
                                    font.pixelSize: 10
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

    // Search results dropdown. It belongs to the view, not to the toolbar it hangs from: Qt 6.12
    // can skip delivering pointer events to children outside their parent's bounds.
    Rectangle {
        objectName: "mapSearchResults"
        visible: searchContainer.visible && root.searchPopupOpen
        x: {
            const ideal = toolbarRow.x + searchContainer.x + (LayoutMirroring.enabled ? 0 : searchContainer.width - width)
            return Math.max(12, Math.min(root.width - width - 12, ideal))
        }
        y: toolbarRow.y + searchContainer.y + searchContainer.height + 6
        width: Math.min(root.width - 24, Math.max(320, searchContainer.width))
        readonly property real maxResultsHeight: Math.max(68, root.height - y - 12)
        height: Math.min(searchResultsCol.implicitHeight + 8, maxResultsHeight)
        radius: Math.min(10, root.cornerRadius)
        color: Qt.alpha(root.hudBg, 1) // or the map's own names show between these
        border.color: root.hudBorder
        border.width: 1
        z: 80

        Flickable {
            id: searchResultsFlick
            objectName: "mapSearchResultsFlick"
            anchors.fill: parent
            anchors.margins: 4
            clip: true
            contentWidth: width
            contentHeight: searchResultsCol.implicitHeight
            boundsBehavior: Flickable.StopAtBounds

            WheelScroller {
                id: searchResultsWheel
                flickable: searchResultsFlick
            }

            Column {
                id: searchResultsCol
                width: searchResultsFlick.width
                spacing: 2

                Label {
                    objectName: "mapSearchEmpty"
                    visible: root.searchResults.length === 0
                    width: searchResultsCol.width
                    height: 30
                    leftPadding: 10
                    rightPadding: 10
                    text: {
                        const _l = root.languageKey
                        return qsTr("No places found")
                    }
                    horizontalAlignment: Text.AlignLeft
                    verticalAlignment: Text.AlignVCenter
                    font.pixelSize: 12
                    color: root.mutedColor
                    elide: Text.ElideRight
                }
                Repeater {
                    model: root.searchResults
                    delegate: Rectangle {
                        id: srItem
                        required property var modelData
                        required property int index
                        objectName: "mapSearchResult_" + index
                        width: searchResultsCol.width
                        height: 30
                        radius: Math.min(6, root.cornerRadius)
                        Accessible.role: Accessible.ListItem
                        Accessible.name: modelData.name
                        Accessible.description: {
                            const kind = root.placeKindLabel(modelData.kind)
                            if (!modelData.detail) return kind
                            return modelData.kind === "city" ? modelData.detail : modelData.detail + ", " + kind
                        }
                        Accessible.selected: root.searchIndex === index
                        Accessible.onPressAction: root.jumpToSearchResult(modelData)
                        color: root.searchIndex === index ? root.selectionColor : "transparent"

                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: 10
                            anchors.rightMargin: 10
                            spacing: 8

                            Label {
                                objectName: "mapSearchResultName"
                                Layout.fillWidth: true
                                textFormat: Text.PlainText
                                text: srItem.modelData.name
                                horizontalAlignment: Text.AlignLeft // mirrored, whatever script the name is in
                                font.pixelSize: 12
                                color: root.foregroundColor
                                elide: Text.ElideRight
                            }
                            Label {
                                objectName: "mapSearchResultDetail"
                                Layout.maximumWidth: srItem.width * 0.6
                                textFormat: Text.PlainText
                                text: srItem.modelData.detail || root.placeKindLabel(srItem.modelData.kind)
                                font.pixelSize: 10
                                color: root.mutedColor
                                elide: Text.ElideRight
                            }
                        }

                        MouseArea {
                            anchors.fill: parent
                            hoverEnabled: true
                            onPositionChanged: root.searchIndex = srItem.index
                            cursorShape: Qt.PointingHandCursor
                            onClicked: root.jumpToSearchResult(srItem.modelData)
                        }
                    }
                }
            }
        }
    }
}

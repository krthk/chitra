import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

ApplicationWindow {
    id: win
    width: 1120
    height: 740
    minimumWidth: 720
    minimumHeight: 480
    visible: true
    title: "Chitra"
    color: theme.background

    Material.theme: theme.light ? Material.Light : Material.Dark
    Material.accent: theme.accent
    Material.background: theme.background
    Material.foreground: theme.foreground

    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    property bool sidebarOpen: true

    readonly property bool typing: signInDialog.opened || twoFactorDialog.opened || debugDialog.opened

    function authBannerText() {
        if (backend.authState === "needs_login")
            return qsTr("Sign in to iCloud to sync your Apple Photos library.")
        if (backend.authState === "session_expired")
            return qsTr("Your iCloud session expired. Sign in again to resume syncing.")
        if (backend.authState === "needs_2fa")
            return qsTr("Two-factor verification required. Enter the 6-digit code from your Apple device.")
        if (backend.authState === "adp_blocked")
            return backend.authHint !== "" ? backend.authHint : qsTr("Advanced Data Protection is blocking web access.")
        return ""
    }

    function syncLabelText() {
        var _lang = translator.language
        if (backend.authState === "resuming")
            return qsTr("Connecting to iCloud…")
        if (backend.syncPhase === "crawl") {
            if (backend.syncTotal > 0)
                return qsTr("Syncing %1 / %2").arg(backend.syncSynced.toLocaleString(Qt.locale(), 'f', 0))
                                              .arg(backend.syncTotal.toLocaleString(Qt.locale(), 'f', 0))
            return qsTr("Syncing library…")
        }
        if (backend.syncPhase === "changes")
            return qsTr("Checking for new photos…")
        if (backend.syncPhase === "scanning")
            return qsTr("Scanning local folder…")
        if (backend.authState === "authenticated")
            return qsTr("iCloud connected")
        return qsTr("Offline")
    }

    Connections {
        target: backend
        function onScrollToRowRequested(rowIndex) {
            if (rowIndex >= 0 && rowIndex < gridList.count)
                gridList.positionViewAtIndex(rowIndex, ListView.Contain)
        }
        function onAuthChanged() {
            if (backend.authState === "needs_2fa" && !twoFactorDialog.opened) {
                signInDialog.close()
                twoFactorDialog.open()
            } else if (backend.authState === "authenticated") {
                signInDialog.close()
                twoFactorDialog.close()
                viewportPrioTimer.restart()
            }
        }
        function onCatalogUpdated() {
            viewportPrioTimer.restart()
        }
        function onViewChanged() {
            gridList.positionViewAtBeginning()
            viewportPrioTimer.restart()
        }
    }

    // Prioritizes thumbnails for the exact rows currently visible in the user's viewport.
    Timer {
        id: viewportPrioTimer
        interval: 120
        repeat: false
        onTriggered: {
            if (gridList.count <= 0 || backend.viewerOpen)
                return
            let first = gridList.indexAt(16, gridList.contentY + 8)
            if (first < 0)
                first = 0
            let last = gridList.indexAt(16, gridList.contentY + gridList.height - 8)
            if (last < first)
                last = Math.min(gridList.count - 1, first + 12)
            backend.prioritizeViewport(first, last)
        }
    }

    // Keyboard-first shortcuts (all bare keys disabled while typing in dialogs).
    Shortcut { sequence: "?"; enabled: !win.typing; onActivated: help.opened ? help.close() : help.open() }
    Shortcut { sequence: "Q"; enabled: !win.typing; onActivated: Qt.quit() }
    Shortcut { sequence: "S"; enabled: !win.typing; onActivated: win.sidebarOpen = !win.sidebarOpen }
    Shortcut { sequence: "R"; enabled: !win.typing; onActivated: backend.refreshNow() }
    Shortcut { sequence: "O"; enabled: !win.typing; onActivated: backend.addLocalFolder() }
    Shortcut { sequence: "D"; enabled: !win.typing; onActivated: debugDialog.opened ? debugDialog.close() : debugDialog.open() }
    Shortcut {
        sequence: "Escape"
        enabled: !win.typing
        onActivated: {
            if (help.opened)
                help.close()
            else if (backend.viewerOpen)
                backend.closeViewer()
            else if (backend.selectedCount > 0)
                backend.clearSelection()
        }
    }
    Shortcut {
        sequence: "Return"
        enabled: !win.typing && !backend.viewerOpen && backend.totalCount > 0
        onActivated: backend.openFocused()
    }
    Shortcut {
        sequence: "Space"
        enabled: !win.typing && backend.totalCount > 0
        onActivated: backend.viewerOpen ? backend.closeViewer() : backend.openFocused()
    }
    Shortcut {
        sequence: "Left"
        enabled: !win.typing && backend.totalCount > 0
        onActivated: backend.viewerOpen ? backend.stepViewer(-1) : backend.moveFocus(-1)
    }
    Shortcut {
        sequence: "Right"
        enabled: !win.typing && backend.totalCount > 0
        onActivated: backend.viewerOpen ? backend.stepViewer(1) : backend.moveFocus(1)
    }
    Shortcut {
        sequence: "Up"
        enabled: !win.typing && !backend.viewerOpen && backend.totalCount > 0
        onActivated: backend.moveFocusRow(-1)
    }
    Shortcut {
        sequence: "Down"
        enabled: !win.typing && !backend.viewerOpen && backend.totalCount > 0
        onActivated: backend.moveFocusRow(1)
    }
    Shortcut {
        sequence: "H"
        enabled: !win.typing && backend.totalCount > 0
        onActivated: backend.viewerOpen ? backend.stepViewer(-1) : backend.moveFocus(-1)
    }
    Shortcut {
        sequence: "L"
        enabled: !win.typing && backend.totalCount > 0
        onActivated: backend.viewerOpen ? backend.stepViewer(1) : backend.moveFocus(1)
    }
    Shortcut {
        sequence: "K"
        enabled: !win.typing && !backend.viewerOpen && backend.totalCount > 0
        onActivated: backend.moveFocusRow(-1)
    }
    Shortcut {
        sequence: "J"
        enabled: !win.typing && !backend.viewerOpen && backend.totalCount > 0
        onActivated: backend.moveFocusRow(1)
    }
    Shortcut {
        sequence: "X"
        enabled: !win.typing && !backend.viewerOpen && backend.focusedIndex >= 0
        onActivated: backend.toggleSelected(backend.focusedIndex)
    }
    Shortcut {
        sequences: [StandardKey.Copy]
        enabled: !win.typing && backend.totalCount > 0
        onActivated: backend.copyAssetToClipboard(-1)
    }
    Shortcut {
        sequences: [StandardKey.Save]
        enabled: !win.typing && backend.totalCount > 0
        onActivated: backend.exportCurrentOrSelected()
    }

    Item {
        anchors.fill: parent
        LayoutMirroring.enabled: win.rightToLeft
        LayoutMirroring.childrenInherit: true

        RowLayout {
            anchors.fill: parent
            spacing: 0

            // Left collapsible sidebar: Library views + Sources (iCloud & Local Folders).
            Rectangle {
                id: sidebar
                objectName: "sidebar"
                visible: win.sidebarOpen
                Layout.preferredWidth: 220
                Layout.fillHeight: true
                color: theme.colors.lighter_background || theme.background

                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 12
                    spacing: 8

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 8

                        Label {
                            text: "Chitra"
                            font.pixelSize: 18
                            font.bold: true
                            Layout.fillWidth: true
                        }

                        Label {
                            text: win.syncLabelText()
                            font.pixelSize: 11
                            color: backend.authState === "authenticated" ? theme.accent : (theme.colors.muted || theme.foreground)
                            elide: Text.ElideRight
                        }
                    }

                    Label {
                        Layout.topMargin: 8
                        text: qsTr("Library")
                        font.pixelSize: 11
                        font.bold: true
                        color: theme.colors.muted || theme.foreground
                    }

                    // All Photos item
                    Rectangle {
                        objectName: "navAll"
                        Layout.fillWidth: true
                        Layout.preferredHeight: 36
                        radius: Math.min(4, theme.radius)
                        color: backend.activeView === "all" && backend.activeSourceId === ""
                               ? theme.colors.selection : "transparent"

                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: 10
                            anchors.rightMargin: 10
                            Label {
                                text: qsTr("All Photos")
                                Layout.fillWidth: true
                                elide: Text.ElideRight
                            }
                            Label {
                                text: {
                                    var _lang = translator.language
                                    return backend.allCount.toLocaleString(Qt.locale(), 'f', 0)
                                }
                                font.pixelSize: 12
                                color: theme.colors.muted || theme.foreground
                            }
                        }
                        MouseArea {
                            anchors.fill: parent
                            onClicked: {
                                backend.setSourceFilter("")
                                backend.setView("all")
                            }
                        }
                    }

                    // Favorites item
                    Rectangle {
                        objectName: "navFavorites"
                        Layout.fillWidth: true
                        Layout.preferredHeight: 36
                        radius: Math.min(4, theme.radius)
                        color: backend.activeView === "favorites"
                               ? theme.colors.selection : "transparent"

                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: 10
                            anchors.rightMargin: 10
                            Label {
                                text: qsTr("Favorites")
                                Layout.fillWidth: true
                                elide: Text.ElideRight
                            }
                            Label {
                                text: {
                                    var _lang = translator.language
                                    return backend.favoritesCount.toLocaleString(Qt.locale(), 'f', 0)
                                }
                                font.pixelSize: 12
                                color: theme.colors.muted || theme.foreground
                            }
                        }
                        MouseArea {
                            anchors.fill: parent
                            onClicked: backend.setView("favorites")
                        }
                    }

                    Label {
                        Layout.topMargin: 12
                        text: qsTr("Sources")
                        font.pixelSize: 11
                        font.bold: true
                        color: theme.colors.muted || theme.foreground
                    }

                    ListView {
                        objectName: "sourcesList"
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        clip: true
                        spacing: 2
                        model: backend.sources
                        delegate: Rectangle {
                            required property var modelData
                            width: ListView.view.width
                            height: 36
                            radius: Math.min(4, theme.radius)
                            color: backend.activeSourceId === modelData.sourceId
                                   ? theme.colors.selection : "transparent"

                            RowLayout {
                                anchors.fill: parent
                                anchors.leftMargin: 10
                                anchors.rightMargin: 10
                                spacing: 6

                                Label {
                                    text: modelData.label
                                    Layout.fillWidth: true
                                    elide: Text.ElideRight
                                }
                                Label {
                                    text: {
                                        var _lang = translator.language
                                        return Number(modelData.itemCount).toLocaleString(Qt.locale(), 'f', 0)
                                    }
                                    font.pixelSize: 12
                                    color: theme.colors.muted || theme.foreground
                                }
                            }
                            MouseArea {
                                anchors.fill: parent
                                onClicked: {
                                    backend.setView("all")
                                    backend.setSourceFilter(modelData.sourceId)
                                }
                            }
                        }
                    }

                    Button {
                        id: addFolderBtn
                        objectName: "addFolderButton"
                        Layout.fillWidth: true
                        text: qsTr("Add Local Folder")
                        Material.roundedScale: theme.radius
                        focusPolicy: Qt.NoFocus
                        onClicked: backend.addLocalFolder()
                        background: Rectangle {
                            implicitHeight: 36
                            radius: Math.min(6, theme.radius)
                            color: addFolderBtn.down ? theme.colors.selection : theme.background
                            border.color: theme.colors.selection
                            border.width: 1
                        }
                    }

                    Button {
                        id: icloudSignInBtn
                        objectName: "sidebarSignInButton"
                        Layout.fillWidth: true
                        visible: backend.authState !== "authenticated"
                        text: backend.authState === "needs_2fa" ? qsTr("Enter 2FA Code") : qsTr("Sign in to iCloud")
                        highlighted: true
                        Material.roundedScale: theme.radius
                        focusPolicy: Qt.NoFocus
                        onClicked: backend.authState === "needs_2fa" ? twoFactorDialog.open() : signInDialog.open()
                        background: Rectangle {
                            implicitHeight: 36
                            radius: Math.min(6, theme.radius)
                            color: theme.accent
                            opacity: icloudSignInBtn.down ? 0.85 : 1.0
                        }
                        contentItem: Label {
                            text: icloudSignInBtn.text
                            font: icloudSignInBtn.font
                            color: theme.accentForeground
                            horizontalAlignment: Text.AlignHCenter
                            verticalAlignment: Text.AlignVCenter
                            elide: Text.ElideRight
                        }
                    }
                }
            }

            // Divider line
            Rectangle {
                visible: win.sidebarOpen
                Layout.preferredWidth: 1
                Layout.fillHeight: true
                color: theme.colors.selection || theme.background
            }

            // Right side: StackLayout switching between Grid (0) and Full-Window Viewer (1).
            StackLayout {
                Layout.fillWidth: true
                Layout.fillHeight: true
                currentIndex: backend.viewerOpen ? 1 : 0

                // Page 0: Chronological Photo Grid + Toolbar + Scrubber
                Item {
                    id: gridPage

                    ColumnLayout {
                        anchors.fill: parent
                        spacing: 0

                        // Top status / action bar
                        Rectangle {
                            Layout.fillWidth: true
                            Layout.preferredHeight: 48
                            color: theme.background

                            RowLayout {
                                anchors.fill: parent
                                anchors.leftMargin: 16
                                anchors.rightMargin: 16
                                spacing: 10

                                Label {
                                    objectName: "viewHeading"
                                    text: backend.activeView === "favorites" ? qsTr("Favorites") : qsTr("All Photos")
                                    font.pixelSize: 16
                                    font.bold: true
                                }

                                Label {
                                    objectName: "photoCountLabel"
                                    text: {
                                        var _lang = translator.language
                                        return qsTr("%Ln photos", "", backend.totalCount)
                                    }
                                    font.pixelSize: 13
                                    color: theme.colors.muted || theme.foreground
                                }

                                Rectangle {
                                    visible: backend.newSinceLastOpenCount > 0
                                    radius: Math.min(4, theme.radius)
                                    color: theme.accent
                                    Layout.preferredHeight: 22
                                    Layout.preferredWidth: newBadgeLabel.implicitWidth + 14

                                    Label {
                                        id: newBadgeLabel
                                        anchors.centerIn: parent
                                        text: {
                                            var _lang = translator.language
                                            return qsTr("%Ln new", "", backend.newSinceLastOpenCount)
                                        }
                                        font.pixelSize: 11
                                        font.bold: true
                                        color: theme.accentForeground
                                    }
                                }

                                Item { Layout.fillWidth: true }

                                // Selection controls
                                Label {
                                    visible: backend.selectedCount > 0
                                    text: {
                                        var _lang = translator.language
                                        return qsTr("%Ln selected", "", backend.selectedCount)
                                    }
                                    color: theme.accent
                                    font.bold: true
                                }

                                Button {
                                    id: exportBtn
                                    objectName: "exportButton"
                                    visible: backend.totalCount > 0
                                    text: backend.selectedCount > 1 ? qsTr("Export Selected") : qsTr("Export")
                                    Material.roundedScale: theme.radius
                                    focusPolicy: Qt.NoFocus
                                    onClicked: backend.exportCurrentOrSelected()
                                }

                                Button {
                                    objectName: "refreshButton"
                                    text: qsTr("Refresh")
                                    Material.roundedScale: theme.radius
                                    focusPolicy: Qt.NoFocus
                                    onClicked: backend.refreshNow()
                                }
                            }
                        }

                        // Auth / Error / Notice banner
                        Rectangle {
                            objectName: "banner"
                            visible: win.authBannerText() !== "" || backend.errorMessage !== "" || backend.noticeMessage !== ""
                            Layout.fillWidth: true
                            Layout.preferredHeight: bannerRow.implicitHeight + 16
                            color: theme.colors.lighter_background || theme.colors.selection

                            RowLayout {
                                id: bannerRow
                                anchors.fill: parent
                                anchors.margins: 8
                                anchors.leftMargin: 16
                                anchors.rightMargin: 16
                                spacing: 12

                                Label {
                                    Layout.fillWidth: true
                                    wrapMode: Text.Wrap
                                    font.pixelSize: 13
                                    color: backend.errorMessage !== "" ? (theme.colors.red || theme.foreground) : theme.foreground
                                    text: backend.errorMessage !== ""
                                          ? backend.errorMessage
                                          : (backend.noticeMessage !== "" ? backend.noticeMessage : win.authBannerText())
                                }

                                Button {
                                    id: bannerActionBtn
                                    visible: backend.authState === "needs_login"
                                             || backend.authState === "session_expired"
                                             || backend.authState === "needs_2fa"
                                             || backend.authState === "adp_blocked"
                                    highlighted: true
                                    Material.roundedScale: theme.radius
                                    focusPolicy: Qt.NoFocus
                                    text: backend.authState === "adp_blocked"
                                          ? qsTr("Retry")
                                          : (backend.authState === "needs_2fa" ? qsTr("Enter Code") : qsTr("Sign In"))
                                    onClicked: {
                                        if (backend.authState === "adp_blocked")
                                            backend.retryAuth()
                                        else if (backend.authState === "needs_2fa")
                                            twoFactorDialog.open()
                                        else
                                            signInDialog.open()
                                    }
                                    background: Rectangle {
                                        implicitHeight: 34
                                        radius: Math.min(6, theme.radius)
                                        color: theme.accent
                                    }
                                    contentItem: Label {
                                        text: bannerActionBtn.text
                                        font: bannerActionBtn.font
                                        color: theme.accentForeground
                                        horizontalAlignment: Text.AlignHCenter
                                        verticalAlignment: Text.AlignVCenter
                                    }
                                }

                                Button {
                                    visible: backend.errorMessage !== "" || backend.noticeMessage !== ""
                                    text: qsTr("Dismiss")
                                    Material.roundedScale: theme.radius
                                    focusPolicy: Qt.NoFocus
                                    onClicked: backend.clearNotice()
                                }
                            }
                        }

                        // Sync progress bar (thin, non-intrusive)
                        ProgressBar {
                            Layout.fillWidth: true
                            visible: backend.syncBusy
                            indeterminate: backend.syncTotal <= 0
                            value: backend.syncTotal > 0 ? Math.min(1.0, backend.syncSynced / backend.syncTotal) : 0
                        }

                        // Main Grid + Year/Month Scrubber
                        Item {
                            id: gridArea
                            Layout.fillWidth: true
                            Layout.fillHeight: true

                            readonly property int scrubberWidth: backend.dateBuckets.length > 1 ? 78 : 0
                            readonly property int usableWidth: Math.max(200, width - scrubberWidth - 24)
                            readonly property int computedColumns: Math.max(2, Math.floor(usableWidth / 168))
                            readonly property real tileGap: 4
                            readonly property real tileSize: Math.floor((usableWidth - tileGap * (computedColumns - 1)) / computedColumns)

                            onComputedColumnsChanged: backend.rowModel.columns = computedColumns
                            Component.onCompleted: backend.rowModel.columns = computedColumns

                            ListView {
                                id: gridList
                                objectName: "gridList"
                                anchors.top: parent.top
                                anchors.bottom: parent.bottom
                                anchors.left: parent.left
                                anchors.right: scrubberRail.visible ? scrubberRail.left : parent.right
                                anchors.leftMargin: 12
                                anchors.rightMargin: 12
                                clip: true
                                reuseItems: true
                                cacheBuffer: 900
                                model: backend.rowModel
                                spacing: gridArea.tileGap
                                onContentYChanged: viewportPrioTimer.restart()
                                onCountChanged: viewportPrioTimer.restart()

                                delegate: Item {
                                    id: rowDelegate
                                    required property bool isHeader
                                    required property string headerLabel
                                    required property int headerCount
                                    required property var rowTiles

                                    width: ListView.view ? ListView.view.width : 0
                                    height: isHeader ? 42 : gridArea.tileSize

                                    // Date header row
                                    RowLayout {
                                        visible: rowDelegate.isHeader
                                        anchors.fill: parent
                                        anchors.topMargin: 10
                                        spacing: 8

                                        Label {
                                            text: rowDelegate.headerLabel
                                            font.pixelSize: 15
                                            font.bold: true
                                            elide: Text.ElideRight
                                        }
                                        Label {
                                            text: {
                                                var _lang = translator.language
                                                return qsTr("%Ln items", "", rowDelegate.headerCount)
                                            }
                                            font.pixelSize: 12
                                            color: theme.colors.muted || theme.foreground
                                        }
                                        Item { Layout.fillWidth: true }
                                    }

                                    // N-tile thumbnail row
                                    Row {
                                        visible: !rowDelegate.isHeader
                                        spacing: gridArea.tileGap
                                        height: gridArea.tileSize

                                        Repeater {
                                            model: rowDelegate.isHeader ? [] : rowDelegate.rowTiles

                                            delegate: Rectangle {
                                                id: tile
                                                required property var modelData
                                                readonly property int flatIdx: modelData.flatIndex
                                                readonly property bool isFocused: backend.focusedIndex === flatIdx
                                                readonly property bool isTileSelected: {
                                                    var _rev = backend.selectionRevision
                                                    return backend.isSelected(flatIdx)
                                                }

                                                width: gridArea.tileSize
                                                height: gridArea.tileSize
                                                radius: Math.min(4, theme.radius)
                                                clip: true
                                                color: theme.colors.lighter_background || theme.colors.selection

                                                Image {
                                                    anchors.fill: parent
                                                    asynchronous: true
                                                    cache: false
                                                    fillMode: Image.PreserveAspectCrop
                                                    source: tile.modelData.thumbUrl
                                                    sourceSize: Qt.size(
                                                        Math.ceil(gridArea.tileSize * Screen.devicePixelRatio),
                                                        Math.ceil(gridArea.tileSize * Screen.devicePixelRatio)
                                                    )
                                                }

                                                // Selection / focus border
                                                Rectangle {
                                                    anchors.fill: parent
                                                    color: "transparent"
                                                    radius: tile.radius
                                                    border.width: tile.isTileSelected ? 3 : (tile.isFocused ? 2 : 0)
                                                    border.color: theme.accent
                                                }

                                                // New-since-last-open accent dot
                                                Rectangle {
                                                    visible: tile.modelData.isNew
                                                    anchors.top: parent.top
                                                    anchors.left: parent.left
                                                    anchors.margins: 6
                                                    width: 8
                                                    height: 8
                                                    radius: 4
                                                    color: theme.accent
                                                }

                                                // Multi-select checkmark badge
                                                Rectangle {
                                                    visible: tile.isTileSelected
                                                    anchors.top: parent.top
                                                    anchors.right: parent.right
                                                    anchors.margins: 6
                                                    width: 20
                                                    height: 20
                                                    radius: 10
                                                    color: theme.accent
                                                    Label {
                                                        anchors.centerIn: parent
                                                        text: "✓"
                                                        font.pixelSize: 12
                                                        font.bold: true
                                                        color: theme.accentForeground
                                                    }
                                                }

                                                // Video / Live Photo / Favorite badges
                                                Row {
                                                    anchors.bottom: parent.bottom
                                                    anchors.left: parent.left
                                                    anchors.margins: 5
                                                    spacing: 4

                                                    Rectangle {
                                                        visible: tile.modelData.isVideo
                                                        radius: Math.min(4, theme.radius)
                                                        color: "#B3000000"
                                                        width: vidLbl.implicitWidth + 10
                                                        height: 18
                                                        Label {
                                                            id: vidLbl
                                                            anchors.centerIn: parent
                                                            text: qsTr("VIDEO")
                                                            font.pixelSize: 10
                                                            font.bold: true
                                                            color: "#FFFFFF"
                                                        }
                                                    }

                                                    Rectangle {
                                                        visible: tile.modelData.isLivePhoto && !tile.modelData.isVideo
                                                        radius: Math.min(4, theme.radius)
                                                        color: "#B3000000"
                                                        width: liveLbl.implicitWidth + 10
                                                        height: 18
                                                        Label {
                                                            id: liveLbl
                                                            anchors.centerIn: parent
                                                            text: qsTr("LIVE")
                                                            font.pixelSize: 10
                                                            font.bold: true
                                                            color: "#FFFFFF"
                                                        }
                                                    }
                                                }

                                                Rectangle {
                                                    visible: tile.modelData.isFavorite
                                                    anchors.bottom: parent.bottom
                                                    anchors.right: parent.right
                                                    anchors.margins: 5
                                                    width: 20
                                                    height: 20
                                                    radius: 10
                                                    color: "#B3000000"
                                                    Label {
                                                        anchors.centerIn: parent
                                                        text: "♥"
                                                        font.pixelSize: 11
                                                        color: "#FFFFFF"
                                                    }
                                                }

                                                // External drag-and-drop: populate mimeData imperatively ONLY when drag starts
                                                // so scrolling never triggers original downloads.
                                                Drag.dragType: Drag.Automatic
                                                Drag.supportedActions: Qt.CopyAction

                                                DragHandler {
                                                    id: tileDrag
                                                    target: null
                                                    acceptedModifiers: Qt.AltModifier | Qt.ControlModifier
                                                    onActiveChanged: {
                                                        if (active) {
                                                            const urls = backend.dragUrlsForIndex(tile.flatIdx)
                                                            if (urls.length > 0) {
                                                                tile.Drag.mimeData = { "text/uri-list": urls }
                                                                tile.Drag.active = true
                                                            }
                                                        } else {
                                                            tile.Drag.active = false
                                                        }
                                                    }
                                                }

                                                MouseArea {
                                                    anchors.fill: parent
                                                    onClicked: function(mouse) {
                                                        if (mouse.modifiers & Qt.ShiftModifier) {
                                                            backend.selectRangeTo(tile.flatIdx)
                                                            backend.setFocusedIndex(tile.flatIdx)
                                                        } else if (mouse.modifiers & Qt.ControlModifier) {
                                                            backend.toggleSelected(tile.flatIdx)
                                                            backend.setFocusedIndex(tile.flatIdx)
                                                        } else {
                                                            if (backend.selectedCount > 0)
                                                                backend.clearSelection()
                                                            backend.setFocusedIndex(tile.flatIdx)
                                                        }
                                                    }
                                                    onDoubleClicked: backend.openViewer(tile.flatIdx)
                                                }
                                            }
                                        }
                                    }
                                }
                            }

                            // Right-edge Year/Month scrubber rail for jumping across 50k+ items.
                            Rectangle {
                                id: scrubberRail
                                objectName: "scrubberRail"
                                visible: backend.dateBuckets.length > 1
                                anchors.top: parent.top
                                anchors.bottom: parent.bottom
                                anchors.right: parent.right
                                width: 78
                                color: "transparent"

                                property string hoveredLabel: ""

                                ListView {
                                    anchors.fill: parent
                                    anchors.margins: 4
                                    anchors.topMargin: 8
                                    anchors.bottomMargin: 8
                                    clip: true
                                    spacing: 2
                                    model: backend.dateBuckets
                                    delegate: Rectangle {
                                        required property var modelData
                                        width: ListView.view.width
                                        height: 22
                                        radius: Math.min(4, theme.radius)
                                        color: scrubMouse.containsMouse ? theme.colors.selection : "transparent"

                                        Label {
                                            anchors.fill: parent
                                            anchors.leftMargin: 4
                                            anchors.rightMargin: 4
                                            horizontalAlignment: Text.AlignHCenter
                                            verticalAlignment: Text.AlignVCenter
                                            text: modelData.label
                                            font.pixelSize: 10
                                            color: scrubMouse.containsMouse ? theme.accent : (theme.colors.muted || theme.foreground)
                                            elide: Text.ElideRight
                                        }

                                        MouseArea {
                                            id: scrubMouse
                                            anchors.fill: parent
                                            hoverEnabled: true
                                            onEntered: scrubberRail.hoveredLabel = modelData.label
                                            onExited: scrubberRail.hoveredLabel = ""
                                            onClicked: gridList.positionViewAtIndex(modelData.firstRow, ListView.Beginning)
                                        }
                                    }
                                }
                            }

                            // Empty state: never a blank pane.
                            ColumnLayout {
                                objectName: "emptyState"
                                visible: backend.totalCount === 0
                                anchors.centerIn: parent
                                spacing: 14
                                width: Math.min(400, parent.width - 48)

                                Label {
                                    Layout.fillWidth: true
                                    horizontalAlignment: Text.AlignHCenter
                                    text: backend.activeView === "favorites"
                                          ? qsTr("No favorite photos yet")
                                          : qsTr("No photos yet")
                                    font.pixelSize: 20
                                    font.bold: true
                                }

                                Label {
                                    Layout.fillWidth: true
                                    horizontalAlignment: Text.AlignHCenter
                                    wrapMode: Text.Wrap
                                    color: theme.colors.muted || theme.foreground
                                    text: qsTr("Sign in to iCloud Photos or add a local folder to start browsing.")
                                }

                                RowLayout {
                                    Layout.alignment: Qt.AlignHCenter
                                    spacing: 10

                                    Button {
                                        id: emptySignInBtn
                                        visible: backend.authState !== "authenticated"
                                        highlighted: true
                                        Material.roundedScale: theme.radius
                                        focusPolicy: Qt.NoFocus
                                        text: qsTr("Sign in to iCloud")
                                        onClicked: signInDialog.open()
                                        background: Rectangle {
                                            implicitHeight: 36
                                            radius: Math.min(6, theme.radius)
                                            color: theme.accent
                                        }
                                        contentItem: Label {
                                            text: emptySignInBtn.text
                                            font: emptySignInBtn.font
                                            color: theme.accentForeground
                                            horizontalAlignment: Text.AlignHCenter
                                            verticalAlignment: Text.AlignVCenter
                                        }
                                    }

                                    Button {
                                        text: qsTr("Add Local Folder")
                                        Material.roundedScale: theme.radius
                                        focusPolicy: Qt.NoFocus
                                        onClicked: backend.addLocalFolder()
                                    }
                                }
                            }
                        }
                    }
                }

                // Page 1: Full-Window Photo Viewer
                Item {
                    id: viewerPage
                    objectName: "viewerPage"

                    ColumnLayout {
                        anchors.fill: parent
                        spacing: 0

                        // Viewer top bar
                        Rectangle {
                            Layout.fillWidth: true
                            Layout.preferredHeight: 48
                            color: theme.colors.lighter_background || theme.background

                            RowLayout {
                                anchors.fill: parent
                                anchors.leftMargin: 12
                                anchors.rightMargin: 12
                                spacing: 10

                                Button {
                                    objectName: "viewerBackButton"
                                    text: qsTr("Back")
                                    Material.roundedScale: theme.radius
                                    focusPolicy: Qt.NoFocus
                                    onClicked: backend.closeViewer()
                                }

                                Label {
                                    objectName: "viewerFilename"
                                    text: backend.viewerAsset.filename || ""
                                    font.bold: true
                                    elide: Text.ElideMiddle
                                    Layout.fillWidth: true
                                }

                                Label {
                                    text: backend.viewerAsset.dateText || ""
                                    font.pixelSize: 12
                                    color: theme.colors.muted || theme.foreground
                                }

                                Button {
                                    objectName: "viewerCopyButton"
                                    text: qsTr("Copy")
                                    Material.roundedScale: theme.radius
                                    focusPolicy: Qt.NoFocus
                                    onClicked: backend.copyAssetToClipboard(backend.viewerIndex)
                                }

                                Button {
                                    id: viewerExportBtn
                                    objectName: "viewerExportButton"
                                    highlighted: true
                                    text: qsTr("Export Original")
                                    Material.roundedScale: theme.radius
                                    focusPolicy: Qt.NoFocus
                                    onClicked: backend.exportCurrentOrSelected()
                                    background: Rectangle {
                                        implicitHeight: 34
                                        radius: Math.min(6, theme.radius)
                                        color: theme.accent
                                    }
                                    contentItem: Label {
                                        text: viewerExportBtn.text
                                        font: viewerExportBtn.font
                                        color: theme.accentForeground
                                        horizontalAlignment: Text.AlignHCenter
                                        verticalAlignment: Text.AlignVCenter
                                    }
                                }
                            }
                        }

                        // Viewer canvas with instant thumbnail preview and imperative drag-out
                        Item {
                            id: viewerCanvas
                            Layout.fillWidth: true
                            Layout.fillHeight: true

                            // Instant cached thumbnail preview while full-resolution display loads.
                            Image {
                                anchors.fill: parent
                                anchors.margins: 16
                                visible: backend.viewerOpen && viewerImage.status !== Image.Ready
                                asynchronous: true
                                cache: false
                                fillMode: Image.PreserveAspectFit
                                source: backend.viewerOpen && backend.viewerAsset.thumbUrl
                                        ? backend.viewerAsset.thumbUrl : ""
                            }

                            Image {
                                id: viewerImage
                                objectName: "viewerImage"
                                anchors.fill: parent
                                anchors.margins: 16
                                asynchronous: true
                                cache: false
                                fillMode: Image.PreserveAspectFit
                                source: backend.viewerOpen && backend.viewerAsset.displayUrl
                                        ? backend.viewerAsset.displayUrl : ""
                                sourceSize: Qt.size(
                                    Math.ceil(width * Screen.devicePixelRatio),
                                    Math.ceil(height * Screen.devicePixelRatio)
                                )
                            }

                            BusyIndicator {
                                anchors.centerIn: parent
                                running: backend.viewerOpen && viewerImage.status === Image.Loading
                            }

                            Drag.dragType: Drag.Automatic
                            Drag.supportedActions: Qt.CopyAction
                            DragHandler {
                                id: viewerDrag
                                target: null
                                onActiveChanged: {
                                    if (active) {
                                        const urls = backend.dragUrlsForIndex(backend.viewerIndex)
                                        if (urls.length > 0) {
                                            viewerCanvas.Drag.mimeData = { "text/uri-list": urls }
                                            viewerCanvas.Drag.active = true
                                        }
                                    } else {
                                        viewerCanvas.Drag.active = false
                                    }
                                }
                            }

                            Button {
                                id: prevBtn
                                anchors.left: parent.left
                                anchors.verticalCenter: parent.verticalCenter
                                anchors.leftMargin: 16
                                visible: backend.viewerIndex > 0
                                width: 40
                                height: 40
                                text: "‹"
                                focusPolicy: Qt.NoFocus
                                onClicked: backend.stepViewer(-1)
                                background: Rectangle {
                                    radius: 20
                                    color: "#88000000"
                                }
                                contentItem: Label {
                                    text: prevBtn.text
                                    font.pixelSize: 22
                                    color: "#FFFFFF"
                                    horizontalAlignment: Text.AlignHCenter
                                    verticalAlignment: Text.AlignVCenter
                                }
                            }

                            Button {
                                id: nextBtn
                                anchors.right: parent.right
                                anchors.verticalCenter: parent.verticalCenter
                                anchors.rightMargin: 16
                                visible: backend.viewerIndex >= 0 && backend.viewerIndex < backend.totalCount - 1
                                width: 40
                                height: 40
                                text: "›"
                                focusPolicy: Qt.NoFocus
                                onClicked: backend.stepViewer(1)
                                background: Rectangle {
                                    radius: 20
                                    color: "#88000000"
                                }
                                contentItem: Label {
                                    text: nextBtn.text
                                    font.pixelSize: 22
                                    color: "#FFFFFF"
                                    horizontalAlignment: Text.AlignHCenter
                                    verticalAlignment: Text.AlignVCenter
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Apple ID Sign-In Dialog
    Dialog {
        id: signInDialog
        objectName: "signInDialog"
        anchors.centerIn: Overlay.overlay
        modal: true
        title: qsTr("Sign in to iCloud Photos")
        Material.roundedScale: theme.radius
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        standardButtons: Dialog.Ok | Dialog.Cancel
        onOpened: {
            appleIdField.text = backend.appleId
            passwordField.text = ""
            if (appleIdField.text === "")
                appleIdField.forceActiveFocus()
            else
                passwordField.forceActiveFocus()
        }
        onAccepted: {
            if (appleIdField.text.trim() !== "" && passwordField.text !== "")
                backend.signIn(appleIdField.text.trim(), passwordField.text)
            passwordField.text = ""
        }

        ColumnLayout {
            implicitWidth: 360
            spacing: 12
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 12
                color: theme.colors.muted || theme.foreground
                text: qsTr("Your password is never stored on disk. Only the trusted session cookie is saved locally.")
            }

            TextField {
                id: appleIdField
                Layout.fillWidth: true
                placeholderText: qsTr("Apple ID (email)")
                onAccepted: passwordField.forceActiveFocus()
            }

            TextField {
                id: passwordField
                Layout.fillWidth: true
                placeholderText: qsTr("Password")
                echoMode: TextInput.Password
                onAccepted: signInDialog.accept()
            }
        }
    }

    // 2FA Verification Dialog
    Dialog {
        id: twoFactorDialog
        objectName: "twoFactorDialog"
        anchors.centerIn: Overlay.overlay
        modal: true
        title: qsTr("Two-Factor Verification")
        Material.roundedScale: theme.radius
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        standardButtons: Dialog.Ok | Dialog.Cancel
        onOpened: {
            codeField.text = ""
            codeField.forceActiveFocus()
        }
        onAccepted: {
            if (codeField.text.trim() !== "")
                backend.submit2FA(codeField.text.trim())
        }

        ColumnLayout {
            implicitWidth: 320
            spacing: 12
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 13
                text: qsTr("Enter the 6-digit verification code sent to your trusted Apple device.")
            }

            TextField {
                id: codeField
                Layout.fillWidth: true
                placeholderText: qsTr("6-digit code")
                onAccepted: twoFactorDialog.accept()
            }
        }
    }

    // Redacted Debug Log & Cache Info Dialog (D)
    Dialog {
        id: debugDialog
        objectName: "debugDialog"
        anchors.centerIn: Overlay.overlay
        modal: true
        title: qsTr("Diagnostics & Cache")
        Material.roundedScale: theme.radius
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        standardButtons: Dialog.Close

        ColumnLayout {
            implicitWidth: 520
            implicitHeight: 320
            spacing: 10
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Label {
                Layout.fillWidth: true
                font.pixelSize: 12
                text: {
                    var _lang = translator.language
                    return qsTr("Thumbnails: %1 MB · Originals: %2 MB / %3 GB")
                        .arg(backend.cacheThumbMb.toLocaleString(Qt.locale(), 'f', 1))
                        .arg(backend.cacheOriginalsMb.toLocaleString(Qt.locale(), 'f', 1))
                        .arg(backend.originalsBudgetGb)
                }
            }

            ScrollView {
                Layout.fillWidth: true
                Layout.fillHeight: true
                TextArea {
                    readOnly: true
                    wrapMode: Text.Wrap
                    font.pixelSize: 11
                    text: backend.debugLogs.length > 0
                          ? backend.debugLogs.join("\n")
                          : qsTr("No sidecar diagnostic messages yet.")
                }
            }
        }
    }

    // Keyboard Shortcuts Overlay (?)
    Popup {
        id: help
        objectName: "help"
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        padding: 24
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }

        ColumnLayout {
            spacing: 8
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Repeater {
                model: [
                    { keys: "← → ↑ ↓", action: qsTr("Navigate photos") },
                    { keys: "Enter / Space", action: qsTr("Open or close viewer") },
                    { keys: "X / Shift+Click", action: qsTr("Select photos for batch export") },
                    { keys: "Ctrl+C", action: qsTr("Copy photo to clipboard") },
                    { keys: "Ctrl+S", action: qsTr("Export original photo(s)") },
                    { keys: "R", action: qsTr("Refresh library") },
                    { keys: "S", action: qsTr("Toggle sidebar") },
                    { keys: "O", action: qsTr("Add local folder") },
                    { keys: "D", action: qsTr("Diagnostics and cache") },
                    { keys: "Esc", action: qsTr("Close viewer or clear selection") },
                    { keys: "?", action: qsTr("Show or hide the shortcuts") },
                    { keys: "Q", action: qsTr("Quit") }
                ]
                delegate: RowLayout {
                    required property var modelData
                    spacing: 24

                    Label {
                        Layout.preferredWidth: 112
                        text: modelData.keys
                        color: theme.accent
                        font.bold: true
                    }
                    Label { text: modelData.action }
                }
            }
        }
    }
}

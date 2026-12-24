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

    readonly property bool rightToLeft: Application.layoutDirection === Qt.RightToLeft
    // Wait for the saved session check and in-flight auth before offering credentials again.
    readonly property bool signInAvailable: backend.authState !== "resuming"
                                           && backend.authState !== "signing_in"
                                           && backend.authState !== "verifying_2fa"
                                           && backend.authState !== "authenticated"
                                           && backend.authState !== "clearing_library"
                                           && backend.authState !== "sidecar_missing"
                                           && !backend.demoMode
    property bool sidebarOpen: true
    // Room the page headers leave for showSidebarButton while the sidebar is hidden.
    readonly property int sidebarButtonInset: sidebarOpen ? 0 : 44
    // Mute of the video or Live Photo in the viewer. A new clip starts with the "start videos
    // muted" setting, unless the user has muted or unmuted in the viewer: that choice holds for
    // the session. The setting is sampled as a clip starts, so changing it never alters
    // one that is playing.
    property bool videoMuted: false
    property bool videoMuteChosen: false
    function setVideoMuted(muted) {
        videoMuted = muted
        videoMuteChosen = true
    }
    property string videoMuteSampledFor: ""
    // Once per clip: when the viewer steps to another asset, and (forced) when a player loads,
    // which also covers replaying the same Live Photo. Signals that fire during a clip (download
    // progress, favorite) never reach the setting.
    function sampleVideoMute(forced) {
        const id = backend.viewerAsset.assetId || ""
        if (!forced && id === videoMuteSampledFor)
            return
        videoMuteSampledFor = id
        if (!videoMuteChosen)
            videoMuted = backend.videosStartMuted
    }
    Connections {
        target: backend
        function onViewerChanged() { win.sampleVideoMute(false) }
    }

    readonly property bool viewerIsVideo: backend.viewerOpen && Boolean(backend.viewerAsset.isVideo)
    readonly property bool viewerIsLivePhoto: backend.viewerOpen && Boolean(backend.viewerAsset.isLivePhoto && !backend.viewerAsset.isVideo)
    readonly property bool inMap: backend.activeView === "map" && !backend.viewerOpen && !win.removingLibrary
    // Clear and Continue, or Sign Out and Remove: its progress replaces the photos.
    readonly property bool removingLibrary: backend.authState === "clearing_library"
    readonly property bool inGrid: !backend.viewerOpen && !win.inMap && backend.totalCount > 0 && !win.removingLibrary
    readonly property var activeVideoPlayer: videoPlayerLoader.item
    readonly property var activeMapView: mapViewLoader.item
    readonly property var activeCompressedView: compressedViewsLoader.item
    readonly property var activePeopleView: peopleLoader.item
    readonly property var preferencesSheet: preferencesLoader.item
    readonly property var goToDateSheet: goToDateLoader.item
    readonly property var signOutSheet: signOutLoader.item
    readonly property var indexSheet: indexSheetLoader.item
    readonly property var albumProposalSheet: albumProposalLoader.item
    readonly property var activeSlideshow: slideshowLoader.item
    readonly property bool dialogTyping: signInDialog.opened || twoFactorDialog.opened || debugDialog.opened
                                         || preferencesDialog.opened || aboutDialog.visible || goToDateDialog.opened
                                         || accountDialog.opened || deleteDialog.opened || uploadConfirmDialog.opened
                                         || signOutDialog.opened || albumProposalDialog.opened || indexDialog.opened
    // Return and Space press the focused header control, sidebar row, or timeline rail control instead of opening a photo.
    readonly property bool headerControlFocused: syncHeaderControl.controlFocused || bannerActionBtn.activeFocus || newPhotosBadge.activeFocus
                                                 || demoSignInBtn.activeFocus || deletionsBanner.controlFocused
                                                 || Boolean(indexNotice.item && (indexNotice.item as IndexNotice).controlFocused)
                                                 || activeFocusItem instanceof SidebarViewRow
                                                 || activeFocusItem instanceof SidebarFoldRow
                                                 || activeFocusItem instanceof SidebarCombo
                                                 || scrubberRail.activeFocus
    function focusVisibleContent() {
        if (win.inPeople && win.activePeopleView) {
            win.activePeopleView.takeFocus()
            return
        }
        const target = gridArea && gridArea.visible && !backend.viewerOpen && !win.inMap
                     ? gridArea : win.contentItem
        if (target)
            target.forceActiveFocus(Qt.OtherFocusReason)
    }

    // Removing the last focused rail delegate leaves its FocusScope as the window target.
    // Return to visible content for every such removal (resize, model, year, or style).
    onActiveFocusItemChanged: {
        firstGPressMs = 0
        if (scrubberRail && scrubberRail.activeFocus
                && (!activeFocusItem || activeFocusItem === scrubberRail))
            win.focusVisibleContent()
    }
    readonly property bool typing: dialogTyping || help.opened || photoContextMenu.opened || applicationMenu.opened
                                   || (albumSortCombo.popup && albumSortCombo.popup.visible)
                                   || Boolean(librarySwitcherLoader.item && (librarySwitcherLoader.item as SidebarCombo).popup.visible)
                                   || Boolean(activeMapView && activeMapView.searchInputFocused)
                                   || searchFocused

    // Searching the library (#465): a view like the others, whose photos the search field finds.
    readonly property bool inSearch: backend.activeView === "search"
    // People (#466): a view without photos of its own. Opening someone is a search for them.
    readonly property bool inPeople: backend.activeView === "people" && !win.removingLibrary
    // The keyboard follows, unless the user is typing.
    onInPeopleChanged: Qt.callLater(() => { if (!win.typing && !backend.viewerOpen) win.focusVisibleContent() })
    // Its photos are in order of how well they match a description, so nothing goes by date.
    readonly property bool rankedSearch: inSearch && backend.search.ranked
    readonly property var searchField: searchFieldLoader.item
    readonly property bool searchFocused: Boolean(searchField && searchField.activeFocus)

    // The search field takes the bar's room while it is typed in or its search is on.
    readonly property bool searchInUse: searchFocused || inSearch || Boolean(searchField && searchField.search.running)
    // Selected photos turn the grid's bar into a selection bar, unless the user is typing in it.
    readonly property bool selecting: backend.selectedCount > 0 && !searchFocused

    readonly property string searchPlaceholder: {
        const _lang = translator.language
        return qsTr("Search: beach sunset, Anna 2019, \"invoice\"")
    }

    // "/" and Ctrl+F. Places has a search of its own.
    function focusSearch() {
        if (win.inMap) {
            if (win.activeMapView)
                win.activeMapView.focusSearch()
            return
        }
        searchFieldLoader.used = true
        win.searchField.focusText()
    }

    function takeKeyboardFromSearch() {
        if (win.searchFocused)
            win.focusVisibleContent()
    }

    property bool applicationDialogFromMenu: false
    property bool applicationMenuFromKeyboard: false
    onSidebarOpenChanged: {
        if (!sidebarOpen) {
            // Hidden QML items keep focus. Preserve focus outside the sidebar, but hand
            // its own controls back to the grid before they can swallow Return/Space.
            const headerFocused = syncHeaderControl.controlFocused
            let focused = activeFocusItem
            while (focused && focused !== sidebar)
                focused = focused.parent
            applicationMenu.close()
            if (headerFocused || focused === sidebar)
                win.focusVisibleContent()
        }
    }

    function toggleApplicationMenu(fromKeyboard) {
        if (applicationMenu.opened) {
            applicationMenu.close()
            return
        }
        const button = syncHeaderControl.applicationMenuButton
        applicationMenuFromKeyboard = !!fromKeyboard
        // Only a keyboard user gets the focus ring back on close; after a mouse click it would
        // linger, and the keys belong to whatever had them before.
        applicationMenu.openAt(win.rightToLeft ? button.width : 0, button.height + 6, fromKeyboard,
                               fromKeyboard ? button : null)
    }

    function restoreApplicationMenuFocus() {
        if (!applicationDialogFromMenu)
            return
        applicationDialogFromMenu = false
        // Only a keyboard user gets the focus ring back; after a mouse click it would linger.
        if (sidebarOpen && applicationMenuFromKeyboard)
            syncHeaderControl.applicationMenuButton.forceActiveFocus(Qt.PopupFocusReason)
        else
            win.focusVisibleContent()
    }

    // Closing the viewer is a step back in history, so Forward reopens the photo.
    function leaveViewer() {
        if (backend.canGoBack)
            backend.goBack()
        else
            backend.closeViewer()
    }

    function showNewestPhotos() {
        if (gridArea.isCompressedView)
            backend.gridGranularity = "all"
        gridWheelHandler.stop()
        gridList.cancelFlick()
        if (backend.activeView === "all" && backend.activeSourceId === "")
            backend.moveFocusHome()
        else
            backend.showSource("") // a new view opens at its newest photos
        gridList.positionViewAtBeginning()
    }

    // The library the photos on screen are held to: Shared Albums belong to neither one, and
    // the review of held deletions shows all that Apply would take.
    readonly property string viewLibrary: backend.activeView === "deletions"
                                          || (backend.activeView === "album" && backend.activeAlbumSourceId === "icloud_shared")
                                          ? "both" : backend.library
    function libraryName(key) {
        const _lang = translator.language
        return key === "personal" ? qsTr("Personal Library")
             : key === "shared" ? qsTr("Shared Library") : qsTr("Both Libraries")
    }

    // Sidebar media types (Q28) in MediaKind bit order (catalogsnapshot.h): each row's
    // count is backend.mediaKindCounts[i], and glyphs come from media.ttf
    // (tools/build_media_glyphs.py).
    readonly property var mediaTypes: {
        const _lang = translator.language
        return [
            { view: "videos", glyph: "\ue001", label: qsTr("Videos") },
            { view: "live", glyph: "\ue002", label: qsTr("Live Photos") },
            { view: "portrait", glyph: "\ue003", label: qsTr("Portrait") },
            { view: "panoramas", glyph: "\ue004", label: qsTr("Panoramas") },
            { view: "timelapse", glyph: "\ue005", label: qsTr("Time-lapse") },
            { view: "slomo", glyph: "\ue006", label: qsTr("Slo-mo") },
            { view: "bursts", glyph: "\ue007", label: qsTr("Bursts") },
            { view: "screenshots", glyph: "\ue008", label: qsTr("Screenshots") },
            { view: "animated", glyph: "\ue009", label: qsTr("Animated") }
        ]
    }
    readonly property bool hasMediaTypes: backend.mediaKindCounts.some(n => n > 0)
    // Scrolls the sidebar so a row that got keyboard focus is on screen.
    function revealSidebarItem(item) {
        sidebarWheelScroller.stop()
        const y = item.mapToItem(sidebarNavCol, 0, 0).y
        if (y < sidebarScroll.contentY)
            sidebarScroll.contentY = y
        else if (y + item.height > sidebarScroll.contentY + sidebarScroll.height)
            sidebarScroll.contentY = Math.min(y + item.height - sidebarScroll.height,
                                              Math.max(0, sidebarScroll.contentHeight - sidebarScroll.height))
    }
    // The title of a filtered library view, or "" for All Photos, albums and Places.
    function viewTitle(view) {
        const _lang = translator.language
        if (view === "favorites")
            return qsTr("Favorites")
        if (view === "recent")
            return qsTr("Recently Added")
        if (view === "edited")
            return qsTr("Edited")
        if (view === "deletions")
            return qsTr("Reported as deleted")
        if (view === "deleted")
            return qsTr("Recently Deleted")
        if (view === "search")
            return qsTr("Search")
        if (view === "people")
            return qsTr("People")
        const t = mediaTypes.find(m => m.view === view)
        return t ? t.label : ""
    }

    function backText(target) {
        const _lang = translator.language
        switch (target ? target.kind : "") {
        case "photo": return qsTr("Back to photo")
        case "places": return qsTr("Back to Places")
        case "favorites": return qsTr("Back to Favorites")
        case "view": return qsTr("Back to %1").arg(viewTitle(target.view))
        case "album": return qsTr("Back to %1").arg(target.title)
        case "all": return qsTr("Back to All Photos")
        default: return qsTr("Back")
        }
    }

    FontLoader {
        id: mediaGlyphFont
        objectName: "mediaGlyphFont"
        source: "qrc:/glyphs/media.ttf"
    }
    // Its icons for buttons (IconButton.glyph), as tools/build_media_glyphs.py numbers them.
    readonly property string glyphInfo: "\ue00b"
    readonly property string glyphPlus: "\ue00c"
    readonly property string glyphClose: "\ue00d"
    readonly property string glyphCheck: "\ue00e"
    readonly property string glyphChevronDown: "\ue00f"
    readonly property string glyphChevronRight: "\ue010"
    readonly property string glyphChevronLeft: "\ue011"
    readonly property string glyphCopy: "\ue012"
    readonly property string glyphExport: "\ue013"
    readonly property string glyphMore: "\ue014"
    readonly property string glyphSearch: "\ue015"
    readonly property string glyphTrash: "\ue016"

    // The grid tiles' top-left badges, shared so a tile holds one Loader for both (F0.8).
    Component {
        id: gridNewDot
        Rectangle {
            objectName: "tileNewDot"
            width: gridArea.chromeTier === 2 ? 8 : 6
            height: width
            radius: width / 2
            color: theme.accent
        }
    }
    Component {
        id: gridDaysLeftBadge
        Rectangle {
            id: daysLeftBadge
            objectName: "tileDaysLeftBadge"
            readonly property var host: parent
            readonly property int daysLeft: host ? host.daysLeft : -1
            radius: Math.min(gridArea.tileRadius, theme.radius)
            color: "#B3000000"
            width: daysLeftLabel.implicitWidth + (gridArea.chromeTier === 2 ? 10 : 6)
            height: gridArea.chromeTier === 2 ? 18 : 16
            Text {
                id: daysLeftLabel
                objectName: "tileDaysLeftText"
                anchors.centerIn: parent
                text: {
                    const _lang = translator.language
                    return qsTr("%Ln days", "", daysLeftBadge.daysLeft)
                }
                font.pixelSize: 10
                font.bold: true
                font.features: { "tnum": 1 }
                color: "#FFFFFF"
                Accessible.role: Accessible.StaticText
                Accessible.name: text
            }
        }
    }

    Component {
        id: gridPhotoCue
        Text {
            objectName: "tilePhotoPlaceholder"
            text: "\ue000"
            font.family: mediaGlyphFont.name
            font.pixelSize: 28
            color: theme.colors.muted || theme.foreground
            opacity: 0.35
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
    }

    Component {
        id: gridPreviewPixels
        Image {
            id: previewPixels
            objectName: "tilePreview"
            readonly property var host: parent
            readonly property bool hasPreview: status === Image.Ready
                && (implicitWidth > 1 || implicitHeight > 1)
            asynchronous: true
            cache: false
            fillMode: Image.PreserveAspectCrop
            source: host ? host.previewUrl : ""
            Loader {
                anchors.fill: parent
                active: !previewPixels.hasPreview && !previewPixels.host.previewIsVideo
                sourceComponent: gridPhotoCue
            }
        }
    }

    // A sidebar row that opens a filtered library view (a media type, Recently Added,
    // Edited). Tab reaches it and Return opens it; arrows stay with the grid's shortcuts.
    component SidebarViewRow: Rectangle {
        id: viewRow
        required property string view
        required property string label
        property string glyph: ""
        property int count: 0
        property bool opening: false // it takes a moment, and the search icon may not be in sight
        property int indent: 0 // under a SidebarFoldRow
        readonly property bool isActive: backend.activeView === view
        Layout.fillWidth: true
        Layout.preferredHeight: 34
        radius: Math.min(4, theme.radius)
        color: isActive ? theme.colors.selection : "transparent"
        border.width: activeFocus ? 1 : 0
        border.color: theme.accent
        activeFocusOnTab: true

        Accessible.role: Accessible.Button
        Accessible.name: label
        Accessible.onPressAction: open()

        // Tab reaches each row; window shortcuts route arrows to the active view.
        // Hand focus to visible content, including compressed and Places views.
        function open() {
            backend.setView(view)
            win.focusVisibleContent()
        }
        Keys.onReturnPressed: open()
        Keys.onEnterPressed: open()
        onActiveFocusChanged: if (activeFocus) win.revealSidebarItem(viewRow)
        // A row emptied by sync hides; it must not keep focus (and Return) while hidden.
        onVisibleChanged: if (!visible && activeFocus) win.focusVisibleContent()

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: 10 + viewRow.indent
            anchors.rightMargin: 10
            spacing: 8
            Text {
                objectName: "mediaTypeIcon"
                visible: viewRow.glyph !== ""
                text: viewRow.glyph
                font.family: mediaGlyphFont.name
                font.pixelSize: 15
                color: viewRow.isActive ? theme.foreground : (theme.colors.muted || theme.foreground)
                Layout.preferredWidth: 15
                Accessible.ignored: true
            }
            Label {
                text: viewRow.label
                Layout.fillWidth: true
                elide: Text.ElideRight
            }
            Label {
                text: {
                    const _lang = translator.language
                    return viewRow.count.toLocaleString(Qt.locale(), 'f', 0)
                }
                font.pixelSize: 12
                color: viewRow.opening ? theme.accent : viewRow.isActive ? theme.foreground : (theme.colors.muted || theme.foreground)
            }
        }
        MouseArea {
            anchors.fill: parent
            onClicked: viewRow.open()
        }
    }

    // The row that folds a sidebar section (Q46): click or Return opens and closes it in place.
    component SidebarFoldRow: Rectangle {
        id: foldRow
        required property string label
        required property bool open
        property int count: 0 // the rows the section holds
        signal toggled()
        Layout.fillWidth: true
        Layout.preferredHeight: 34
        radius: Math.min(4, theme.radius)
        color: "transparent"
        border.width: activeFocus ? 1 : 0
        border.color: theme.accent
        activeFocusOnTab: true

        Accessible.role: Accessible.Button
        Accessible.name: label
        Accessible.expandable: true
        Accessible.expanded: open
        Accessible.onPressAction: toggled()

        Keys.onReturnPressed: toggled()
        Keys.onEnterPressed: toggled()
        onActiveFocusChanged: if (activeFocus) win.revealSidebarItem(foldRow)
        onVisibleChanged: if (!visible && activeFocus) win.focusVisibleContent()

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            spacing: 8
            Text {
                objectName: "foldChevron"
                text: foldRow.open ? win.glyphChevronDown
                                   : win.rightToLeft ? win.glyphChevronLeft : win.glyphChevronRight
                font.family: mediaGlyphFont.name
                font.pixelSize: 12
                color: theme.colors.muted || theme.foreground
                horizontalAlignment: Text.AlignHCenter
                Layout.preferredWidth: 12
                Accessible.ignored: true
            }
            Label {
                text: foldRow.label
                Layout.fillWidth: true
                elide: Text.ElideRight
            }
            Label {
                objectName: "foldCount"
                text: {
                    const _lang = translator.language
                    return foldRow.count.toLocaleString(Qt.locale(), 'f', 0)
                }
                font.pixelSize: 12
                color: theme.colors.muted || theme.foreground
            }
        }
        MouseArea {
            anchors.fill: parent
            onClicked: foldRow.toggled()
        }
    }

    // A compact dropdown in the sidebar: the library switcher and the album sort order.
    component SidebarCombo: ComboBox {
        id: combo
        // Only the current choice as muted text and a chevron, at the end of a heading.
        property bool compact: false
        required property var options // [{ key, label }]
        required property string currentKey
        required property string optionPrefix // objectName of an option, less its key
        signal chosen(string key)

        Layout.fillWidth: true
        implicitHeight: 26
        font.pixelSize: 11
        textRole: "label"
        valueRole: "key"
        model: options
        currentIndex: Math.max(0, options.findIndex(o => o.key === currentKey))
        onActivated: idx => {
            if (idx >= 0 && idx < options.length)
                chosen(options[idx].key)
        }
        Accessible.role: Accessible.ComboBox
        // ComboBox opens on Space only. Return opens it too, on release: both its press and its
        // release would close an open popup, so a press that chose an option mustn't reopen it.
        property bool returnOpens: false
        Keys.onPressed: event => {
            if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
                returnOpens = !popup.visible
        }
        Keys.onReleased: event => {
            if ((event.key === Qt.Key_Return || event.key === Qt.Key_Enter) && returnOpens) {
                returnOpens = false
                popup.open()
                event.accepted = true
            }
        }
        onActiveFocusChanged: if (activeFocus) win.revealSidebarItem(combo)

        // The width a compact one takes unless its heading leaves less.
        readonly property real naturalWidth: Math.ceil(compactText.advanceWidth) + 28
        TextMetrics {
            id: compactText
            font.pixelSize: 11
            text: combo.displayText
        }
        leftPadding: 0
        rightPadding: 0

        contentItem: Item {
            Label {
                anchors.fill: parent
                readonly property bool flipped: combo.compact ? win.rightToLeft : combo.mirrored
                leftPadding: combo.compact ? (flipped ? 18 : 4) : flipped ? 20 : 8 // the arrow's side
                rightPadding: combo.compact ? (flipped ? 4 : 18) : flipped ? 8 : 20
                LayoutMirroring.enabled: false // the padding above says which side is which
                horizontalAlignment: flipped ? Text.AlignRight : Text.AlignLeft
                text: combo.displayText
                font.pixelSize: 11
                color: combo.compact ? (theme.colors.muted || theme.foreground) : theme.foreground
                verticalAlignment: Text.AlignVCenter
                elide: Text.ElideRight
            }
        }

        indicator: Text {
            anchors.right: parent.right
            anchors.rightMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            text: win.glyphChevronDown
            font.family: mediaGlyphFont.name
            font.pixelSize: 10
            color: theme.colors.muted || theme.foreground
        }

        background: Rectangle {
            implicitHeight: 26
            radius: Math.min(4, theme.radius)
            color: combo.hovered || combo.pressed
                   ? theme.colors.selection
                   : combo.compact ? "transparent" : (theme.colors.lighter_background || theme.background)
            border.width: combo.compact && !combo.activeFocus ? 0 : 1
            border.color: combo.activeFocus ? theme.accent : (theme.colors.selection || theme.foreground)
        }

        delegate: ItemDelegate {
            id: comboOption
            required property var modelData
            required property int index
            readonly property bool isCurrent: combo.currentKey === modelData.key
            objectName: combo.optionPrefix + modelData.key
            text: modelData.label
            Accessible.name: text
            width: ListView.view ? ListView.view.width : combo.width
            height: 28
            highlighted: combo.highlightedIndex === index
            contentItem: Label {
                text: comboOption.text
                font.pixelSize: 11
                font.bold: comboOption.isCurrent
                color: comboOption.highlighted ? theme.accentForeground : theme.foreground
                verticalAlignment: Text.AlignVCenter
                elide: Text.ElideRight
            }
            background: Rectangle {
                radius: Math.min(3, theme.radius)
                color: comboOption.highlighted ? theme.accent
                       : (comboOption.isCurrent ? theme.colors.selection : "transparent")
            }
        }

        popup: Popup {
            // A compact one opens under the chevron, its trailing edge.
            x: combo.compact && !win.rightToLeft ? combo.width - width : 0
            y: combo.height + 2
            width: Math.max(combo.width, 148)
            padding: 4
            margins: combo.compact ? 4 : -1 // kept inside the window
            // Return and Space belong to the photos again once a choice is made or dismissed.
            onClosed: if (combo.activeFocus) win.focusVisibleContent()
            contentItem: ListView {
                clip: true
                implicitHeight: contentHeight
                model: combo.popup.visible ? combo.delegateModel : null
                currentIndex: combo.highlightedIndex
                spacing: 1
            }
            background: Rectangle {
                radius: Math.min(6, theme.radius)
                color: theme.colors.lighter_background || theme.background
                border.width: 1
                border.color: theme.colors.selection || theme.foreground
            }
        }
    }

    component SecondaryButton: Button {
        id: secBtn
        implicitHeight: 34
        leftPadding: 12
        rightPadding: 12
        topPadding: 0
        bottomPadding: 0
        focusPolicy: Qt.NoFocus
        background: Rectangle {
            implicitHeight: 34
            radius: Math.min(6, theme.radius)
            color: secBtn.down || secBtn.checked ? theme.colors.selection : theme.background
            border.color: secBtn.activeFocus ? theme.accent : secBtn.hovered ? (theme.colors.muted || theme.foreground) : theme.colors.selection
            border.width: 1
        }
        contentItem: Label {
            textFormat: Text.PlainText
            text: secBtn.text
            font: secBtn.font
            color: theme.foreground
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideRight
        }
    }

    // A button that is only an icon: `tip` says what it does, to the pointer and to a screen reader.
    component IconButton: Button {
        id: iconBtn
        property string glyph: ""
        property string tip: ""
        property int glyphSize: 16
        property bool tintChecked: true
        // Its tooltip is its only visible name: not left to a desktop theme that turns hover on.
        hoverEnabled: true
        implicitWidth: 32
        implicitHeight: 32
        padding: 0
        leftPadding: 0 // Material sets these itself, which `padding` doesn't undo
        rightPadding: 0
        topPadding: 0
        bottomPadding: 0
        topInset: 0
        bottomInset: 0
        focusPolicy: Qt.NoFocus
        opacity: enabled ? 1 : 0.5
        Accessible.role: Accessible.Button
        Accessible.name: tip
        ToolTip.visible: hovered && tip !== ""
        ToolTip.delay: 400
        ToolTip.text: tip
        background: Rectangle {
            radius: Math.min(6, theme.radius)
            readonly property bool lit: iconBtn.checked && iconBtn.tintChecked
            readonly property color tint: lit ? theme.accent : theme.foreground
            color: Qt.rgba(tint.r, tint.g, tint.b, (lit ? 0.16 : 0) + (iconBtn.down ? 0.2 : iconBtn.hovered ? 0.1 : 0))
            border.width: iconBtn.activeFocus ? 1 : 0
            border.color: theme.accent
        }
        contentItem: Text {
            text: iconBtn.glyph
            font.family: mediaGlyphFont.name
            font.pixelSize: iconBtn.glyphSize
            color: iconBtn.checked ? theme.accent : theme.foreground
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            Accessible.ignored: true
        }
    }

    component PrimaryButton: Button {
        id: priBtn
        implicitHeight: 34
        leftPadding: 14
        rightPadding: 14
        topPadding: 0
        bottomPadding: 0
        highlighted: true
        focusPolicy: Qt.NoFocus
        background: Rectangle {
            implicitHeight: 34
            radius: Math.min(6, theme.radius)
            color: theme.accent
            border.width: priBtn.activeFocus ? 2 : 0
            border.color: theme.accentForeground
            opacity: priBtn.down ? 0.85 : (priBtn.hovered ? 0.92 : 1.0)
        }
        contentItem: Label {
            textFormat: Text.PlainText
            text: priBtn.text
            font: priBtn.font
            color: theme.accentForeground
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideRight
        }
    }

    function authBannerText() {
        const _lang = translator.language
        let message = ""
        if (backend.authState === "needs_login")
            message = qsTr("Sign in to iCloud to sync your Apple Photos library.")
        else if (backend.authState === "session_expired")
            message = qsTr("Your iCloud session expired. Sign in again to reconnect.")
        else if (backend.authState === "needs_2fa")
            message = qsTr("Two-factor verification required. Enter the 6-digit code from your Apple device.")
        else if (backend.authState === "adp_blocked")
            message = backend.authHint !== "" ? backend.authHint : qsTr("Advanced Data Protection is blocking web access.")
        else if (backend.authState === "account_mismatch")
            message = qsTr("The photos on this computer belong to another Apple Account.")
        else if (backend.authState === "sidecar_missing")
            message = qsTr("Could not find chitra-sync. Reinstall Chitra or set CHITRA_SYNC_BIN.")
        return message !== "" && backend.syncPaused ? message + "\n" + qsTr("Library updates will stay paused.") : message
    }

    // Started from the demo's Sign in to iCloud (#178): open sign-in once, as soon as the saved
    // session check says it is needed. Signed in already, there is nothing to open.
    property bool signInPending: backend.signInOnStart
    function openPendingSignIn() {
        if (!signInPending || backend.authState === "resuming" || backend.authState === "offline")
            return
        signInPending = false
        if (signInAvailable && (backend.authState === "needs_login" || backend.authState === "session_expired"))
            signInDialog.open()
    }
    Component.onCompleted: openPendingSignIn()

    function openAuthentication() {
        if (backend.authState === "adp_blocked")
            backend.retryAuth()
        else if (backend.authState === "needs_2fa")
            twoFactorDialog.open()
        else if (backend.authState === "account_mismatch")
            accountDialog.open()
        else if (backend.authState === "sidecar_missing")
            debugDialog.open()
        else
            signInDialog.open()
    }

    Connections {
        target: backend
        function onNavigationPositionRequested(row, year, month, dateJump, offset, correction) {
            if (correction && gridArea.jumpGeneration !== gridArea.restoreGeneration)
                return // scrolled since
            gridArea.cancelTimelineJump()
            const generation = gridArea.jumpGeneration
            gridArea.restoreGeneration = generation
            if (gridArea.isCompressedView) {
                Qt.callLater(() => {
                    if (generation === gridArea.jumpGeneration && win.activeCompressedView)
                        win.activeCompressedView.scrollToYearMonth(year, month)
                })
                return
            }
            gridWheelHandler.stop()
            gridList.cancelFlick()
            gridArea.positionRow(row, offset)
            // Again once delegates have laid out, as for a timeline jump.
            gridArea.jumpRow = row
            Qt.callLater(() => {
                if (gridArea.jumpGeneration !== generation || gridArea.jumpRow !== row)
                    return // a newer navigation owns the position
                if (!gridArea.isCompressedView)
                    gridArea.positionRow(row, offset)
                gridArea.updateActiveMonth()
                if (dateJump)
                    gridArea.updateActiveMonthFromFocus()
                viewportPrioTimer.restart()
            })
        }
        function onScrollToRowRequested(rowIndex) {
            gridArea.cancelTimelineJump() // keys supersede any deferred rail positioning
            if (!gridArea.isCompressedView && rowIndex >= 0 && rowIndex < gridList.count) {
                gridList.positionViewAtIndex(rowIndex, ListView.Contain)
                // Contain can scroll, which updates the rail from the viewport top.
                // Keyboard navigation should finish on the photo it just focused.
                gridArea.updateActiveMonthFromFocus()
            }
        }
        function onAuthChanged() {
            win.openPendingSignIn()
            if (backend.authState === "needs_2fa" && !twoFactorDialog.opened) {
                signInDialog.close()
                twoFactorDialog.open()
            } else if (backend.authState === "authenticated") {
                signInDialog.close()
                twoFactorDialog.close()
                viewportPrioTimer.restart()
            } else if (backend.authState === "account_mismatch") {
                signInDialog.close()
                twoFactorDialog.close()
                accountDialog.open()
            }
            if (backend.authState !== "account_mismatch")
                accountDialog.close()
        }
        function onCatalogUpdated() {
            if (photoContextMenu.opened && photoContextMenu.contextKind === "grid" && photoContextMenu.multiCount <= 1) {
                const resolved = win.resolveGridTargetIndex()
                if (resolved < 0) {
                    photoContextMenu.close()
                } else {
                    photoContextMenu.targetFlatIndex = resolved
                    backend.setFocusedIndex(resolved)
                }
            }
            gridArea.refreshActiveMonth()
            // Each column change during a zoom also lands here: throttle, or a steady
            // pinch keeps postponing the visible tiles' priority until it stops.
            if (!gridArea.zoomBusy)
                viewportPrioTimer.restart()
            else if (!viewportPrioTimer.running)
                viewportPrioTimer.start()
        }
        function onViewChanged() {
            gridArea.cancelTimelineJump()
            if (photoContextMenu.opened)
                photoContextMenu.close()
            if (backend.activeView !== "map") {
                gridList.positionViewAtBeginning()
                gridArea.updateActiveMonth()
                viewportPrioTimer.restart()
            }
        }
        function onGridGranularityChanged() {
            gridArea.cancelTimelineJump()
            if (photoContextMenu.opened)
                photoContextMenu.close()
            if (!gridArea.isCompressedView) {
                gridArea.updateActiveMonth()
                viewportPrioTimer.restart()
            }
        }
        function onViewerChanged() {
            if (photoContextMenu.opened)
                photoContextMenu.close()
            if (!backend.viewerOpen)
                viewportPrioTimer.restart()
            else
                Qt.callLater(win.takeKeyboardFromSearch) // `chitra show` opens one also while someone types
        }
    }

    // Prioritizes thumbnails for the exact rows currently visible in the user's viewport.
    Timer {
        id: viewportPrioTimer
        objectName: "viewportPrioTimer"
        interval: 120
        repeat: false
        onTriggered: {
            if (gridList.count <= 0 || backend.viewerOpen || backend.activeView === "map"
                    || gridArea.isCompressedView)
                return
            // The rows on screen through a running zoom's scale: a pinch can last seconds, and
            // the tiles it shows need priority before it ends.
            const topY = gridList.contentY + Math.max(0, gridList.mapFromItem(gridViewportClip, 0, 0).y)
            const botY = gridList.contentY + Math.min(gridList.height,
                                                      gridList.mapFromItem(gridViewportClip, 0, gridViewportClip.height).y)
            // A probe can fall in the gap between rows: look past it. Falling back to row 0
            // asked for every photo above the view.
            let first = gridList.indexAt(16, topY + 8)
            if (first < 0)
                first = gridList.indexAt(16, topY + 8 + gridList.spacing + 1)
            if (first < 0)
                return // rows not built yet (no row lies under either probe)
            let last = gridList.indexAt(16, botY - 8)
            if (last < 0)
                last = gridList.indexAt(16, botY - 8 - gridList.spacing - 1)
            if (last < first)
                last = Math.min(gridList.count - 1, first + 12)
            backend.prioritizeViewport(first, last)
        }
    }

    // New photos count as seen once the top of All Photos has been in front of the user for a
    // moment. Runs only while there are some, so it costs nothing at idle.
    Timer {
        objectName: "newestSeenTimer"
        interval: 2000
        running: backend.hasUnseenNewPhotos && win.active && !backend.viewerOpen
                 && backend.activeView === "all" && backend.activeSourceId === ""
                 && backend.library === "both" // one cutoff covers both: only a look at both counts
                 && !gridArea.isCompressedView && gridList.atYBeginning
        onTriggered: backend.markNewestSeen()
    }

    // Keyboard-first shortcuts (all bare keys disabled while typing in dialogs or viewing help).
    Shortcut { sequence: "?"; enabled: !win.dialogTyping && !applicationMenu.opened; onActivated: help.open() }
    Shortcut { sequence: "Q"; enabled: !win.typing; onActivated: Qt.quit() }
    Shortcut { sequence: "S"; enabled: !win.typing; onActivated: win.sidebarOpen = !win.sidebarOpen }
    // Slideshow (F1.18), loaded only while it runs; it takes the keys until it ends.
    Shortcut {
        sequence: "Shift+S"
        // Off in Years and Months, which show summaries rather than the photos it would play.
        enabled: !win.typing && (backend.viewerOpen || (!win.inMap && !gridArea.isCompressedView && backend.totalCount > 0))
        onActivated: backend.startSlideshow()
    }
    Loader {
        id: slideshowLoader
        objectName: "slideshowLoader"
        active: backend.slideshowRunning
        source: "qrc:/SlideshowView.qml"
        onLoaded: {
            viewerZoom.resetToFit() // a zoomed photo's detail tiles are no use behind it
            const show = win.activeSlideshow
            show.backendRef = backend
            show.hostWindow = win
            show.themeObj = Qt.binding(() => theme)
            show.start()
        }
    }
    // Tap I to show or hide photo info; hold it to peek (InfoPanel sees the release).
    Shortcut { sequence: "I"; autoRepeat: false; enabled: !win.typing && !win.inMap && !win.inPeople; onActivated: backend.info.keyPressed() }
    Shortcut {
        sequence: "F"
        autoRepeat: false
        enabled: !win.typing && backend.favoriteTarget.enabled
        onActivated: backend.toggleFavorite()
    }
    Shortcut {
        sequences: ["Del", "Backspace"]
        autoRepeat: false
        enabled: !win.typing && backend.deleteTarget.enabled
                 && (backend.viewerOpen || (!win.inMap && !gridArea.isCompressedView))
        onActivated: win.promptDeleteCurrent()
    }
    // The demo (#178) has no iCloud library to refresh or pause.
    Shortcut { sequence: "R"; enabled: !win.typing && !backend.demoMode; onActivated: backend.refreshNow() }
    // With the sidebar closed, nothing in Places or the review of deletions names the library.
    Shortcut { sequence: "Shift+L"; enabled: !win.typing && backend.hasSharedLibrary && !backend.slideshowRunning; onActivated: backend.cycleLibrary((win.inMap || backend.activeView === "deletions") && !win.sidebarOpen) }
    Shortcut { sequence: "Shift+R"; enabled: !win.typing && !backend.demoMode; onActivated: backend.toggleSyncPaused() }
    // Adding photos to iCloud (F3.7, Q29). Each way in refuses with the reason when uploads are off.
    // Uploads go to the open album, otherwise the Library (Q29).
    function uploadAlbum() { return backend.activeView === "album" ? backend.activeAlbumId : "" }
    Shortcut { sequence: "Ctrl+Shift+I"; enabled: !win.typing; onActivated: backend.uploads.importFiles(win.uploadAlbum()) }
    Shortcut { sequences: [StandardKey.Paste]; enabled: !win.typing; onActivated: backend.uploads.paste(win.uploadAlbum()) }
    Shortcut { sequences: [StandardKey.Undo]; enabled: !win.typing && backend.uploads.undoText !== ""; onActivated: backend.uploads.undo() }
    Shortcut {
        sequence: "P"
        enabled: !win.typing && !backend.viewerOpen
        onActivated: {
            if (backend.activeView !== "map")
                backend.openMap()
            else if (["all", "favorites", "view", "album"].includes(backend.backTarget.kind))
                backend.goBack() // back to where you were in the grid
            else
                backend.setView("all")
        }
    }
    // Browser-style history; the mouse's side buttons do the same (see historyMouse).
    Shortcut { sequence: "Alt+Left"; enabled: !win.typing; onActivated: backend.goBack() }
    Shortcut { sequence: "Alt+Right"; enabled: !win.typing; onActivated: backend.goForward() }
    Shortcut {
        sequence: "+"
        enabled: !win.typing && (win.inMap || (backend.viewerOpen && !win.viewerIsVideo) || win.inGrid)
        onActivated: win.inMap ? backend.mapController.zoomIn()
                               : (backend.viewerOpen ? viewerZoom.zoomIn() : gridArea.stepZoom(1, -1, -1, false))
    }
    Shortcut {
        sequence: "="
        enabled: !win.typing && (win.inMap || (backend.viewerOpen && !win.viewerIsVideo) || win.inGrid)
        onActivated: win.inMap ? backend.mapController.zoomIn()
                               : (backend.viewerOpen ? viewerZoom.zoomIn() : gridArea.stepZoom(1, -1, -1, false))
    }
    Shortcut {
        sequence: "-"
        enabled: !win.typing && (win.inMap || (backend.viewerOpen && !win.viewerIsVideo) || win.inGrid)
        onActivated: win.inMap ? backend.mapController.zoomOut()
                               : (backend.viewerOpen ? viewerZoom.zoomOut() : gridArea.stepZoom(-1, -1, -1, false))
    }
    Shortcut {
        sequence: "0"
        enabled: !win.typing && (win.inMap || (backend.viewerOpen && !win.viewerIsVideo) || win.inGrid)
        onActivated: win.inMap ? backend.mapController.fitAllPhotos()
                               : (backend.viewerOpen ? viewerZoom.zoomToFit() : gridArea.resetZoom())
    }
    Shortcut {
        sequences: ["Ctrl++", "Ctrl+="]
        enabled: !win.typing && win.inGrid
        onActivated: gridArea.stepZoom(1, -1, -1, false)
    }
    Shortcut {
        sequence: "Ctrl+-"
        enabled: !win.typing && win.inGrid
        onActivated: gridArea.stepZoom(-1, -1, -1, false)
    }
    Shortcut {
        sequence: "Ctrl+0"
        enabled: !win.typing && win.inGrid
        onActivated: gridArea.resetZoom()
    }
    Shortcut {
        sequence: "1"
        enabled: !win.typing && backend.viewerOpen && !win.viewerIsVideo
        onActivated: viewerZoom.zoomActual()
    }
    Shortcut { sequence: "D"; enabled: !win.typing; onActivated: debugDialog.opened ? debugDialog.close() : debugDialog.open() }
    // Closing it again with Ctrl+, is the sheet's own shortcut: a modal sheet blocks this one.
    Shortcut { sequence: "Ctrl+,"; enabled: !win.typing; onActivated: preferencesDialog.open() }
    Shortcut { sequences: ["/", "Ctrl+F"]; enabled: !win.typing && !backend.viewerOpen && !win.removingLibrary; onActivated: win.focusSearch() }
    Shortcut { sequence: "Ctrl+G"; enabled: !win.typing && !win.rankedSearch && !backend.viewerOpen && !win.inMap && !backend.viewLoading && backend.totalCount > 0; onActivated: goToDateDialog.open() }
    Shortcut { sequence: "1"; enabled: !win.typing && !backend.viewerOpen && !win.inMap && backend.totalCount > 0; onActivated: backend.gridGranularity = "years" }
    Shortcut { sequence: "2"; enabled: !win.typing && !backend.viewerOpen && !win.inMap && backend.totalCount > 0; onActivated: backend.gridGranularity = "months" }
    Shortcut { sequence: "3"; enabled: !win.typing && !backend.viewerOpen && !win.inMap && backend.totalCount > 0; onActivated: backend.gridGranularity = "days" }
    Shortcut { sequence: "4"; enabled: !win.typing && !backend.viewerOpen && !win.inMap && backend.totalCount > 0; onActivated: backend.gridGranularity = "all" }
    Shortcut { sequence: "T"; enabled: !win.typing && !backend.viewerOpen && !win.inMap && backend.rowModel.monthBucketCount > 1; onActivated: backend.toggleTimelineStyle() }
    Shortcut {
        sequence: "Escape"
        enabled: !win.dialogTyping && !syncHeaderControl.detailsOpen && !photoContextMenu.opened && !applicationMenu.opened
        onActivated: {
            if (help.opened)
                help.close()
            else if (win.inMap && win.activeMapView && win.activeMapView.searchInputFocused)
                win.activeMapView.dismissSearch()
            else if (win.searchFocused) {
                win.searchField.clear()
                win.focusVisibleContent()
            } else if (backend.viewerOpen && viewerZoom.userZoomed)
                viewerZoom.zoomToFit()
            else if (backend.viewerOpen)
                win.leaveViewer()
            else if (win.inMap && backend.mapController.drawerOpen)
                backend.mapController.closeDrawer()
            else if (!win.inSearch && win.searchField && win.searchField.search.running)
                backend.leaveSearch() // before its photos take the place of these
            else if (backend.selectedCount > 0)
                backend.clearSelection()
            else if (win.inSearch || win.inPeople || backend.peopleOpening)
                backend.leaveSearch()
            else if (backend.errorMessage !== "" || backend.noticeMessage !== "")
                backend.clearNotice()
        }
    }
    Shortcut {
        sequence: "Return"
        enabled: !win.typing && !win.headerControlFocused && !zoomHudResetBtn.activeFocus
                 && !backend.viewerOpen && !win.inMap && backend.totalCount > 0
        onActivated: backend.openFocused()
    }
    Shortcut {
        sequence: "Space"
        enabled: !win.typing && !win.headerControlFocused && !zoomHudResetBtn.activeFocus
                 && !viewerFavoriteButton.activeFocus
                 && !viewerMediaRetryButton.activeFocus && (backend.viewerOpen || (!win.inMap && backend.totalCount > 0))
        onActivated: {
            if (!backend.viewerOpen) {
                backend.openFocused()
            } else if (win.viewerIsVideo) {
                if (win.activeVideoPlayer && !win.activeVideoPlayer.hasError)
                    win.activeVideoPlayer.togglePlayPause()
                else if (backend.viewerMediaError !== "" || (win.activeVideoPlayer && win.activeVideoPlayer.hasError))
                    backend.retryViewerMedia()
            } else {
                win.leaveViewer()
            }
        }
    }
    Shortcut {
        sequence: "Shift+Space"
        enabled: !win.typing && win.viewerIsLivePhoto
        onActivated: backend.toggleLivePhotoPlayback()
    }
    Shortcut {
        sequence: "M"
        enabled: !win.typing && (win.viewerIsVideo || win.viewerIsLivePhoto)
        onActivated: win.setVideoMuted(!win.videoMuted)
    }
    Shortcut {
        sequence: ","
        enabled: !win.typing && win.viewerIsVideo && Boolean(win.activeVideoPlayer)
        onActivated: win.activeVideoPlayer.stepFrame(-1)
    }
    Shortcut {
        sequence: "."
        enabled: !win.typing && win.viewerIsVideo && Boolean(win.activeVideoPlayer)
        onActivated: win.activeVideoPlayer.stepFrame(1)
    }
    Shortcut {
        sequence: "Left"
        enabled: !win.typing && (win.inMap || backend.viewerOpen || backend.totalCount > 0)
        onActivated: {
            if (win.inMap)
                backend.mapController.panByPixels(80, 0)
            else if (win.viewerIsVideo && win.activeVideoPlayer && win.activeVideoPlayer.playing)
                win.activeVideoPlayer.seekBy(-5000)
            else if (backend.viewerOpen && viewerZoom.userZoomed)
                viewerZoom.panBy(-viewerZoom.panStepX, 0)
            else if (backend.viewerOpen)
                backend.stepViewer(-1)
            else
                backend.moveFocus(-1)
        }
    }
    Shortcut {
        sequence: "Right"
        enabled: !win.typing && (win.inMap || backend.viewerOpen || backend.totalCount > 0)
        onActivated: {
            if (win.inMap)
                backend.mapController.panByPixels(-80, 0)
            else if (win.viewerIsVideo && win.activeVideoPlayer && win.activeVideoPlayer.playing)
                win.activeVideoPlayer.seekBy(5000)
            else if (backend.viewerOpen && viewerZoom.userZoomed)
                viewerZoom.panBy(viewerZoom.panStepX, 0)
            else if (backend.viewerOpen)
                backend.stepViewer(1)
            else
                backend.moveFocus(1)
        }
    }
    Shortcut {
        sequence: "Up"
        enabled: !win.typing && (win.inMap || (backend.viewerOpen && viewerZoom.userZoomed) || (!backend.viewerOpen && backend.totalCount > 0))
        onActivated: {
            if (win.inMap)
                backend.mapController.panByPixels(0, 80)
            else if (backend.viewerOpen)
                viewerZoom.panBy(0, -viewerZoom.panStepY)
            else
                backend.moveFocusRow(-1)
        }
    }
    Shortcut {
        sequence: "Down"
        enabled: !win.typing && (win.inMap || (backend.viewerOpen && viewerZoom.userZoomed) || (!backend.viewerOpen && backend.totalCount > 0))
        onActivated: {
            if (win.inMap)
                backend.mapController.panByPixels(0, -80)
            else if (backend.viewerOpen)
                viewerZoom.panBy(0, viewerZoom.panStepY)
            else
                backend.moveFocusRow(1)
        }
    }
    Shortcut {
        sequence: "PgDown"
        enabled: !win.typing && !backend.viewerOpen && !win.inMap && backend.totalCount > 0
        onActivated: backend.moveFocusPage(1)
    }
    Shortcut {
        sequence: "PgUp"
        enabled: !win.typing && !backend.viewerOpen && !win.inMap && backend.totalCount > 0
        onActivated: backend.moveFocusPage(-1)
    }
    Shortcut {
        sequence: "Home"
        enabled: !win.typing && !backend.viewerOpen && !win.inMap && backend.totalCount > 0
        onActivated: backend.moveFocusHome()
    }
    Shortcut {
        sequence: "End"
        enabled: !win.typing && !backend.viewerOpen && !win.inMap && backend.totalCount > 0
        onActivated: backend.moveFocusEnd()
    }
    // g g and G go to the top and bottom, as in vim. The second g counts within a second of
    // the first, measured when it arrives, so no timer runs. Moving the photo focus (g, Right, g)
    // or the keyboard focus (g, Tab, g) in between cancels it; keys that move neither don't.
    property double firstGPressMs: 0
    Connections {
        target: backend
        function onFocusChanged() { win.firstGPressMs = 0 }
    }
    Shortcut {
        sequence: "G"
        autoRepeat: false
        enabled: !win.typing && !backend.viewerOpen && !win.inMap && !gridArea.isCompressedView && backend.totalCount > 0
        onActivated: {
            const now = Date.now()
            if (now - win.firstGPressMs <= 1000) {
                win.firstGPressMs = 0
                backend.moveFocusHome()
            } else {
                win.firstGPressMs = now
            }
        }
    }
    Shortcut {
        sequence: "Shift+G"
        enabled: !win.typing && !backend.viewerOpen && !win.inMap && !gridArea.isCompressedView && backend.totalCount > 0
        onActivated: backend.moveFocusEnd()
    }
    // [ and ] go to the month above or below the focused photo, as a timeline rail click does.
    // On layouts where brackets need AltGr (Danish: AltGr+8 and AltGr+9) Qt reports no modifier.
    // Like Ctrl+G and Ctrl+A, they wait while a newly opened view loads its first photos.
    function jumpToAdjacentMonth(step) {
        const yearMonth = backend.rowModel.adjacentYearMonth(Math.max(0, backend.focusedIndex), step)
        // Like other keyboard navigation, the shortcut supersedes a decade chosen on the rail.
        gridArea.cancelTimelineJump()
        if (yearMonth >= 0)
            gridArea.jumpGridToYearMonth(Math.floor(yearMonth / 100), yearMonth % 100, "")
    }
    Shortcut {
        sequence: "["
        enabled: !win.typing && !backend.viewerOpen && !win.inMap && !gridArea.isCompressedView && !backend.viewLoading && backend.totalCount > 0
        onActivated: win.jumpToAdjacentMonth(-1)
    }
    Shortcut {
        sequence: "]"
        enabled: !win.typing && !backend.viewerOpen && !win.inMap && !gridArea.isCompressedView && !backend.viewLoading && backend.totalCount > 0
        onActivated: win.jumpToAdjacentMonth(1)
    }
    Shortcut {
        sequence: "H"
        enabled: !win.typing && (backend.viewerOpen || (!win.inMap && backend.totalCount > 0))
        onActivated: {
            if (backend.viewerOpen && viewerZoom.userZoomed)
                viewerZoom.panBy(-viewerZoom.panStepX, 0)
            else if (backend.viewerOpen)
                backend.stepViewer(-1)
            else
                backend.moveFocus(-1)
        }
    }
    Shortcut {
        sequence: "L"
        enabled: !win.typing && (backend.viewerOpen || (!win.inMap && backend.totalCount > 0))
        onActivated: {
            if (backend.viewerOpen && viewerZoom.userZoomed)
                viewerZoom.panBy(viewerZoom.panStepX, 0)
            else if (backend.viewerOpen)
                backend.stepViewer(1)
            else
                backend.moveFocus(1)
        }
    }
    Shortcut {
        sequence: "K"
        enabled: !win.typing && ((backend.viewerOpen && viewerZoom.userZoomed) || (!backend.viewerOpen && !win.inMap && backend.totalCount > 0))
        onActivated: backend.viewerOpen ? viewerZoom.panBy(0, -viewerZoom.panStepY) : backend.moveFocusRow(-1)
    }
    Shortcut {
        sequence: "J"
        enabled: !win.typing && ((backend.viewerOpen && viewerZoom.userZoomed) || (!backend.viewerOpen && !win.inMap && backend.totalCount > 0))
        onActivated: backend.viewerOpen ? viewerZoom.panBy(0, viewerZoom.panStepY) : backend.moveFocusRow(1)
    }
    Shortcut {
        sequence: "X"
        enabled: !win.typing && !backend.viewerOpen && !win.inMap && backend.focusedIndex >= 0
        onActivated: {
            backend.toggleSelected(backend.focusedIndex)
            gridArea.updateActiveMonthFromFocus()
        }
    }
    // Select Day (Q47) without the pointer: the day of the focused photo.
    Shortcut {
        sequence: "Shift+X"
        enabled: !win.typing && !backend.viewerOpen && !win.inMap && !gridArea.isCompressedView && backend.focusedIndex >= 0
        onActivated: backend.toggleDaySelected(backend.rowModel.localDayAt(backend.focusedIndex))
    }
    // Selecting everything stores nothing per photo (Backend::selectAll). Favorite and Delete take
    // at most 500 photos, and Delete always asks, so this never starts a mass change by itself.
    Shortcut {
        sequences: [StandardKey.SelectAll]
        enabled: !win.typing && !backend.viewerOpen && !win.inMap && !gridArea.isCompressedView && !backend.viewLoading && backend.totalCount > 0
        onActivated: backend.selectAll()
    }
    Shortcut {
        sequences: [StandardKey.Copy]
        enabled: !win.typing && (backend.viewerOpen || (!win.inMap && backend.totalCount > 0))
        onActivated: backend.copyAssetToClipboard(-1)
    }
    Shortcut {
        sequences: [StandardKey.Save]
        enabled: !win.typing && (backend.viewerOpen || (!win.inMap && backend.totalCount > 0))
        onActivated: backend.exportCurrentOrSelected()
    }
    // One photo at a time: each would need a chooser of its own.
    Shortcut {
        sequence: "Ctrl+O"
        autoRepeat: false
        enabled: !win.typing && (backend.viewerOpen
                                 || (!win.inMap && !gridArea.isCompressedView && backend.totalCount > 0 && backend.selectedCount <= 1))
        onActivated: backend.openWith(-1)
    }
    Shortcut {
        sequences: ["Menu", "Shift+F10"]
        enabled: !win.typing && (backend.viewerOpen || (!win.inMap && !gridArea.isCompressedView && backend.focusedIndex >= 0))
        onActivated: win.openKeyboardContextMenu()
    }

    function gridTileAnchorScenePos(flatIndex) {
        const rowIdx = backend.rowModel.rowForAssetIndex(flatIndex)
        if (rowIdx >= 0 && rowIdx < gridList.count) {
            gridList.positionViewAtIndex(rowIdx, ListView.Contain)
            const rowItem = gridList.itemAtIndex(rowIdx)
            if (rowItem) {
                const cols = Math.max(1, backend.rowModel.columns)
                let col = 0
                for (let c = 0; c < cols; ++c) {
                    if (backend.rowModel.assetIndexAt(rowIdx, c) === flatIndex) {
                        col = c
                        break
                    }
                }
                const visualCol = win.rightToLeft ? (cols - 1 - col) : col
                const tileX = 12 + visualCol * (gridArea.tileSize + gridArea.tileGap)
                              + gridArea.tileSize / 2
                const tileY = rowItem.height / 2
                const pt = rowItem.mapToItem(null, tileX, tileY)
                return { x: pt.x, y: pt.y }
            }
        }
        const fallback = gridArea.mapToItem(null, gridArea.width / 2, gridArea.height / 2)
        return { x: fallback.x, y: fallback.y }
    }

    function resolveGridTargetIndex() {
        if (photoContextMenu.targetCompositeKey === "")
            return -1
        return backend.rowModel.indexForKey(photoContextMenu.targetCompositeKey)
    }

    function openGridContextMenu(flatIndex, sceneX, sceneY, fromKeyboard) {
        if (flatIndex < 0 || backend.totalCount <= 0)
            return
        const asset = backend.rowModel.assetAt(flatIndex)
        const key = asset && asset.compositeKey ? String(asset.compositeKey) : ""
        if (key === "")
            return
        const tileSelected = backend.isSelected(flatIndex)
        if (tileSelected && backend.selectedCount > 1) {
            backend.setFocusedIndex(flatIndex)
            photoContextMenu.multiCount = backend.selectedCount
        } else if (fromKeyboard && backend.selectedCount > 1) {
            photoContextMenu.multiCount = backend.selectedCount
        } else {
            if (backend.selectedCount > 0 && !tileSelected)
                backend.clearSelection()
            backend.setFocusedIndex(flatIndex)
            photoContextMenu.multiCount = 0
        }
        gridArea.updateActiveMonthFromFocus()
        photoContextMenu.contextKind = "grid"
        photoContextMenu.targetFlatIndex = flatIndex
        photoContextMenu.targetCompositeKey = key
        photoContextMenu.openAt(sceneX, sceneY, fromKeyboard, gridArea)
    }

    function openViewerContextMenu(sceneX, sceneY, fromKeyboard, opener) {
        if (!backend.viewerOpen || !backend.viewerAsset.compositeKey)
            return
        photoContextMenu.contextKind = "viewer"
        photoContextMenu.targetFlatIndex = -1
        photoContextMenu.targetCompositeKey = String(backend.viewerAsset.compositeKey)
        photoContextMenu.multiCount = 0
        photoContextMenu.openAt(sceneX, sceneY, fromKeyboard, viewerCanvas, opener)
    }

    // The viewer's More button: the photo's context menu, under it and ending where it ends.
    function toggleViewerMoreMenu(button) {
        if (photoContextMenu.opened && photoContextMenu.opener === button) {
            photoContextMenu.close()
            return
        }
        const pt = button.mapToItem(null, win.rightToLeft ? 0 : button.width, button.height + 4)
        openViewerContextMenu(pt.x, pt.y, false, button)
    }

    function openKeyboardContextMenu() {
        if (backend.viewerOpen) {
            const pt = viewerCanvas.mapToItem(null, viewerCanvas.width / 2, viewerCanvas.height / 2)
            openViewerContextMenu(pt.x, pt.y, true)
        } else if (!win.inMap && !gridArea.isCompressedView && backend.focusedIndex >= 0) {
            const pt = gridTileAnchorScenePos(backend.focusedIndex)
            openGridContextMenu(backend.focusedIndex, pt.x, pt.y, true)
        }
    }

    // A grid tile's screen-reader name: what it is, its day, and whether it is a favorite or selected.
    function tileAccessibleName(data, selected) {
        const _lang = translator.language
        const kind = data.isVideo ? (data.durationText ? qsTr("Video, %1").arg(data.durationText) : qsTr("Video"))
                                  : (data.isLivePhoto ? qsTr("Live Photo") : qsTr("Photo"))
        let name = qsTr("%1, %2").arg(kind).arg(backend.rowModel.dayLabel(data.localDay))
        if (data.isFavorite)
            name = qsTr("%1, favorite").arg(name)
        if (selected)
            name = qsTr("%1, selected").arg(name)
        return name
    }

    function promptDeleteCurrent() {
        const ids = backend.deletableIds()
        if (ids.length === 0)
            return
        // Every delete asks first. Q41's delete-at-once for up to 20 photos waits for its Undo:
        // until a delete can be taken back in Chitra, none happens on one key press.
        const target = backend.deleteTarget
        deleteDialog.targetIds = ids
        deleteDialog.targetFilename = target.filename || ""
        deleteDialog.targetIsVideo = Boolean(target.isVideo)
        deleteDialog.open()
    }

    // What Favorite and Delete say for a selection: what they would do to how many, or why they can't.
    function selectionFavoriteText(target) {
        const _lang = translator.language
        if (target.tooMany)
            return qsTr("Select up to %Ln photos at a time", "", target.limit)
        if (target.count === 0)
            return qsTr("Add to favorites")
        return target.isFavorite ? qsTr("Remove %Ln photos from favorites", "", target.count)
                                 : qsTr("Add %Ln photos to favorites", "", target.count)
    }
    function selectionDeleteText(target) {
        const _lang = translator.language
        if (target.tooMany)
            return qsTr("Select up to %Ln photos at a time", "", target.limit)
        return target.count === 0 ? qsTr("Delete") : qsTr("Delete %Ln photos", "", target.count)
    }

    function buildContextMenuItems() {
        const _lang = translator.language
        const _selRev = backend.selectionRevision
        const infoText = backend.info.open ? qsTr("Hide Info") : qsTr("Get Info")

        if (photoContextMenu.contextKind === "grid") {
            if (photoContextMenu.multiCount > 1) {
                const favs = backend.favoriteTarget
                const dels = backend.deleteTarget
                return [
                    { id: "info", text: infoText, shortcut: "I" },
                    { separator: true },
                    {
                        id: "favorite",
                        visible: Boolean(favs.available),
                        enabled: Boolean(favs.enabled),
                        text: win.selectionFavoriteText(favs),
                        shortcut: "F"
                    },
                    { separator: true },
                    { id: "copy", text: qsTr("Copy %Ln photos", "", photoContextMenu.multiCount), shortcut: "Ctrl+C" },
                    { id: "export", text: qsTr("Export %Ln Originals…", "", photoContextMenu.multiCount), shortcut: "Ctrl+S" },
                    { separator: true },
                    { id: "clearSelection", text: qsTr("Clear Selection"), shortcut: "Esc" },
                    { separator: true },
                    {
                        id: "delete",
                        visible: Boolean(dels.available),
                        enabled: Boolean(dels.enabled),
                        destructive: true,
                        text: win.selectionDeleteText(dels),
                        shortcut: "Del"
                    }
                ]
            }
            const importItems = [
                { separator: true },
                { id: "import", visible: backend.canUpload, text: qsTr("Import…"), shortcut: "Ctrl+Shift+I" },
                { id: "importFolder", visible: backend.canUpload, text: qsTr("Import Folder…") },
                { id: "paste", visible: backend.canUpload, text: qsTr("Paste"), shortcut: "Ctrl+V" }
            ]
            if (photoContextMenu.targetCompositeKey.startsWith("upload|")) {
                // A file waiting to upload: nothing in iCloud to favorite, copy or export yet.
                const failedUpload = backend.uploads.tileStates[photoContextMenu.targetCompositeKey.slice(7)] === "failed"
                return [
                    { id: "open", text: qsTr("Open"), shortcut: "Enter" },
                    { id: "info", text: infoText, shortcut: "I" },
                    { separator: true },
                    { id: "retryUpload", visible: failedUpload, text: qsTr("Retry Upload") },
                    { id: "discardUpload", visible: failedUpload, destructive: true, text: qsTr("Discard Upload") }
                ].concat(importItems)
            }
            const fav = backend.favoriteTarget
            const del = backend.deleteTarget
            const selected = photoContextMenu.targetFlatIndex >= 0 && backend.isSelected(photoContextMenu.targetFlatIndex)
            return [
                { id: "open", text: qsTr("Open"), shortcut: "Enter" },
                { id: "info", text: infoText, shortcut: "I" },
                { separator: true },
                {
                    id: "favorite",
                    visible: Boolean(fav.available),
                    enabled: Boolean(fav.enabled),
                    text: fav.isFavorite ? qsTr("Remove from favorites") : qsTr("Add to favorites"),
                    shortcut: "F"
                },
                { separator: true },
                { id: "openWith", text: qsTr("Open with…"), shortcut: "Ctrl+O" },
                { id: "copy", text: qsTr("Copy"), shortcut: "Ctrl+C" },
                { id: "export", text: qsTr("Export Original…"), shortcut: "Ctrl+S" },
                { separator: true },
                { id: "select", text: selected ? qsTr("Deselect") : qsTr("Select"), shortcut: "X" },
                { separator: true },
                {
                    id: "delete",
                    visible: Boolean(del.available),
                    enabled: Boolean(del.enabled),
                    destructive: true,
                    text: qsTr("Delete…"),
                    shortcut: "Del"
                }
            ].concat(importItems)
        }

        if (photoContextMenu.contextKind === "viewer") {
            const fav = backend.favoriteTarget
            const del = backend.deleteTarget
            const viewerInfo = backend.info.details && backend.info.details.key === backend.viewerAsset.compositeKey
                               ? backend.info.details : ({})
            const hasLocation = viewerInfo.latitude !== undefined && viewerInfo.longitude !== undefined
            const playerReady = win.viewerIsVideo && Boolean(win.activeVideoPlayer) && !win.activeVideoPlayer.hasError
            return [
                { id: "info", text: infoText, shortcut: "I" },
                { id: "showOnMap", visible: hasLocation, text: qsTr("Show in Places") },
                { separator: true },
                {
                    id: "favorite",
                    visible: Boolean(fav.available),
                    enabled: Boolean(fav.enabled),
                    text: fav.isFavorite ? qsTr("Remove from favorites") : qsTr("Add to favorites"),
                    shortcut: "F"
                },
                {
                    id: "livePhoto",
                    visible: win.viewerIsLivePhoto,
                    text: backend.viewerLivePlaying ? qsTr("Stop Live Photo") : qsTr("Play Live Photo"),
                    shortcut: "Shift+Space"
                },
                {
                    id: "videoPlayPause",
                    visible: playerReady,
                    text: (win.activeVideoPlayer && win.activeVideoPlayer.playing) ? qsTr("Pause") : qsTr("Play"),
                    shortcut: "Space"
                },
                {
                    id: "videoMute",
                    visible: win.viewerIsVideo || win.viewerIsLivePhoto,
                    text: win.videoMuted ? qsTr("Unmute") : qsTr("Mute"),
                    shortcut: "M"
                },
                {
                    id: "zoomToggle",
                    visible: !win.viewerIsVideo,
                    text: viewerZoom.userZoomed ? qsTr("Zoom to Fit") : qsTr("Actual Size"),
                    shortcut: viewerZoom.userZoomed ? "0" : "1"
                },
                { separator: true },
                { id: "openWith", text: qsTr("Open with…"), shortcut: "Ctrl+O" },
                { id: "copy", text: qsTr("Copy"), shortcut: "Ctrl+C" },
                { id: "export", text: qsTr("Export Original…"), shortcut: "Ctrl+S" },
                { separator: true },
                {
                    id: "delete",
                    visible: Boolean(del.available),
                    enabled: Boolean(del.enabled),
                    destructive: true,
                    text: qsTr("Delete…"),
                    shortcut: "Del"
                }
            ]
        }

        return []
    }

    function handleContextMenuAction(actionId) {
        const gridSingle = photoContextMenu.contextKind === "grid" && photoContextMenu.multiCount <= 1
        const resolvedIdx = gridSingle ? win.resolveGridTargetIndex() : -1
        if (actionId === "open") {
            if (resolvedIdx >= 0)
                backend.openViewer(resolvedIdx)
        } else if (actionId === "info") {
            if (gridSingle && resolvedIdx >= 0)
                backend.setFocusedIndex(resolvedIdx)
            backend.info.toggle()
        } else if (actionId === "showOnMap") {
            const viewerInfo = backend.info.details && backend.info.details.key === backend.viewerAsset.compositeKey
                               ? backend.info.details : ({})
            if (viewerInfo.latitude !== undefined && viewerInfo.longitude !== undefined)
                backend.showOnMap(viewerInfo.latitude, viewerInfo.longitude)
        } else if (actionId === "favorite") {
            if (gridSingle) {
                if (resolvedIdx < 0)
                    return
                backend.setFocusedIndex(resolvedIdx)
            }
            backend.toggleFavorite()
        } else if (actionId === "livePhoto") {
            backend.toggleLivePhotoPlayback()
        } else if (actionId === "videoPlayPause") {
            if (win.activeVideoPlayer && !win.activeVideoPlayer.hasError)
                win.activeVideoPlayer.togglePlayPause()
        } else if (actionId === "videoMute") {
            win.setVideoMuted(!win.videoMuted)
        } else if (actionId === "zoomToggle") {
            if (viewerZoom.userZoomed)
                viewerZoom.zoomToFit()
            else
                viewerZoom.zoomActual()
        } else if (actionId === "openWith") {
            if (photoContextMenu.contextKind === "viewer")
                backend.openWith(-1)
            else if (resolvedIdx >= 0)
                backend.openWith(resolvedIdx)
        } else if (actionId === "copy") {
            if (gridSingle) {
                if (resolvedIdx >= 0)
                    backend.copyAssetToClipboard(resolvedIdx)
            } else {
                backend.copyAssetToClipboard(-1)
            }
        } else if (actionId === "export") {
            if (photoContextMenu.contextKind === "viewer") {
                backend.exportViewerAsset()
            } else if (gridSingle) {
                if (resolvedIdx < 0)
                    return
                backend.setFocusedIndex(resolvedIdx)
                backend.exportCurrentOrSelected()
            } else {
                backend.exportCurrentOrSelected()
            }
        } else if (actionId === "select") {
            if (resolvedIdx >= 0)
                backend.toggleSelected(resolvedIdx)
        } else if (actionId === "clearSelection") {
            backend.clearSelection()
        } else if (actionId === "import") {
            backend.uploads.importFiles(win.uploadAlbum())
        } else if (actionId === "importFolder") {
            backend.uploads.importFolder(win.uploadAlbum())
        } else if (actionId === "paste") {
            backend.uploads.paste(win.uploadAlbum())
        } else if (actionId === "retryUpload" || actionId === "discardUpload") {
            const uploadId = backend.uploads.uploadIdForAsset(photoContextMenu.targetCompositeKey.slice(7))
            if (uploadId > 0) {
                if (actionId === "retryUpload")
                    backend.uploads.retry([uploadId])
                else
                    backend.uploads.discard([uploadId])
            }
        } else if (actionId === "delete") {
            if (gridSingle) {
                if (resolvedIdx < 0)
                    return
                backend.setFocusedIndex(resolvedIdx)
                if (backend.deleteTarget.compositeKey !== photoContextMenu.targetCompositeKey)
                    return
            } else if (photoContextMenu.contextKind === "viewer") {
                if (!backend.viewerOpen || backend.viewerAsset.compositeKey !== photoContextMenu.targetCompositeKey)
                    return
            }
            win.promptDeleteCurrent()
        }
    }

    // Files and folders dropped anywhere on the window go to iCloud (F3.7). A drag that started
    // in Chitra (photos dragged out of the grid) has a source and is turned away, so a photo
    // dropped back never uploads twice.
    DropArea {
        id: uploadDrop
        objectName: "uploadDropArea"
        anchors.fill: parent
        z: 40
        property int itemCount: 0
        // The sidebar album under the pointer, if any: {albumId, title, kind}.
        property var sidebarTarget: null
        readonly property bool openAlbumShared: backend.activeView === "album"
                                                && backend.sharedAlbums.some(a => a.albumId === backend.activeAlbumId)
        function albumAt(x, y) {
            if (newAlbumDropRow.visible) {
                const p = newAlbumDropRow.mapFromItem(uploadDrop, x, y)
                if (p.x >= 0 && p.y >= 0 && p.x < newAlbumDropRow.width && p.y < newAlbumDropRow.height)
                    return { albumId: "", title: "", kind: "new", expanded: false }
            }
            for (const list of [userAlbumsListView, sharedAlbumsListView]) {
                if (!list.visible)
                    continue
                const p = list.mapFromItem(uploadDrop, x, y)
                if (p.x < 0 || p.y < 0 || p.x >= list.width || p.y >= list.height)
                    continue
                const row = list.itemAt(p.x, p.y + list.contentY)
                if (row)
                    return { albumId: row.modelData.albumId, title: row.modelData.title,
                             kind: list === sharedAlbumsListView ? "shared" : (row.modelData.kind || "album"),
                             expanded: !!row.modelData.expanded }
            }
            return null
        }
        function track(x, y) {
            const t = albumAt(x, y)
            const key = a => a ? a.kind + "/" + a.albumId : ""
            if (key(t) !== key(sidebarTarget))
                sidebarTarget = t
            // Hovering a closed folder opens it, so its albums can take the drop.
            if (sidebarTarget && sidebarTarget.kind === "folder" && !sidebarTarget.expanded)
                folderOpenTimer.restart()
            else
                folderOpenTimer.stop()
        }
        Timer {
            id: folderOpenTimer
            interval: 600
            onTriggered: {
                const t = uploadDrop.sidebarTarget
                if (uploadDrop.containsDrag && t && t.kind === "folder" && !t.expanded) {
                    backend.toggleAlbumFolder(t.albumId)
                    uploadDrop.sidebarTarget = null
                }
            }
        }
        // Files are always copied, never moved: the source keeps its originals. An image
        // dragged out of a web page (no file) is taken only to say why it can't be added.
        onEntered: drag => {
            const image = drag.formats.some(f => f.startsWith("image/"))
            if (drag.source || !(drag.supportedActions & Qt.CopyAction) || !(drag.hasUrls || image)) {
                drag.accepted = false
                return
            }
            itemCount = drag.hasUrls ? drag.urls.length : 1
            drag.accept(Qt.CopyAction)
            track(drag.x, drag.y)
        }
        onPositionChanged: drag => track(drag.x, drag.y)
        onExited: {
            sidebarTarget = null
            folderOpenTimer.stop()
        }
        onDropped: drop => {
            const target = sidebarTarget
            sidebarTarget = null
            folderOpenTimer.stop()
            if (drop.source || !(drop.supportedActions & Qt.CopyAction))
                return
            drop.accept(Qt.CopyAction)
            // A shared album or a folder says why it can't take the files, and nothing is sent.
            if (drop.hasUrls && target && target.kind === "new")
                backend.uploads.addUrlsToNewAlbum(drop.urls)
            else if (drop.hasUrls)
                backend.uploads.addUrls(drop.urls, target ? target.albumId : win.uploadAlbum())
            else
                backend.uploads.dropWithoutFiles()
        }
        Rectangle {
            objectName: "uploadDropHint"
            visible: uploadDrop.containsDrag
            anchors.fill: parent
            anchors.margins: 6
            color: "transparent"
            radius: theme.radius
            border.width: 2
            border.color: theme.accent
            Rectangle {
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.bottom: parent.bottom
                anchors.bottomMargin: 20
                width: dropHintLabel.implicitWidth + 28
                height: 40
                radius: Math.max(6, Math.min(12, theme.radius + 4))
                color: theme.accent
                Label {
                    id: dropHintLabel
                    objectName: "uploadDropHintLabel"
                    anchors.centerIn: parent
                    font.pixelSize: 13
                    font.bold: true
                    color: theme.accentForeground
                    textFormat: Text.PlainText
                    text: {
                        const t = uploadDrop.sidebarTarget
                        if (!backend.canUpload)
                            return qsTr("Adding to iCloud is unavailable")
                        if ((t && t.kind === "shared") || (!t && uploadDrop.openAlbumShared))
                            return qsTr("Shared albums can’t take photos from Chitra yet.")
                        if (t && t.kind === "folder")
                            return qsTr("Folders hold albums, not photos. Drop on an album inside it.")
                        if (t && t.kind === "new")
                            return qsTr("Drop to add %Ln items to a new album", "", uploadDrop.itemCount)
                        const album = t ? t.title : (win.uploadAlbum() !== "" ? backend.activeAlbumTitle : "")
                        if (album !== "" && !backend.canAlbums)
                            return qsTr("Adding to albums is unavailable")
                        return album !== "" ? qsTr("Drop to add %Ln items to “%1”", "", uploadDrop.itemCount).arg(album)
                                            : qsTr("Drop to add %Ln items to iCloud Photos", "", uploadDrop.itemCount)
                    }
                }
            }
        }
    }

    Item {
        anchors.fill: parent
        LayoutMirroring.enabled: win.rightToLeft
        LayoutMirroring.childrenInherit: true

        // Demo mode (#178): one slim line above everything, so it shows in the grid, the
        // viewer and Places alike, and pushes content down rather than covering photos.
        Rectangle {
            id: demoBanner
            objectName: "demoBanner"
            visible: backend.demoMode
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            height: demoBannerRow.implicitHeight + 8
            color: theme.colors.selection || theme.background
            Accessible.role: Accessible.StatusBar
            Accessible.name: qsTr("Sample library")

            RowLayout {
                id: demoBannerRow
                anchors.fill: parent
                anchors.topMargin: 4
                anchors.bottomMargin: 4
                anchors.leftMargin: 16
                anchors.rightMargin: 8
                spacing: 12

                Label {
                    Layout.fillWidth: true
                    elide: Text.ElideRight
                    font.pixelSize: 13
                    color: theme.foreground
                    text: qsTr("Sample library")
                }

                PrimaryButton {
                    id: demoSignInBtn
                    objectName: "demoSignInButton"
                    implicitHeight: 28
                    text: qsTr("Sign in to iCloud")
                    Accessible.description: qsTr("Closes the sample library and opens Chitra to sign in")
                    focusPolicy: Qt.StrongFocus
                    Keys.onReturnPressed: clicked()
                    Keys.onEnterPressed: clicked()
                    onClicked: backend.leaveSampleLibrary()
                }
            }
        }

        RowLayout {
            anchors.fill: parent
            anchors.topMargin: demoBanner.visible ? demoBanner.height : 0
            spacing: 0

            // Left collapsible sidebar: Library views + Sources.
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

                    SyncStatus {
                        id: syncHeaderControl
                        Layout.fillWidth: true
                        authMessage: win.authBannerText()
                        applicationMenuOpen: applicationMenu.opened
                        onApplicationMenuRequested: fromKeyboard => win.toggleApplicationMenu(fromKeyboard)
                        onAuthenticationRequested: win.openAuthentication()
                        onSignOutRequested: signOutDialog.ask(false)
                        onLibraryRemovalRequested: signOutDialog.ask(true)
                    }

                    // Scrollable sidebar navigation: Library, Places, My Albums, Shared Albums, Sources
                    Flickable {
                        id: sidebarScroll
                        objectName: "sidebarScroll"
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        clip: true
                        contentWidth: width
                        contentHeight: sidebarNavCol.implicitHeight
                        boundsBehavior: Flickable.StopAtBounds

                        WheelScroller {
                            id: sidebarWheelScroller
                            objectName: "sidebarWheelScroller"
                            flickable: sidebarScroll
                        }

                        ColumnLayout {
                            id: sidebarNavCol
                            width: sidebarScroll.width
                            spacing: 4

                            RowLayout {
                                Layout.fillWidth: true
                                Layout.topMargin: 4
                                spacing: 6

                                Label {
                                    text: qsTr("Library")
                                    font.pixelSize: 11
                                    font.bold: true
                                    color: theme.colors.muted || theme.foreground
                                }

                                // Both Libraries, Personal or Shared (Q40), for a catalog that has a Shared Library.
                                Loader {
                                    id: librarySwitcherLoader
                                    Layout.fillWidth: true
                                    active: backend.hasSharedLibrary
                                    visible: active
                                    sourceComponent: SidebarCombo {
                                        objectName: "librarySwitcher"
                                        optionPrefix: "library_"
                                        options: ["both", "personal", "shared"].map(key => ({ key, label: win.libraryName(key) }))
                                        currentKey: backend.library
                                        onChosen: key => backend.library = key
                                        Accessible.name: qsTr("Library to show")
                                    }
                                }
                            }

                            // All Photos item
                            Rectangle {
                                id: navAllItem
                                objectName: "navAll"
                                readonly property bool isActive: backend.activeView === "all" && backend.activeSourceId === ""
                                Layout.fillWidth: true
                                Layout.preferredHeight: 34
                                radius: Math.min(4, theme.radius)
                                color: isActive ? theme.colors.selection : "transparent"

                                Accessible.role: Accessible.Button
                                Accessible.name: qsTr("All Photos")
                                Accessible.onPressAction: backend.showSource("")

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
                                            const _lang = translator.language
                                            return backend.allCount.toLocaleString(Qt.locale(), 'f', 0)
                                        }
                                        font.pixelSize: 12
                                        color: navAllItem.isActive ? theme.foreground : (theme.colors.muted || theme.foreground)
                                    }
                                }
                                MouseArea {
                                    anchors.fill: parent
                                    onClicked: backend.showSource("")
                                }
                            }

                            // Favorites item
                            Rectangle {
                                id: navFavItem
                                objectName: "navFavorites"
                                readonly property bool isActive: backend.activeView === "favorites"
                                Layout.fillWidth: true
                                Layout.preferredHeight: 34
                                radius: Math.min(4, theme.radius)
                                color: isActive ? theme.colors.selection : "transparent"

                                Accessible.role: Accessible.Button
                                Accessible.name: qsTr("Favorites")
                                Accessible.onPressAction: backend.setView("favorites")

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
                                            const _lang = translator.language
                                            return backend.favoritesCount.toLocaleString(Qt.locale(), 'f', 0)
                                        }
                                        font.pixelSize: 12
                                        color: navFavItem.isActive ? theme.foreground : (theme.colors.muted || theme.foreground)
                                    }
                                }
                                MouseArea {
                                    anchors.fill: parent
                                    onClicked: backend.setView("favorites")
                                }
                            }

                            // Recently Added (Q28): photos added in the last 30 days, by capture date.
                            SidebarViewRow {
                                objectName: "navRecent"
                                view: "recent"
                                label: qsTr("Recently Added")
                                count: backend.recentCount
                            }

                            // Stays while it is open, so the last person leaving doesn't take the row away.
                            SidebarViewRow {
                                objectName: "navPeople"
                                view: "people"
                                label: qsTr("People")
                                count: backend.peopleCount
                                opening: backend.peopleOpening
                                visible: count > 0 || isActive
                            }

                            // Places (Map) item
                            Rectangle {
                                id: navMapItem
                                objectName: "navMap"
                                readonly property bool isActive: backend.activeView === "map"
                                Layout.fillWidth: true
                                Layout.preferredHeight: 34
                                radius: Math.min(4, theme.radius)
                                color: isActive ? theme.colors.selection : "transparent"

                                Accessible.role: Accessible.Button
                                Accessible.name: qsTr("Places")
                                Accessible.onPressAction: backend.openMap()

                                RowLayout {
                                    anchors.fill: parent
                                    anchors.leftMargin: 10
                                    anchors.rightMargin: 10
                                    Label {
                                        text: qsTr("Places")
                                        Layout.fillWidth: true
                                        elide: Text.ElideRight
                                    }
                                    Label {
                                        visible: backend.geoCount > 0
                                        text: {
                                            const _lang = translator.language
                                            return backend.geoCount.toLocaleString(Qt.locale(), 'f', 0)
                                        }
                                        font.pixelSize: 12
                                        color: navMapItem.isActive ? theme.foreground : (theme.colors.muted || theme.foreground)
                                    }
                                }
                                MouseArea {
                                    anchors.fill: parent
                                    onClicked: backend.openMap()
                                }
                            }

                            // Media Types (Q28): one row per kind the library has. Folded (Q46), only
                            // the open view's row shows, so the sidebar still says where you are.
                            SidebarFoldRow {
                                objectName: "mediaTypesHeading"
                                visible: count > 0
                                Layout.topMargin: 6
                                label: qsTr("Media Types")
                                open: backend.mediaTypesOpen
                                count: backend.mediaKindCounts.filter(n => n > 0).length
                                onToggled: backend.mediaTypesOpen = !backend.mediaTypesOpen
                            }

                            // A fixed model, so a count changing during sync keeps rows (and focus) alive;
                            // a kind the library doesn't have hides its row.
                            Repeater {
                                model: win.mediaTypes
                                delegate: SidebarViewRow {
                                    required property var modelData
                                    required property int index
                                    objectName: "mediaType_" + modelData.view
                                    view: modelData.view
                                    label: modelData.label
                                    glyph: modelData.glyph
                                    indent: 20
                                    count: backend.mediaKindCounts[index] || 0
                                    visible: count > 0 && (backend.mediaTypesOpen || isActive)
                                }
                            }

                            // Utilities (Q28): Edited and Recently Deleted (#24); Hidden and others join later.
                            SidebarFoldRow {
                                objectName: "utilitiesHeading"
                                // A row stays while it is open, so the last photo leaving doesn't take it away.
                                readonly property bool hasDeleted: backend.deletedCount > 0 || navRecentlyDeleted.isActive
                                visible: count > 0
                                label: qsTr("Utilities")
                                open: backend.utilitiesOpen
                                count: (backend.editedCount > 0 ? 1 : 0) + (hasDeleted ? 1 : 0)
                                onToggled: backend.utilitiesOpen = !backend.utilitiesOpen
                            }
                            SidebarViewRow {
                                id: navEdited
                                objectName: "navEdited"
                                view: "edited"
                                label: qsTr("Edited")
                                indent: 20
                                count: backend.editedCount
                                visible: count > 0 && (backend.utilitiesOpen || isActive)
                            }
                            SidebarViewRow {
                                id: navRecentlyDeleted
                                objectName: "navRecentlyDeleted"
                                view: "deleted"
                                label: qsTr("Recently Deleted")
                                indent: 20
                                count: backend.deletedCount
                                visible: isActive || (count > 0 && backend.utilitiesOpen)
                            }

                            // My Albums section (iCloud user albums & nested folders)
                            RowLayout {
                                id: myAlbumsHeadingRow
                                visible: backend.userAlbums.length > 0 || newAlbumDropRow.visible
                                Layout.fillWidth: true
                                Layout.topMargin: 6
                                spacing: 6

                                Label {
                                    objectName: "myAlbumsHeading"
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: implicitWidth
                                    text: qsTr("My Albums")
                                    font.pixelSize: 11
                                    font.bold: true
                                    color: theme.colors.muted || theme.foreground
                                }

                                // The order of My Albums and Shared Albums, on whichever heading comes
                                // first (Q46).
                                SidebarCombo {
                                    id: albumSortCombo
                                    objectName: "albumSortCombo"
                                    parent: backend.userAlbums.length > 0 ? myAlbumsHeadingRow : sharedAlbumsHeadingRow
                                    compact: true
                                    Layout.maximumWidth: naturalWidth
                                    Layout.preferredWidth: naturalWidth
                                    implicitHeight: 22
                                    optionPrefix: "albumSortOption_"
                                    options: {
                                        const _lang = translator.language
                                        return [
                                            { key: "recent", label: qsTr("Last Updated") },
                                            { key: "count", label: qsTr("Most Photos") },
                                            { key: "name_asc", label: qsTr("Name (A–Z)") },
                                            { key: "name_desc", label: qsTr("Name (Z–A)") },
                                            { key: "custom", label: qsTr("Apple Order") }
                                        ]
                                    }
                                    currentKey: backend.albumSortOrder
                                    onChosen: key => backend.setAlbumSortOrder(key)
                                    Accessible.name: qsTr("Sort albums")
                                }
                            }

                            ListView {
                                id: userAlbumsListView
                                objectName: "userAlbumsList"
                                visible: backend.userAlbums.length > 0
                                interactive: false
                                Layout.fillWidth: true
                                Layout.preferredHeight: contentHeight
                                spacing: 2
                                model: backend.userAlbums
                                delegate: Rectangle {
                                    id: userAlbumDelegate
                                    required property var modelData
                                    required property int index
                                    objectName: "userAlbum_" + index
                                    readonly property bool isFolder: modelData.kind === "folder"
                                    readonly property bool isActiveAlbum: backend.activeView === "album"
                                                                          && backend.activeAlbumId === modelData.albumId
                                    readonly property bool isDropTarget: !isFolder && uploadDrop.containsDrag && uploadDrop.sidebarTarget !== null
                                                                         && uploadDrop.sidebarTarget.albumId === modelData.albumId
                                    readonly property string coverKey: modelData.coverKey || ""
                                    property int thumbRetryRev: 0
                                    onCoverKeyChanged: thumbRetryRev = 0
                                    width: ListView.view ? ListView.view.width : 0
                                    height: 34
                                    radius: Math.min(4, theme.radius)
                                    color: isActiveAlbum ? theme.colors.selection : "transparent"
                                    border.width: isDropTarget ? 2 : 0
                                    border.color: theme.accent

                                    Accessible.role: Accessible.Button
                                    Accessible.name: modelData.title

                                    Connections {
                                        target: backend
                                        enabled: !userAlbumDelegate.isFolder && userAlbumDelegate.coverKey !== ""
                                        function onAssetThumbReady(key) {
                                            if (userAlbumDelegate.coverKey === key)
                                                userAlbumDelegate.thumbRetryRev += 1
                                        }
                                    }

                                    RowLayout {
                                        anchors.fill: parent
                                        anchors.leftMargin: 10 + Math.min(4, Number(userAlbumDelegate.modelData.depth || 0)) * 12
                                        anchors.rightMargin: 8
                                        spacing: 7

                                        // Folder disclosure indicator or album cover thumbnail
                                        Label {
                                            visible: userAlbumDelegate.isFolder
                                            Layout.preferredWidth: 16
                                            horizontalAlignment: Text.AlignHCenter
                                            text: userAlbumDelegate.modelData.expanded ? "▾" : "▸"
                                            font.pixelSize: 11
                                            color: theme.colors.muted || theme.foreground
                                        }

                                        Rectangle {
                                            visible: !userAlbumDelegate.isFolder
                                            Layout.preferredWidth: 22
                                            Layout.preferredHeight: 22
                                            radius: Math.min(4, theme.radius)
                                            clip: true
                                            color: userAlbumDelegate.isActiveAlbum
                                                   ? (theme.colors.lighter_background || theme.background)
                                                   : theme.colors.selection

                                            Image {
                                                id: userCoverImg
                                                anchors.fill: parent
                                                asynchronous: true
                                                cache: false
                                                fillMode: Image.PreserveAspectCrop
                                                source: userAlbumDelegate.modelData.coverUrl
                                                        ? (userAlbumDelegate.modelData.coverUrl
                                                           + (userAlbumDelegate.thumbRetryRev > 0
                                                              ? "?v=" + userAlbumDelegate.thumbRetryRev : ""))
                                                        : ""
                                                sourceSize: Qt.size(
                                                    Math.ceil(22 * Screen.devicePixelRatio),
                                                    Math.ceil(22 * Screen.devicePixelRatio)
                                                )
                                            }
                                        }

                                        Label {
                                            textFormat: Text.PlainText
                                            text: userAlbumDelegate.modelData.title
                                            Layout.fillWidth: true
                                            font.bold: userAlbumDelegate.isFolder
                                            elide: Text.ElideRight
                                        }

                                        Label {
                                            visible: !userAlbumDelegate.isFolder
                                            text: {
                                                const _lang = translator.language
                                                return Number(userAlbumDelegate.modelData.itemCount || 0).toLocaleString(Qt.locale(), 'f', 0)
                                            }
                                            font.pixelSize: 11
                                            color: userAlbumDelegate.isActiveAlbum ? theme.foreground : (theme.colors.muted || theme.foreground)
                                        }
                                    }

                                    MouseArea {
                                        anchors.fill: parent
                                        acceptedButtons: Qt.LeftButton | Qt.RightButton
                                        onClicked: mouse => {
                                            if (mouse.button === Qt.RightButton) {
                                                if (!userAlbumDelegate.isFolder && backend.canUpload && backend.canAlbums) {
                                                    const p = mapToItem(null, mouse.x, mouse.y)
                                                    albumContextMenu.albumId = userAlbumDelegate.modelData.albumId
                                                    albumContextMenu.openAt(p.x, p.y, false, null)
                                                }
                                            } else if (userAlbumDelegate.isFolder) {
                                                backend.toggleAlbumFolder(userAlbumDelegate.modelData.albumId)
                                            } else {
                                                backend.openAlbum(userAlbumDelegate.modelData.sourceId, userAlbumDelegate.modelData.albumId)
                                            }
                                        }
                                    }
                                }
                            }

                            // Only while files are dragged over the window: a drop here makes an album
                            // for them, after asking for its name (Q29, #237).
                            Rectangle {
                                id: newAlbumDropRow
                                objectName: "newAlbumDropRow"
                                visible: uploadDrop.containsDrag && backend.canAlbums
                                readonly property bool isDropTarget: uploadDrop.sidebarTarget !== null
                                                                     && uploadDrop.sidebarTarget.kind === "new"
                                Layout.fillWidth: true
                                Layout.preferredHeight: 34
                                radius: Math.min(4, theme.radius)
                                color: "transparent"
                                border.width: isDropTarget ? 2 : 1
                                border.color: isDropTarget ? theme.accent : (theme.colors.selection || theme.foreground)
                                Accessible.role: Accessible.StaticText
                                Accessible.name: qsTr("New Album")
                                RowLayout {
                                    anchors.fill: parent
                                    anchors.leftMargin: 10
                                    anchors.rightMargin: 8
                                    spacing: 7
                                    LayoutMirroring.enabled: win.rightToLeft
                                    LayoutMirroring.childrenInherit: true
                                    Label {
                                        Layout.preferredWidth: 22
                                        horizontalAlignment: Text.AlignHCenter
                                        text: "+"
                                        font.pixelSize: 16
                                        color: newAlbumDropRow.isDropTarget ? theme.accent : (theme.colors.muted || theme.foreground)
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        text: qsTr("New Album")
                                        elide: Text.ElideRight
                                        font.pixelSize: 13
                                        color: theme.foreground
                                    }
                                }
                            }

                            // Shared Albums section (iCloud Shared Albums)
                            RowLayout {
                                id: sharedAlbumsHeadingRow
                                visible: backend.sharedAlbums.length > 0
                                Layout.fillWidth: true
                                Layout.topMargin: 10
                                spacing: 6

                                Label {
                                    objectName: "sharedAlbumsHeading"
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: implicitWidth
                                    text: qsTr("Shared Albums")
                                    font.pixelSize: 11
                                    font.bold: true
                                    color: theme.colors.muted || theme.foreground
                                }
                            }

                            ListView {
                                id: sharedAlbumsListView
                                objectName: "sharedAlbumsList"
                                visible: backend.sharedAlbums.length > 0
                                interactive: false
                                Layout.fillWidth: true
                                Layout.preferredHeight: contentHeight
                                spacing: 2
                                model: backend.sharedAlbums
                                delegate: Rectangle {
                                    id: sharedAlbumDelegate
                                    required property var modelData
                                    required property int index
                                    objectName: "sharedAlbum_" + index
                                    readonly property bool isActiveAlbum: backend.activeView === "album"
                                                                          && backend.activeAlbumId === modelData.albumId
                                    readonly property string coverKey: modelData.coverKey || ""
                                    property int thumbRetryRev: 0
                                    onCoverKeyChanged: thumbRetryRev = 0
                                    width: ListView.view ? ListView.view.width : 0
                                    height: 34
                                    radius: Math.min(4, theme.radius)
                                    color: isActiveAlbum ? theme.colors.selection : "transparent"

                                    Accessible.role: Accessible.Button
                                    Accessible.name: modelData.title

                                    Connections {
                                        target: backend
                                        enabled: sharedAlbumDelegate.coverKey !== ""
                                        function onAssetThumbReady(key) {
                                            if (sharedAlbumDelegate.coverKey === key)
                                                sharedAlbumDelegate.thumbRetryRev += 1
                                        }
                                    }

                                    RowLayout {
                                        anchors.fill: parent
                                        anchors.leftMargin: 10
                                        anchors.rightMargin: 8
                                        spacing: 7

                                        Rectangle {
                                            Layout.preferredWidth: 22
                                            Layout.preferredHeight: 22
                                            radius: Math.min(4, theme.radius)
                                            clip: true
                                            color: sharedAlbumDelegate.isActiveAlbum
                                                   ? (theme.colors.lighter_background || theme.background)
                                                   : theme.colors.selection

                                            Image {
                                                id: sharedCoverImg
                                                anchors.fill: parent
                                                asynchronous: true
                                                cache: false
                                                fillMode: Image.PreserveAspectCrop
                                                source: sharedAlbumDelegate.modelData.coverUrl
                                                        ? (sharedAlbumDelegate.modelData.coverUrl
                                                           + (sharedAlbumDelegate.thumbRetryRev > 0
                                                              ? "?v=" + sharedAlbumDelegate.thumbRetryRev : ""))
                                                        : ""
                                                sourceSize: Qt.size(
                                                    Math.ceil(22 * Screen.devicePixelRatio),
                                                    Math.ceil(22 * Screen.devicePixelRatio)
                                                )
                                            }
                                        }

                                        Label {
                                            textFormat: Text.PlainText
                                            text: sharedAlbumDelegate.modelData.title
                                            Layout.fillWidth: true
                                            elide: Text.ElideRight
                                        }

                                        Label {
                                            text: {
                                                const _lang = translator.language
                                                return Number(sharedAlbumDelegate.modelData.itemCount || 0).toLocaleString(Qt.locale(), 'f', 0)
                                            }
                                            font.pixelSize: 11
                                            color: sharedAlbumDelegate.isActiveAlbum ? theme.foreground : (theme.colors.muted || theme.foreground)
                                        }
                                    }

                                    MouseArea {
                                        anchors.fill: parent
                                        onClicked: backend.openAlbum(sharedAlbumDelegate.modelData.sourceId, sharedAlbumDelegate.modelData.albumId)
                                    }
                                }
                            }

                            // Nothing to choose between while iCloud is the only source.
                            Label {
                                objectName: "sourcesHeading"
                                visible: backend.sources.length > 1
                                Layout.topMargin: 10
                                text: qsTr("Sources")
                                font.pixelSize: 11
                                font.bold: true
                                color: theme.colors.muted || theme.foreground
                            }

                            ListView {
                                objectName: "sourcesList"
                                visible: backend.sources.length > 1
                                interactive: false
                                Layout.fillWidth: true
                                Layout.preferredHeight: contentHeight
                                spacing: 2
                                model: backend.sources
                                delegate: Rectangle {
                                    id: sourceDelegate
                                    required property var modelData
                                    readonly property bool isActiveSource: backend.activeSourceId === modelData.sourceId
                                    width: ListView.view ? ListView.view.width : 0
                                    height: 34
                                    radius: Math.min(4, theme.radius)
                                    color: isActiveSource ? theme.colors.selection : "transparent"

                                    Accessible.role: Accessible.Button
                                    Accessible.name: String(sourceDelegate.modelData.label || "")
                                    Accessible.onPressAction: backend.showSource(sourceDelegate.modelData.sourceId)

                                    MouseArea {
                                        anchors.fill: parent
                                        onClicked: backend.showSource(sourceDelegate.modelData.sourceId)
                                    }

                                    RowLayout {
                                        anchors.fill: parent
                                        anchors.leftMargin: 10
                                        anchors.rightMargin: 8
                                        spacing: 6

                                        Label {
                                            textFormat: Text.PlainText
                                            text: sourceDelegate.modelData.label
                                            Layout.fillWidth: true
                                            elide: Text.ElideRight
                                        }
                                        Label {
                                            text: {
                                                const _lang = translator.language
                                                return Number(sourceDelegate.modelData.itemCount).toLocaleString(Qt.locale(), 'f', 0)
                                            }
                                            font.pixelSize: 12
                                            color: sourceDelegate.isActiveSource ? theme.foreground : (theme.colors.muted || theme.foreground)
                                        }
                                    }
                                }
                            }
                        }
                    }

                    PrimaryButton {
                        id: icloudSignInBtn
                        objectName: "sidebarSignInButton"
                        Layout.fillWidth: true
                        visible: win.signInAvailable
                        text: backend.authState === "needs_2fa" ? qsTr("Enter 2FA Code") : qsTr("Sign in to iCloud")
                        onClicked: win.openAuthentication()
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

            // Right side: StackLayout switching between Grid (0), Full-Window Viewer (1), and Places Map (2).
            StackLayout {
                Layout.fillWidth: true
                Layout.fillHeight: true
                currentIndex: win.removingLibrary ? 0 : backend.viewerOpen ? 1 : (backend.activeView === "map" ? 2 : 0)

                // Page 0: Chronological Photo Grid + Toolbar + Scrubber
                Item {
                    id: gridPage
                    readonly property bool wideToolbar: width >= 760
                    // It keeps its place where it has nothing to offer or makes way for the search
                    // field or a selection, so that the photos never move for it.
                    readonly property bool showsGranularity: backend.totalCount > 0 || win.inSearch || win.inPeople
                    readonly property bool offersGranularity: backend.totalCount > 0 && !win.searchInUse && !win.selecting

                    Component {
                        id: granularityControlComponent

                        Rectangle {
                            id: granControl
                            objectName: "granularitySwitcher"
                            implicitHeight: 30
                            implicitWidth: granRow.implicitWidth + 6
                            radius: Math.min(7, theme.radius + 2)
                            color: theme.colors.lighter_background || theme.background
                            border.width: 1
                            border.color: theme.colors.selection || theme.background

                            RowLayout {
                                id: granRow
                                anchors.fill: parent
                                anchors.margins: 3
                                spacing: 2

                                Repeater {
                                    model: [
                                        { id: "years",  label: qsTr("Years") },
                                        { id: "months", label: qsTr("Months") },
                                        { id: "days",   label: qsTr("Days") },
                                        { id: "all",    label: qsTr("All Photos") }
                                    ]
                                    delegate: Rectangle {
                                        id: granSeg
                                        required property var modelData
                                        readonly property bool isActive: backend.gridGranularity === modelData.id
                                        objectName: "granularity_" + modelData.id
                                        Layout.fillHeight: true
                                        implicitWidth: granLbl.implicitWidth + 16
                                        radius: Math.min(5, theme.radius)
                                        color: isActive
                                               ? theme.colors.selection
                                               : (granMouse.containsMouse ? Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.08) : "transparent")

                                        Accessible.role: Accessible.Button
                                        Accessible.name: {
                                            const _lang = translator.language
                                            return granSeg.modelData.label
                                        }

                                        Label {
                                            id: granLbl
                                            anchors.centerIn: parent
                                            text: {
                                                const _lang = translator.language
                                                return granSeg.modelData.label
                                            }
                                            font.pixelSize: 12
                                            font.bold: granSeg.isActive
                                            color: granSeg.isActive ? theme.foreground : (theme.colors.muted || theme.foreground)
                                        }

                                        MouseArea {
                                            id: granMouse
                                            anchors.fill: parent
                                            hoverEnabled: true
                                            onClicked: {
                                                const targetYear = gridArea.activeYear
                                                const targetMonth = gridArea.activeMonth
                                                backend.gridGranularity = granSeg.modelData.id
                                                if (granSeg.modelData.id === "years" || granSeg.modelData.id === "months") {
                                                    if (targetYear > 0) {
                                                        Qt.callLater(() => {
                                                            if (win.activeCompressedView) {
                                                                if (granSeg.modelData.id === "months" && targetMonth > 0)
                                                                    win.activeCompressedView.scrollToYearMonth(targetYear, targetMonth)
                                                                else
                                                                    win.activeCompressedView.scrollToYear(targetYear)
                                                            }
                                                        })
                                                    }
                                                } else if (targetYear > 0 && targetMonth > 0) {
                                                    Qt.callLater(() => gridArea.jumpGridToYearMonth(targetYear, targetMonth, ""))
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }

                    ColumnLayout {
                        anchors.fill: parent
                        spacing: 0

                        // The bar: what is shown and how to look for more, or the selection and what to do with it.
                        Rectangle {
                            objectName: "gridBar"
                            Layout.fillWidth: true
                            Layout.preferredHeight: 48
                            // Of the accent, as a theme's selection color can be its background.
                            color: win.selecting ? Qt.tint(theme.background, Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, 0.14))
                                                 : theme.background

                            RowLayout {
                                id: barRow
                                // Where there is little room, what is typed needs it more than the count.
                                readonly property bool typingInNarrow: win.searchFocused && !gridPage.wideToolbar
                                anchors.fill: parent
                                anchors.leftMargin: 16 + win.sidebarButtonInset
                                anchors.rightMargin: 16
                                spacing: 10

                                IconButton {
                                    objectName: "selectionClearButton"
                                    visible: win.selecting
                                    glyph: win.glyphClose
                                    tip: qsTr("Clear Selection")
                                    onClicked: backend.clearSelection()
                                }

                                Label {
                                    objectName: "selectionCountLabel"
                                    visible: win.selecting
                                    Layout.fillWidth: true
                                    horizontalAlignment: Text.AlignLeft
                                    elide: Text.ElideRight
                                    text: {
                                        const _lang = translator.language
                                        return qsTr("%Ln selected", "", backend.selectedCount)
                                    }
                                    color: theme.accent
                                    font.bold: true
                                }

                                // A long album title gives way in a narrow window, and any title to typing in a tiny one.
                                Label {
                                    objectName: "viewHeading"
                                    visible: !win.selecting && !(win.searchFocused && gridPage.width < 480)
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: Math.min(160, Math.ceil(implicitWidth))
                                    Layout.maximumWidth: Math.ceil(implicitWidth)
                                    textFormat: Text.PlainText
                                    text: backend.activeView === "album"
                                          ? backend.activeAlbumTitle
                                          : (win.viewTitle(backend.activeView) || qsTr("All Photos"))
                                    font.pixelSize: 16
                                    font.bold: true
                                    elide: Text.ElideRight
                                }

                                Label {
                                    id: photoCountLabel
                                    objectName: "photoCountLabel"
                                    visible: !win.selecting && !barRow.typingInNarrow && !win.inPeople
                                             && (!win.inSearch || (backend.search.problem === "" && !backend.search.outdated))
                                    text: {
                                        const _lang = translator.language
                                        // Every photo matches a description somewhat: say that these are the best.
                                        return win.inSearch && backend.search.capped
                                            ? qsTr("Best %Ln matches", "", backend.totalCount)
                                            : qsTr("%Ln photos", "", backend.totalCount)
                                    }
                                    font.pixelSize: 13
                                    color: theme.colors.muted || theme.foreground
                                }

                                // Never let one library pass for all the photos there are.
                                Label {
                                    objectName: "viewLibraryLabel"
                                    visible: !win.selecting && !barRow.typingInNarrow && win.viewLibrary !== "both"
                                    text: win.libraryName(win.viewLibrary)
                                    font.pixelSize: 13
                                    color: theme.colors.muted || theme.foreground
                                }

                                Button {
                                    id: newPhotosBadge
                                    objectName: "newPhotosBadge"
                                    visible: backend.newPhotoCount > 0 && !win.selecting && !win.searchInUse
                                    // Hidden items keep the focus, and with it Return and Space.
                                    onVisibleChanged: if (!visible && activeFocus) win.focusVisibleContent()
                                    focusPolicy: Qt.TabFocus
                                    Layout.preferredHeight: 22
                                    Layout.preferredWidth: newBadgeLabel.implicitWidth + 14
                                    topPadding: 0
                                    bottomPadding: 0
                                    leftPadding: 0
                                    rightPadding: 0
                                    topInset: 0
                                    bottomInset: 0
                                    text: {
                                        const _lang = translator.language
                                        return qsTr("%Ln new", "", backend.newPhotoCount)
                                    }
                                    Accessible.name: text
                                    Accessible.description: qsTr("Show newest photos")
                                    Keys.onReturnPressed: clicked()
                                    Keys.onEnterPressed: clicked()
                                    onClicked: win.showNewestPhotos()
                                    background: Rectangle {
                                        radius: Math.min(4, theme.radius)
                                        color: theme.accent
                                        opacity: newPhotosBadge.down ? 0.85 : (newPhotosBadge.hovered ? 0.92 : 1.0)
                                        border.width: newPhotosBadge.activeFocus ? 2 : 0
                                        border.color: theme.foreground
                                    }
                                    contentItem: Label {
                                        id: newBadgeLabel
                                        text: newPhotosBadge.text
                                        font.pixelSize: 11
                                        font.bold: true
                                        color: theme.accentForeground
                                        horizontalAlignment: Text.AlignHCenter
                                        verticalAlignment: Text.AlignVCenter
                                    }
                                }

                                Item { visible: !win.selecting && !win.searchInUse; Layout.fillWidth: true }

                                // Wide-layout Apple Photos-style granularity control (Years / Months / Days / All Photos)
                                Loader {
                                    active: gridPage.wideToolbar && gridPage.showsGranularity
                                    visible: active && gridPage.offersGranularity
                                    sourceComponent: granularityControlComponent
                                }

                                Item {
                                    visible: gridPage.wideToolbar && gridPage.offersGranularity
                                    Layout.fillWidth: true
                                }

                                // The search field (#465). At rest its place in the bar shrinks with the window,
                                // down to the icon; in use it takes all the room between the title and the buttons.
                                Rectangle {
                                    id: searchBox
                                    objectName: "searchBox"
                                    readonly property bool compact: width < 90
                                    visible: !win.selecting
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 34
                                    Layout.preferredWidth: 240
                                    Layout.maximumWidth: win.searchInUse ? Number.POSITIVE_INFINITY : 240
                                    Layout.preferredHeight: 34
                                    radius: Math.min(6, theme.radius)
                                    color: theme.background
                                    border.width: 1
                                    border.color: win.searchFocused || (win.inSearch && searchBox.compact) ? theme.accent
                                                  : searchArea.containsMouse ? (theme.colors.muted || theme.foreground)
                                                                             : theme.colors.selection
                                    clip: true
                                    Accessible.role: Accessible.Button
                                    Accessible.name: qsTr("Search photos")
                                    // The field speaks for itself where there is room for it.
                                    Accessible.ignored: Boolean(win.searchField) && searchFieldLoader.visible
                                    Accessible.onPressAction: win.focusSearch()

                                    MouseArea {
                                        id: searchArea
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        cursorShape: Qt.IBeamCursor
                                        onClicked: win.focusSearch()
                                        Accessible.ignored: true
                                    }

                                    // A magnifying glass; it breathes while a search runs.
                                    Item {
                                        id: searchIcon
                                        objectName: "searchIcon"
                                        readonly property bool running: backend.peopleOpening || Boolean(win.searchField && win.searchField.search.running)
                                        readonly property color tint: running ? theme.accent : (theme.colors.muted || theme.foreground)
                                        width: 14
                                        height: 14
                                        anchors.verticalCenter: parent.verticalCenter
                                        anchors.left: parent.left
                                        anchors.leftMargin: 10

                                        Rectangle {
                                            width: 10
                                            height: 10
                                            radius: 5
                                            color: "transparent"
                                            border.width: 1.5
                                            border.color: searchIcon.tint
                                        }
                                        Rectangle {
                                            x: 7.5
                                            y: 10
                                            width: 6
                                            height: 1.5
                                            radius: 0.75
                                            rotation: 45
                                            color: searchIcon.tint
                                        }
                                        SequentialAnimation on opacity {
                                            running: searchIcon.running
                                            loops: Animation.Infinite
                                            onStopped: searchIcon.opacity = 1
                                            NumberAnimation { to: 0.3; duration: 500; easing.type: Easing.InOutQuad }
                                            NumberAnimation { to: 1; duration: 500; easing.type: Easing.InOutQuad }
                                        }
                                    }

                                    Label {
                                        objectName: "searchHint"
                                        visible: !searchFieldLoader.active && !searchBox.compact
                                        anchors.left: searchIcon.right
                                        anchors.leftMargin: 8
                                        anchors.right: parent.right
                                        anchors.rightMargin: 8
                                        anchors.verticalCenter: parent.verticalCenter
                                        text: win.searchPlaceholder
                                        font.pixelSize: 13
                                        color: theme.colors.muted || theme.foreground
                                        elide: Text.ElideRight
                                        Accessible.ignored: true
                                    }

                                    Loader {
                                        id: searchFieldLoader
                                        objectName: "searchFieldLoader"
                                        property bool used: false
                                        active: used || win.inSearch || win.inPeople
                                        visible: !searchBox.compact || win.searchFocused
                                        anchors.fill: parent
                                        anchors.leftMargin: 32
                                        anchors.rightMargin: 8
                                        sourceComponent: PhotoSearchField {
                                            backendRef: backend
                                            themeObj: theme
                                            languageKey: translator.language
                                            placeholder: win.searchPlaceholder
                                            // The photos take the keyboard, unless there are none or
                                            // the user is typing the next search already.
                                            onDeparted: Qt.callLater(win.takeKeyboardFromSearch)
                                            onAnswered: {
                                                if (backend.totalCount > 0 && activeFocus && !edited)
                                                    win.focusVisibleContent()
                                                const state = searchStateLoader.item as SearchState
                                                searchBox.Accessible.announce(state ? state.heading : photoCountLabel.text,
                                                                              Accessible.Polite)
                                            }
                                        }
                                    }
                                }

                                // What to do with the selection, in the viewer's order.
                                IconButton {
                                    id: selectionFavoriteButton
                                    objectName: "selectionFavoriteButton"
                                    readonly property var target: backend.favoriteTarget
                                    visible: win.selecting && Boolean(target.available)
                                    enabled: Boolean(target.enabled)
                                    opacity: target.count > 0 ? 1 : 0.5 // no blink while a change is on its way to iCloud
                                    tintChecked: false // the filled heart says it
                                    checked: Boolean(target.isFavorite)
                                    contentItem: Item {
                                        HeartIcon {
                                            anchors.centerIn: parent
                                            filled: selectionFavoriteButton.checked
                                        }
                                    }
                                    tip: win.selectionFavoriteText(target)
                                    Accessible.checkable: true
                                    Accessible.checked: checked
                                    ToolTip.text: tip + " (F)"
                                    ToolTip.visible: selectionFavoriteHover.hovered
                                    HoverHandler { id: selectionFavoriteHover }
                                    onClicked: backend.toggleFavorite()
                                }

                                IconButton {
                                    objectName: "selectionCopyButton"
                                    visible: win.selecting
                                    glyph: win.glyphCopy
                                    tip: {
                                        const _lang = translator.language
                                        return qsTr("Copy %Ln photos", "", backend.selectedCount)
                                    }
                                    ToolTip.text: tip + " (Ctrl+C)"
                                    onClicked: backend.copyAssetToClipboard(-1)
                                }

                                IconButton {
                                    objectName: "exportButton"
                                    visible: win.selecting
                                    enabled: backend.totalCount > 0
                                    glyph: win.glyphExport
                                    tip: {
                                        const _lang = translator.language
                                        return qsTr("Export %Ln Originals…", "", backend.selectedCount)
                                    }
                                    ToolTip.text: tip + " (Ctrl+S)"
                                    onClicked: backend.exportCurrentOrSelected()
                                }

                                IconButton {
                                    objectName: "selectionDeleteButton"
                                    readonly property var target: backend.deleteTarget
                                    visible: win.selecting && Boolean(target.available)
                                    enabled: Boolean(target.enabled)
                                    opacity: target.count > 0 ? 1 : 0.5 // no blink while a change is on its way to iCloud
                                    glyph: win.glyphTrash
                                    tip: win.selectionDeleteText(target)
                                    ToolTip.text: tip + " (Del)"
                                    ToolTip.visible: selectionDeleteHover.hovered
                                    HoverHandler { id: selectionDeleteHover }
                                    onClicked: win.promptDeleteCurrent()
                                }

                                IconButton {
                                    objectName: "gridInfoButton"
                                    visible: backend.totalCount > 0 || win.inSearch || win.inPeople
                                    enabled: backend.totalCount > 0
                                    glyph: win.glyphInfo
                                    tip: backend.info.open ? qsTr("Hide Info") : qsTr("Get Info")
                                    checked: backend.info.open
                                    onClicked: backend.info.toggle()
                                }

                                IconButton {
                                    objectName: "importButton"
                                    visible: backend.canUpload && !win.selecting
                                    glyph: win.glyphPlus
                                    tip: qsTr("Add photos and videos to iCloud (Ctrl+Shift+I)")
                                    Accessible.name: qsTr("Import…")
                                    Accessible.description: qsTr("Add photos and videos from this computer to iCloud")
                                    onClicked: backend.uploads.importFiles(win.uploadAlbum())
                                }
                            }

                            // Thin, non-animating sync progress bar at the bottom of the top toolbar (zero 60fps CPU redraws)
                            Rectangle {
                                objectName: "syncProgressBar"
                                visible: backend.syncBusy
                                anchors.left: parent.left
                                anchors.right: parent.right
                                anchors.bottom: parent.bottom
                                height: 2
                                color: theme.colors.selection || theme.background

                                Rectangle {
                                    anchors.left: parent.left
                                    anchors.top: parent.top
                                    anchors.bottom: parent.bottom
                                    color: theme.accent
                                    width: backend.syncTotal > 0
                                           ? Math.round(parent.width * Math.max(0.02, Math.min(1.0, backend.syncSynced / backend.syncTotal)))
                                           : Math.round(parent.width * 0.25)
                                }
                            }
                        }

                        // Compact sub-bar for narrow windows so granularity buttons never overlap or clip
                        Rectangle {
                            visible: !gridPage.wideToolbar && gridPage.showsGranularity
                            Layout.fillWidth: true
                            Layout.preferredHeight: 38
                            color: theme.background

                            Loader {
                                anchors.centerIn: parent
                                active: !gridPage.wideToolbar && gridPage.showsGranularity
                                visible: active && gridPage.offersGranularity
                                sourceComponent: granularityControlComponent
                            }
                        }

                        // Auth status banner (stays cleanly at the top of Grid)
                        Rectangle {
                            objectName: "banner"
                            visible: !win.sidebarOpen && win.authBannerText() !== ""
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
                                    color: theme.foreground
                                    text: win.authBannerText()
                                }

                                PrimaryButton {
                                    id: bannerActionBtn
                                    objectName: "bannerActionButton"
                                    visible: backend.authState === "needs_login"
                                             || backend.authState === "session_expired"
                                             || backend.authState === "needs_2fa"
                                             || backend.authState === "adp_blocked"
                                    text: backend.authState === "adp_blocked"
                                          ? qsTr("Retry")
                                          : (backend.authState === "needs_2fa" ? qsTr("Enter Code") : qsTr("Sign In"))
                                    focusPolicy: Qt.StrongFocus
                                    Keys.onReturnPressed: clicked()
                                    Keys.onEnterPressed: clicked()
                                    onClicked: win.openAuthentication()
                                }
                            }
                        }

                        // Search gets ready by itself (#481): said once, while it does for the first time.
                        Loader {
                            id: indexNotice
                            objectName: "indexNotice"
                            active: backend.autoIndex.introducing
                            visible: active
                            Layout.fillWidth: true
                            source: "qrc:/IndexNotice.qml"
                            onLoaded: {
                                const notice = item as IndexNotice
                                notice.auto = backend.autoIndex
                                notice.themeObj = Qt.binding(() => theme)
                                notice.languageKey = Qt.binding(() => translator.language)
                                notice.preferencesRequested.connect(() => preferencesDialog.openSection("search"))
                                notice.focusReleased.connect(() => win.focusVisibleContent())
                            }
                        }

                        // The mass-delete guard (F2.14): nothing is removed until the user decides.
                        Rectangle {
                            id: deletionsBanner
                            objectName: "deletionsBanner"
                            readonly property bool controlFocused: reviewDeletionsBtn.activeFocus
                                || applyDeletionsBtn.activeFocus || ignoreDeletionsBtn.activeFocus
                            visible: backend.heldDeletions > 0
                            Layout.fillWidth: true
                            Layout.preferredHeight: deletionsRow.implicitHeight + 16
                            color: theme.colors.lighter_background || theme.colors.selection
                            Accessible.role: Accessible.AlertMessage
                            Accessible.name: deletionsText.text
                            // A button that goes with the banner must not keep the keyboard.
                            onVisibleChanged: if (!visible && controlFocused) win.focusVisibleContent()

                            GridLayout {
                                id: deletionsRow
                                anchors.left: parent.left
                                anchors.right: parent.right
                                anchors.verticalCenter: parent.verticalCenter
                                anchors.leftMargin: 16
                                anchors.rightMargin: 16
                                columns: deletionsBanner.width < 760 ? 1 : 2
                                columnSpacing: 12
                                rowSpacing: 8

                                Label {
                                    id: deletionsText
                                    objectName: "deletionsText"
                                    Layout.fillWidth: true
                                    wrapMode: Text.Wrap
                                    font.pixelSize: 13
                                    color: theme.foreground
                                    text: {
                                        const _lang = translator.language
                                        return qsTr("iCloud reports %Ln deletions. The photos stay in Chitra until you apply them.",
                                                    "", backend.heldDeletions)
                                    }
                                }

                                RowLayout {
                                    Layout.alignment: Qt.AlignRight
                                    spacing: 8

                                    PrimaryButton {
                                        id: reviewDeletionsBtn
                                        objectName: "reviewDeletionsButton"
                                        visible: backend.activeView !== "deletions"
                                        text: qsTr("Review")
                                        focusPolicy: Qt.StrongFocus
                                        Keys.onReturnPressed: clicked()
                                        Keys.onEnterPressed: clicked()
                                        onClicked: {
                                            backend.setView("deletions")
                                            win.focusVisibleContent()
                                        }
                                    }

                                    SecondaryButton {
                                        id: applyDeletionsBtn
                                        objectName: "applyDeletionsButton"
                                        text: qsTr("Apply")
                                        focusPolicy: Qt.StrongFocus
                                        Keys.onReturnPressed: clicked()
                                        Keys.onEnterPressed: clicked()
                                        onClicked: backend.applyHeldDeletions()
                                    }

                                    SecondaryButton {
                                        id: ignoreDeletionsBtn
                                        objectName: "ignoreDeletionsButton"
                                        text: qsTr("Ignore for now")
                                        focusPolicy: Qt.StrongFocus
                                        Keys.onReturnPressed: clicked()
                                        Keys.onEnterPressed: clicked()
                                        onClicked: backend.ignoreHeldDeletions()
                                    }
                                }
                            }
                        }

                        // Nobody told Chitra who is in a photo: it goes by likeness.
                        Label {
                            objectName: "byFaceNote"
                            visible: win.inSearch && backend.search.byFace !== "" && !backend.search.outdated && backend.totalCount > 0 && !win.removingLibrary
                            Layout.fillWidth: true
                            Layout.leftMargin: 16
                            Layout.rightMargin: 16
                            Layout.bottomMargin: 6
                            wrapMode: Text.Wrap
                            font.pixelSize: 12
                            color: theme.colors.muted || theme.foreground
                            text: {
                                const _lang = translator.language
                                return win.inSearch && backend.search.byFace === "unsure" // reading it creates it
                                    ? qsTr("Chitra isn’t sure about any of these: no face is much like the pictures iCloud keeps.")
                                    : qsTr("Found by likeness to the pictures iCloud keeps, so a few may be someone else.")
                            }
                        }

                        // Main Grid + Compressed Views + All-In-One-Page Timeline Rail
                        Item {
                            id: gridArea
                            objectName: "gridArea"
                            Layout.fillWidth: true
                            Layout.fillHeight: true

                            readonly property bool isCompressedView: backend.gridGranularity === "years" || backend.gridGranularity === "months"
                            readonly property bool isDenseMode: backend.gridGranularity === "all"
                            // The tile grid (Days or All Photos) that zooming in from Months returns to.
                            property string lastGridMode: "days"
                            Connections {
                                target: backend
                                function onGridGranularityChanged() {
                                    const g = backend.gridGranularity
                                    if (g === "days" || g === "all")
                                        gridArea.lastGridMode = g
                                }
                            }
                            readonly property bool showTimeline: backend.rowModel.monthBucketCount > 1 && backend.rowModel.yearBucketCount > 0
                            readonly property int scrubberWidth: showTimeline ? scrubberRail.restingWidth : 0
                            readonly property int usableWidth: Math.max(200, width - scrubberWidth - 24)
                            readonly property real currentTileZoom: isDenseMode ? backend.allTileZoom : backend.daysTileZoom
                            readonly property var gridMetrics: backend.computeGridLayout(
                                isDenseMode, usableWidth, Screen.width, Screen.devicePixelRatio, currentTileZoom)
                            readonly property int computedColumns: Number(gridMetrics.columns)
                            // Auto's column count: a zoom step rung, so stepping back to it restores Auto.
                            readonly property int autoColumns: Number(backend.computeGridLayout(
                                isDenseMode, usableWidth, Screen.width, Screen.devicePixelRatio, 1.0).columns)
                            readonly property int minColumns: Number(gridMetrics.minColumns)
                            readonly property int maxColumns: Number(gridMetrics.maxColumns)
                            readonly property real tileGap: Number(gridMetrics.tileGap)
                            readonly property int tileRadius: Math.min(Number(gridMetrics.tileRadius), theme.radius)
                            readonly property real tileSize: Number(gridMetrics.tileSize)
                            readonly property int chromeTier: Number(gridMetrics.chromeTier)
                            readonly property int targetDecodePixels: Number(gridMetrics.decodeBucketPx)
                            property int settledDecodePixels: 160
                            property string activeMonthLabel: ""
                            property int activeYear: 0
                            property int activeMonth: 0
                            // The row a jump positions again once laid out; -1 once focus moves on.
                            property int jumpRow: -1
                            property int jumpGeneration: 0
                            property int restoreGeneration: -1 // jumpGeneration when a place was last returned to

                            function cancelTimelineJump() {
                                ++jumpGeneration
                                jumpRow = -1
                                // A handoff queued by the superseded jump must not take focus later.
                                scrubberRail.cancelFocusHandoffs()
                                scrubberRail.cancelJump()
                                scrubberRail.queueActiveGroupReveal()
                            }

                            function userScrollStarted() {
                                const hadJump = jumpRow >= 0 || scrubberRail.selectedDecade >= 0
                                cancelTimelineJump()
                                // A requested month can differ from the clamped viewport date.
                                // Refresh even when this input cannot move contentY any further.
                                if (hadJump)
                                    updateActiveMonth()
                            }

                            // Smooth GPU zoom state: scales the visible grid/cards cleanly during
                            // pinch gestures and eases stepped transitions via a self-stopping
                            // FrameAnimation (0% idle CPU at rest).
                            property real visualScale: 1.0
                            property real pinchAccumScale: 1.0
                            property bool pinchCrossedGranularity: false
                            property real visualOpacity: 1.0
                            // The fixed point of visualScale, in gridArea coordinates: each scaled view
                            // converts it to its own (the grid's margin, the rail's side in RTL).
                            property real visualOriginX: width * 0.5
                            property real visualOriginY: height * 0.4
                            readonly property real listOriginX: gridViewportClip.x + gridList.x
                            readonly property real listOriginY: gridViewportClip.y + gridList.y
                            property real detentProgress: 0.0
                            property int detentDirection: 0
                            property bool zoomHudVisible: false
                            property bool zoomTransactionActive: false
                            // Translated once, not once per tile.
                            readonly property string liveBadgeText: {
                                const _lang = translator.language
                                return qsTr("LIVE")
                            }
                            // What the resting pointer is over: a day's heading row, or a tile. Kept here,
                            // not in the tiles, so hovering costs them nothing while they scroll by.
                            property Item hoverHeading: null
                            property Item hoverTile: null
                            // The photo a plain click just took in or out of the selection: a
                            // double-click, whose first click that was, puts it back.
                            property string clickToggledKey: ""
                            readonly property bool takesHover: !isCompressedView && !backend.viewerOpen && !zoomBusy
                                && !gridList.moving && !gridWheelHandler.easing && !gridWheelHandler.coasting
                            onTakesHoverChanged: updateHover()

                            function clearHover() {
                                hoverHeading = null
                                hoverTile = null
                            }
                            function updateHover() {
                                if (!takesHover || !gridHover.hovered) {
                                    clearHover()
                                    return
                                }
                                const pos = gridViewportClip.mapToItem(gridList.contentItem, gridHover.point.position)
                                const index = gridList.indexAt(pos.x, pos.y)
                                const row = index >= 0 ? gridList.itemAtIndex(index) : null
                                const strip = row ? row.childAt(pos.x - row.x, pos.y - row.y) : null
                                const heading = row !== null && backend.rowModel.assetIndexAt(index, 0) < 0
                                hoverHeading = heading ? row : null
                                hoverTile = strip && !heading ? strip.childAt(pos.x - row.x - strip.x, pos.y - row.y - strip.y) : null
                            }
                            function toggleTile(flatIndex) {
                                backend.toggleSelected(flatIndex)
                                backend.setFocusedIndex(flatIndex)
                                updateActiveMonthFromFocus()
                            }

                            // Other photos under a pointer that hasn't moved.
                            Connections {
                                target: backend.rowModel
                                function onAssetsChanged() { gridArea.clearHover() }
                                function onColumnsChanged() { gridArea.clearHover() }
                            }
                            // Its row moved under a pointer that hasn't, as a view still laying its rows
                            // out can do: what is there now.
                            Connections {
                                target: gridArea.hoverTile ? gridArea.hoverTile.parent.parent : gridArea.hoverHeading
                                function onYChanged() { gridArea.updateHover() }
                            }
                            // Or the tile moved along its row: a right-to-left row that gets fewer
                            // photos puts the ones it keeps elsewhere, a frame after it has them.
                            Connections {
                                target: gridArea.hoverTile
                                function onXChanged() { gridArea.updateHover() }
                            }

                            // True while a column change hands the live tiles their new photos.
                            property bool reassigningTiles: false
                            property real wheelAngleAccum: 0
                            property var pendingZoomAnchor: null
                            readonly property bool zoomBusy: gridPinch.active || zoomSettleAnim.running
                                                             || touchCtrlWheelSettleTimer.running || zoomTransactionActive
                            readonly property bool zoomIsCustom: !isCompressedView && Math.abs(currentTileZoom - 1.0) > 1e-4

                            function setCurrentTileZoom(zoom) {
                                if (isDenseMode)
                                    backend.allTileZoom = zoom
                                else
                                    backend.daysTileZoom = zoom
                            }

                            function wakeZoomHud() {
                                zoomHudVisible = true
                                zoomHudTimer.restart()
                            }

                            function animateVisualSettle(fromScale, ox, oy, durationMs, withFade) {
                                zoomSettleAnim.stop()
                                visualOriginX = ox >= 0 ? ox : listOriginX + gridList.width * 0.5
                                visualOriginY = oy >= 0 ? oy : listOriginY + gridList.height * 0.4
                                // The old-to-new size ratio as is: clamping it would jump the tiles
                                // before the animation starts. Only guard against nonsense values.
                                const clampedStart = Math.max(0.2, Math.min(5.0, fromScale))
                                zoomSettleAnim.fromScale = clampedStart
                                zoomSettleAnim.durationMs = durationMs > 0 ? durationMs : 165
                                zoomSettleAnim.withFade = Boolean(withFade)
                                zoomSettleAnim.elapsedMs = 0
                                visualScale = clampedStart
                                visualOpacity = withFade ? 0.62 : 1.0
                                zoomSettleAnim.start()
                            }

                            function switchGranularitySmooth(nextGranularity, anchor, animate) {
                                if (win.rankedSearch) { // stays in the one layout it has
                                    detentProgress = 0
                                    detentDirection = 0
                                    return
                                }
                                if (backend.gridGranularity === nextGranularity)
                                    return
                                const order = ["years", "months", "days", "all"]
                                const dir = order.indexOf(nextGranularity) > order.indexOf(backend.gridGranularity) ? 1 : -1
                                const targetYear = (anchor && anchor.year > 0) ? anchor.year : activeYear
                                const targetMonth = (anchor && anchor.month > 0) ? anchor.month : activeMonth
                                const ox = (anchor && anchor.originX >= 0) ? anchor.originX : width * 0.5
                                const oy = (anchor && anchor.originY >= 0) ? anchor.originY : height * 0.4
                                detentProgress = 0
                                detentDirection = 0
                                gridWheelHandler.stop()
                                gridList.cancelFlick()
                                if (win.activeCompressedView)
                                    win.activeCompressedView.stopScroll()
                                backend.gridGranularity = nextGranularity
                                if (nextGranularity === "years" || nextGranularity === "months") {
                                    if (targetYear > 0) {
                                        Qt.callLater(() => {
                                            if (win.activeCompressedView) {
                                                if (nextGranularity === "months" && targetMonth > 0)
                                                    win.activeCompressedView.scrollToYearMonth(targetYear, targetMonth)
                                                else
                                                    win.activeCompressedView.scrollToYear(targetYear)
                                            }
                                        })
                                    }
                                } else if (targetYear > 0 && targetMonth > 0) {
                                    Qt.callLater(() => gridArea.jumpGridToYearMonth(targetYear, targetMonth, ""))
                                } else if (targetYear > 0) {
                                    Qt.callLater(() => gridArea.jumpGridToYear(targetYear))
                                }
                                if (animate !== false)
                                    animateVisualSettle(dir > 0 ? 0.90 : 1.12, ox, oy, 210, true)
                                wakeZoomHud()
                            }

                            // The focused photo if its row is on screen, else -1. Uses the delegate's
                            // geometry: an indexAt() probe can land in a row gap and return -1.
                            function visibleFocusedIndex() {
                                const focused = backend.focusedIndex
                                const row = focused >= 0 ? backend.rowModel.rowForAssetIndex(focused) : -1
                                const item = row >= 0 ? gridList.itemAtIndex(row) : null
                                return item && item.y + item.height > gridList.contentY
                                    && item.y < gridList.contentY + gridList.height ? focused : -1
                            }

                            function focalAnchor(localX, localY) {
                                if (isCompressedView) {
                                    const cx = localX >= 0 ? localX : width * 0.5
                                    const cy = localY >= 0 ? localY : height * 0.4
                                    const view = win.activeCompressedView
                                    // Keyboard zoom (no pointer) follows the active date, the one the
                                    // rail and the last jump picked, not whatever card is mid-screen.
                                    const vp = view && localX >= 0 && localY >= 0 ? view.mapFromItem(gridArea, cx, cy) : null
                                    const d = vp
                                        ? view.focalDateAt(vp.x, vp.y)
                                        : ({ year: activeYear, month: activeMonth })
                                    return {
                                        atTop: false, asset: -1, header: false, focused: -1,
                                        year: d.year > 0 ? d.year : activeYear,
                                        month: d.month > 0 ? d.month : activeMonth,
                                        screenY: cy, originX: cx, originY: cy
                                    }
                                }
                                if (gridList.count <= 0)
                                    return null
                                const hasPointer = localX >= 0 && localY >= 0
                                // ox/oy in gridArea coordinates (the scale origin); screenY below is
                                // list-local: where the anchored row's center should end up.
                                const ox = hasPointer ? localX : listOriginX + gridList.width * 0.5
                                const oy = hasPointer ? localY : listOriginY + gridList.height * 0.4
                                if (gridList.atYBeginning && !hasPointer) {
                                    const firstRow = gridList.indexAt(16, gridList.contentY + 8)
                                    const hdr = firstRow >= 0 && backend.rowModel.assetIndexAt(firstRow, 0) < 0
                                    const a = firstRow >= 0
                                        ? (hdr ? backend.rowModel.assetIndexAt(firstRow + 1, 0)
                                               : backend.rowModel.assetIndexAt(firstRow, 0))
                                        : 0
                                    return {
                                        atTop: true, asset: a, header: hdr, focused: visibleFocusedIndex(),
                                        year: activeYear, month: activeMonth,
                                        screenY: oy - listOriginY, originX: ox, originY: oy
                                    }
                                }
                                let asset = -1
                                let screenY = oy - listOriginY
                                // For a pointer zoom: the pointer's list-local y and where it sat within
                                // its row, so the restore keeps that point (not the row center) under it.
                                let pointerY = -1
                                let rowFrac = -1
                                let onHeader = false
                                if (hasPointer) {
                                    // mapFromItem, not an offset: a running settle scales gridList.
                                    const gp = gridList.mapFromItem(gridArea, localX, localY)
                                    const ly = gridList.contentY + Math.max(0, Math.min(gridList.height - 1, gp.y))
                                    let row = gridList.indexAt(16, ly)
                                    if (row < 0)
                                        row = gridList.indexAt(16, ly + gridList.spacing + 1)
                                    if (row >= 0) {
                                        const firstInRow = backend.rowModel.assetIndexAt(row, 0)
                                        if (firstInRow < 0) {
                                            // A date header: anchor the header itself (restored as the
                                            // row before its day's first photo), not that photo.
                                            asset = backend.rowModel.assetIndexAt(row + 1, 0)
                                            onHeader = asset >= 0
                                        } else {
                                            // Empty slots are invisible, so Row lays out only the row's own
                                            // tiles: an RTL tail row runs right-to-left within their span.
                                            let cols = 1
                                            while (cols < backend.rowModel.columns && backend.rowModel.assetIndexAt(row, cols) >= 0)
                                                ++cols
                                            const stride = Math.max(1, tileSize + tileGap)
                                            const rawCol = Math.floor(Math.max(0, gp.x) / stride)
                                            const logicalCol = Math.max(0, Math.min(cols - 1, win.rightToLeft ? (cols - 1 - rawCol) : rawCol))
                                            asset = backend.rowModel.assetIndexAt(row, logicalCol)
                                            if (asset < 0)
                                                asset = firstInRow
                                        }
                                        const rowItem = gridList.itemAtIndex(row)
                                        if (rowItem) {
                                            screenY = (rowItem.y - gridList.contentY) + rowItem.height * 0.5
                                            if ((firstInRow >= 0 || onHeader) && rowItem.height > 0) {
                                                pointerY = Math.max(0, Math.min(gridList.height, localY - listOriginY))
                                                rowFrac = Math.max(0, Math.min(1, (ly - rowItem.y) / rowItem.height))
                                            }
                                        }
                                    }
                                }
                                if (asset < 0 && backend.focusedIndex >= 0) {
                                    const fRow = backend.rowModel.rowForAssetIndex(backend.focusedIndex)
                                    const fItem = fRow >= 0 ? gridList.itemAtIndex(fRow) : null
                                    if (fItem && fItem.y + fItem.height > gridList.contentY
                                            && fItem.y < gridList.contentY + gridList.height) {
                                        asset = backend.focusedIndex
                                        screenY = (fItem.y - gridList.contentY) + fItem.height * 0.5
                                    }
                                }
                                if (asset < 0) {
                                    const cy = gridList.contentY + gridList.height * 0.4
                                    let row = gridList.indexAt(16, cy)
                                    if (row < 0)
                                        row = gridList.indexAt(16, cy + gridList.spacing + 1)
                                    if (row >= 0) {
                                        asset = backend.rowModel.assetIndexAt(row, 0)
                                        if (asset < 0)
                                            asset = backend.rowModel.assetIndexAt(row + 1, 0)
                                        const rowItem = gridList.itemAtIndex(row)
                                        if (rowItem)
                                            screenY = (rowItem.y - gridList.contentY) + rowItem.height * 0.5
                                    }
                                }
                                let y = activeYear
                                let m = activeMonth
                                if (asset >= 0) {
                                    const info = backend.rowModel.assetAt(asset)
                                    const ld = Number(info && info.localDay ? info.localDay : 0)
                                    if (ld > 0) {
                                        y = Math.floor(ld / 10000)
                                        m = Math.floor(ld / 100) % 100
                                    } else {
                                        const rowForDate = backend.rowModel.rowForAssetIndex(asset)
                                        if (rowForDate >= 0) {
                                            y = backend.rowModel.yearForRow(rowForDate)
                                            m = backend.rowModel.monthForRow(rowForDate)
                                        }
                                    }
                                }
                                const clampedY = Math.max(0, Math.min(gridList.height, screenY))
                                return {
                                    atTop: false, asset: asset, header: onHeader,
                                    focused: hasPointer ? -1 : visibleFocusedIndex(),
                                    year: y, month: m,
                                    screenY: clampedY, pointerY: pointerY, rowFrac: rowFrac,
                                    originX: ox, originY: hasPointer ? oy : listOriginY + clampedY
                                }
                            }

                            function restoreFocalAnchor(anchor) {
                                if (!anchor || anchor.asset < 0 || gridList.count <= 0)
                                    return
                                const assetRow = anchor.atTop ? -1 : backend.rowModel.rowForAssetIndex(anchor.asset)
                                const row = anchor.header && assetRow > 0 ? assetRow - 1 : assetRow
                                if (anchor.atTop) {
                                    gridList.positionViewAtBeginning()
                                } else if (row >= 0 && row < gridList.count) {
                                    // Rows above may have their new height but not yet their new y.
                                    gridList.forceLayout()
                                    gridList.positionViewAtIndex(row, ListView.Center)
                                    const item = gridList.itemAtIndex(row)
                                    if (item && anchor.screenY >= 0) {
                                        // Keep the point under the pointer under it: the same fraction of
                                        // the (resized) row sits at the pointer's y.
                                        const wantCenterY = anchor.rowFrac >= 0
                                            ? anchor.pointerY + (0.5 - anchor.rowFrac) * item.height
                                            : anchor.screenY
                                        const curScreenY = (item.y - gridList.contentY) + item.height * 0.5
                                        gridWheelHandler.setPosition(gridList.contentY + (curScreenY - wantCenterY))
                                    }
                                } else {
                                    return
                                }
                                if (anchor.focused >= 0) {
                                    const fRow = backend.rowModel.rowForAssetIndex(anchor.focused)
                                    if (fRow >= 0 && fRow < gridList.count)
                                        gridList.positionViewAtIndex(fRow, ListView.Contain)
                                }
                            }

                            function stepZoom(dir, localX, localY, useDetent) {
                                if (dir === 0 || backend.totalCount <= 0)
                                    return
                                const anchor = focalAnchor(localX, localY)
                                const g = backend.gridGranularity
                                if (g === "years") {
                                    if (dir > 0) {
                                        switchGranularitySmooth("months", anchor, true)
                                    } else {
                                        animateVisualSettle(0.96, anchor ? anchor.originX : -1, anchor ? anchor.originY : -1, 120, false)
                                        wakeZoomHud()
                                    }
                                    return
                                }
                                if (g === "months") {
                                    switchGranularitySmooth(dir > 0 ? lastGridMode : "years", anchor, true)
                                    return
                                }
                                const nextCols = backend.steppedGridColumns(computedColumns, dir, minColumns, maxColumns, autoColumns)
                                if (nextCols <= 0) {
                                    if (dir < 0) {
                                        // Crossing from densest tile grid out to Months.
                                        if (useDetent) {
                                            detentDirection = -1
                                            detentProgress = Math.min(1.0, detentProgress + 0.5)
                                            detentResetTimer.restart()
                                            wakeZoomHud()
                                            if (detentProgress >= 1.0)
                                                switchGranularitySmooth("months", anchor, true)
                                            else
                                                animateVisualSettle(0.95, anchor ? anchor.originX : -1, anchor ? anchor.originY : -1, 120, false)
                                        } else {
                                            switchGranularitySmooth("months", anchor, true)
                                        }
                                    } else {
                                        animateVisualSettle(1.045, anchor ? anchor.originX : -1, anchor ? anchor.originY : -1, 120, false)
                                        wakeZoomHud()
                                    }
                                    return
                                }
                                detentProgress = 0
                                detentDirection = 0
                                // The size on screen, which a still-running settle scales.
                                const oldTileSize = tileSize * visualScale
                                zoomTransactionActive = true
                                try {
                                    pendingZoomAnchor = anchor
                                    const nextZoom = backend.zoomForGridColumns(
                                        isDenseMode, nextCols, usableWidth, Screen.width, Screen.devicePixelRatio)
                                    setCurrentTileZoom(nextZoom)
                                    pendingZoomAnchor = null
                                    const ratio = oldTileSize / Math.max(1, tileSize)
                                    animateVisualSettle(ratio, anchor ? anchor.originX : -1, anchor ? anchor.originY : -1, 165, false)
                                } finally {
                                    pendingZoomAnchor = null
                                    zoomTransactionActive = false
                                }
                                wakeZoomHud()
                            }

                            function resetZoom() {
                                if (backend.totalCount <= 0)
                                    return
                                if (zoomHudResetBtn.activeFocus)
                                    gridArea.forceActiveFocus(Qt.OtherFocusReason)
                                detentProgress = 0
                                detentDirection = 0
                                if (isCompressedView) {
                                    const mode = lastGridMode
                                    switchGranularitySmooth(mode, focalAnchor(-1, -1), true)
                                    backend.resetTileZoom(mode)
                                    wakeZoomHud()
                                    return
                                }
                                const oldTileSize = tileSize * visualScale
                                const anchor = focalAnchor(-1, -1)
                                zoomTransactionActive = true
                                try {
                                    pendingZoomAnchor = anchor
                                    backend.resetTileZoom(isDenseMode ? "all" : "days")
                                    pendingZoomAnchor = null
                                    if (Math.abs(oldTileSize - tileSize) > 0.5) {
                                        animateVisualSettle(oldTileSize / Math.max(1, tileSize),
                                                            anchor ? anchor.originX : -1, anchor ? anchor.originY : -1, 165, false)
                                    } else {
                                        // Already drawn at Auto's size: end any settle where it is.
                                        zoomSettleAnim.stop()
                                        visualScale = 1.0
                                        visualOpacity = 1.0
                                    }
                                } finally {
                                    pendingZoomAnchor = null
                                    zoomTransactionActive = false
                                }
                                wakeZoomHud()
                            }

                            // A gesture that interrupts a settle carries on from what is drawn: its
                            // scale and, until the next column change or crossing, its origin (moving
                            // the origin while scaled would shift the tiles).
                            property bool pinchHoldOrigin: false
                            function beginZoomGesture() {
                                const carried = zoomSettleAnim.running && Math.abs(visualScale - 1.0) > 0.002
                                zoomSettleAnim.stop()
                                pinchAccumScale = carried ? visualScale : 1.0
                                if (!carried)
                                    visualScale = 1.0
                                visualOpacity = 1.0
                                pinchHoldOrigin = carried
                                pinchCrossedGranularity = false
                            }

                            // A pinch crossed a column threshold: lay out at the new count around the
                            // fingers, and keep drawing the gesture's size as a residual scale.
                            function commitPinchColumns(cols, targetTile, cx, cy) {
                                const anchor = focalAnchor(cx, cy)
                                zoomTransactionActive = true
                                try {
                                    pendingZoomAnchor = anchor
                                    setCurrentTileZoom(backend.zoomForGridColumns(
                                        isDenseMode, cols, usableWidth, Screen.width, Screen.devicePixelRatio))
                                } finally {
                                    pendingZoomAnchor = null
                                    zoomTransactionActive = false
                                }
                                const residual = targetTile / Math.max(1, tileSize)
                                pinchHoldOrigin = false
                                visualOriginX = cx >= 0 ? cx : width * 0.5
                                visualOriginY = cy >= 0 ? cy : height * 0.4
                                pinchAccumScale = residual
                                visualScale = residual
                                detentProgress = 0
                                detentDirection = 0
                                wakeZoomHud()
                            }

                            function applyPinchDelta(ratio, cx, cy) {
                                if (!isFinite(ratio) || ratio <= 0 || backend.totalCount <= 0)
                                    return
                                zoomSettleAnim.stop()
                                if (!pinchHoldOrigin) {
                                    visualOriginX = cx >= 0 ? cx : width * 0.5
                                    visualOriginY = cy >= 0 ? cy : height * 0.4
                                }
                                pinchAccumScale = Math.max(0.4, Math.min(2.5, pinchAccumScale * ratio))
                                const g = backend.gridGranularity

                                if (g === "years" || g === "months") {
                                    if (pinchCrossedGranularity) {
                                        // One granularity crossing per pinch gesture so a fast pinch
                                        // lands cleanly on Months instead of overshooting to Years/Days.
                                        detentProgress = 0
                                        detentDirection = 0
                                        visualScale = Math.max(0.94, Math.min(1.06, 1.0 + (pinchAccumScale - 1.0) * 0.18))
                                        return
                                    }
                                    if (pinchAccumScale >= 1.22) {
                                        switchGranularitySmooth(g === "years" ? "months" : lastGridMode, focalAnchor(cx, cy), false)
                                        pinchCrossedGranularity = true
                                        pinchHoldOrigin = false
                                        pinchAccumScale = 1.0
                                        visualScale = 0.92
                                        visualOpacity = 1.0
                                        wakeZoomHud()
                                        return
                                    }
                                    if (g === "months" && pinchAccumScale <= 0.80) {
                                        switchGranularitySmooth("years", focalAnchor(cx, cy), false)
                                        pinchCrossedGranularity = true
                                        pinchHoldOrigin = false
                                        pinchAccumScale = 1.0
                                        visualScale = 1.08
                                        visualOpacity = 1.0
                                        wakeZoomHud()
                                        return
                                    }
                                    detentDirection = pinchAccumScale >= 1.0 ? 1 : -1
                                    detentProgress = pinchAccumScale >= 1.0
                                        ? Math.min(1.0, (pinchAccumScale - 1.0) / 0.22)
                                        : (g === "years" ? 0.0 : Math.min(1.0, (1.0 - pinchAccumScale) / 0.20))
                                    visualScale = g === "years" && pinchAccumScale < 1.0
                                        ? Math.max(0.92, 1.0 - (1.0 - pinchAccumScale) * 0.25)
                                        : Math.max(0.84, Math.min(1.20, pinchAccumScale))
                                    wakeZoomHud()
                                    return
                                }

                                // Days / All Photos: smooth GPU scale + live column-boundary handoff with hysteresis.
                                // Gate each transition on the current delta direction so a monotonic pinch
                                // never bounces backward across a column boundary.
                                const targetTile = tileSize * pinchAccumScale
                                const upCols = backend.steppedGridColumns(computedColumns, 1, minColumns, maxColumns, autoColumns)
                                const downCols = backend.steppedGridColumns(computedColumns, -1, minColumns, maxColumns, autoColumns)

                                // Find the last threshold one update crosses (a fast swipe can cross
                                // several) from the layout arithmetic alone, then reflow once.
                                if ((ratio > 1.0 && pinchAccumScale > 1.0 && upCols > 0)
                                        || (ratio < 1.0 && pinchAccumScale < 1.0 && downCols > 0)) {
                                    const dir = ratio > 1.0 ? 1 : -1
                                    let cols = computedColumns
                                    let colTile = tileSize
                                    let next = dir > 0 ? upCols : downCols
                                    for (let guard = 0; guard < 32 && next > 0; ++guard) {
                                        const nextTile = (usableWidth - tileGap * (next - 1)) / next
                                        const threshold = colTile + (nextTile - colTile) * 0.62
                                        if (dir > 0 ? targetTile < threshold : targetTile > threshold)
                                            break
                                        cols = next
                                        colTile = nextTile
                                        next = backend.steppedGridColumns(cols, dir, minColumns, maxColumns, autoColumns)
                                    }
                                    if (cols !== computedColumns) {
                                        commitPinchColumns(cols, targetTile, cx, cy)
                                        return
                                    }
                                } else if (ratio < 1.0 && pinchAccumScale < 1.0 && downCols <= 0) {
                                    // At densest column floor: springy detent before crossing into Months.
                                    const pull = (1.0 - pinchAccumScale) / 0.22
                                    detentDirection = -1
                                    detentProgress = Math.min(1.0, Math.max(0.0, pull))
                                    if (pull >= 1.0 && !pinchCrossedGranularity) {
                                        switchGranularitySmooth("months", focalAnchor(cx, cy), false)
                                        pinchCrossedGranularity = true
                                        pinchHoldOrigin = false
                                        pinchAccumScale = 1.0
                                        visualScale = 1.08
                                        visualOpacity = 1.0
                                        wakeZoomHud()
                                        return
                                    }
                                    visualScale = Math.max(0.86, 1.0 - (1.0 - pinchAccumScale) * 0.55)
                                    wakeZoomHud()
                                    return
                                } else if (ratio > 1.0 && pinchAccumScale > 1.0 && upCols <= 0) {
                                    detentProgress = 0
                                    detentDirection = 0
                                    visualScale = Math.min(1.12, 1.0 + (pinchAccumScale - 1.0) * 0.28)
                                    wakeZoomHud()
                                    return
                                }

                                detentProgress = 0
                                detentDirection = 0
                                // Follow the fingers up to the neighbouring column threshold; resist
                                // only past the column limits.
                                if (pinchAccumScale > 1.0 && upCols <= 0)
                                    visualScale = Math.min(1.12, 1.0 + (pinchAccumScale - 1.0) * 0.28)
                                else if (pinchAccumScale < 1.0 && downCols <= 0)
                                    visualScale = Math.max(0.86, 1.0 - (1.0 - pinchAccumScale) * 0.55)
                                else
                                    visualScale = pinchAccumScale
                                wakeZoomHud()
                            }

                            function endPinch() {
                                touchCtrlWheelSettleTimer.stop()
                                pinchAccumScale = 1.0
                                pinchCrossedGranularity = false
                                pinchHoldOrigin = false
                                detentProgress = 0
                                detentDirection = 0
                                if (Math.abs(visualScale - 1.0) > 0.002 || visualOpacity < 0.999)
                                    animateVisualSettle(visualScale, visualOriginX, visualOriginY, 165, false)
                                if (zoomHudVisible && !zoomHudResetBtn.activeFocus)
                                    zoomHudTimer.restart()
                                if (settledDecodePixels !== targetDecodePixels)
                                    decodeSettleTimer.restart()
                                viewportPrioTimer.restart()
                            }

                            function handleSceneControlWheel(sceneX, sceneY, angleY, pixelY, phase) {
                                const p = gridArea.mapFromItem(null, sceneX, sceneY)
                                handleControlWheel(p.x, p.y, angleY, pixelY, phase)
                            }

                            // Ctrl+two-finger scroll: tile size changes by e^(travel * this) per
                            // logical pixel of finger travel, so about 350 px doubles or halves it.
                            readonly property real touchpadZoomPerPx: 0.002
                            function handleControlWheel(localX, localY, angleY, pixelY, phase) {
                                if (backend.totalCount <= 0)
                                    return
                                if (phase !== Qt.NoScrollPhase) {
                                    if (phase === Qt.ScrollEnd) {
                                        touchCtrlWheelSettleTimer.stop()
                                        if (!gridPinch.active)
                                            endPinch()
                                        return
                                    }
                                    const deltaPx = angleY !== 0 ? (angleY / 12.0) : pixelY
                                    if (deltaPx === 0)
                                        return
                                    if (!touchCtrlWheelSettleTimer.running && !gridPinch.active)
                                        beginZoomGesture()
                                    touchCtrlWheelSettleTimer.restart()
                                    // Zoom by finger travel, not by what the compositor made of it:
                                    // a desktop's touchpad scroll factor scales every delta (0.4 on
                                    // Omarchy), which must not change how far a swipe zooms.
                                    const fingerPx = deltaPx / Math.max(0.05, theme.touchpadScrollFactor)
                                    applyPinchDelta(Math.exp(fingerPx * touchpadZoomPerPx), localX, localY)
                                    return
                                }
                                const rawDelta = angleY !== 0 ? angleY : (pixelY > 0 ? 120 : (pixelY < 0 ? -120 : 0))
                                if (rawDelta === 0)
                                    return
                                if (wheelAngleAccum !== 0 && wheelAngleAccum * rawDelta < 0)
                                    wheelAngleAccum = 0
                                wheelAngleAccum += rawDelta
                                wheelAccumResetTimer.restart()
                                while (Math.abs(wheelAngleAccum) >= 120) {
                                    const stepDir = wheelAngleAccum > 0 ? 1 : -1
                                    wheelAngleAccum -= stepDir * 120
                                    const before = backend.gridGranularity
                                    stepZoom(stepDir, localX, localY, true)
                                    if (backend.gridGranularity !== before) {
                                        // One view change per event: the destination positions
                                        // itself later, and a second crossing would read its
                                        // not-yet-positioned date.
                                        wheelAngleAccum = 0
                                        break
                                    }
                                }
                            }

                            FrameAnimation {
                                id: zoomSettleAnim
                                property real fromScale: 1.0
                                property real durationMs: 165
                                property real elapsedMs: 0
                                property bool withFade: false
                                onTriggered: {
                                    elapsedMs += Math.max(1, Math.min(50, frameTime * 1000))
                                    const t = Math.min(1.0, elapsedMs / Math.max(1, durationMs))
                                    const ease = 1.0 - Math.pow(1.0 - t, 3)
                                    gridArea.visualScale = fromScale + (1.0 - fromScale) * ease
                                    gridArea.visualOpacity = withFade ? (0.62 + 0.38 * ease) : 1.0
                                    if (t >= 1.0) {
                                        gridArea.visualScale = 1.0
                                        gridArea.visualOpacity = 1.0
                                        stop()
                                        if (gridArea.settledDecodePixels !== gridArea.targetDecodePixels)
                                            decodeSettleTimer.restart()
                                        viewportPrioTimer.restart()
                                    }
                                }
                            }

                            Timer {
                                id: decodeSettleTimer
                                interval: 140
                                onTriggered: {
                                    if (!gridArea.zoomBusy)
                                        gridArea.settledDecodePixels = gridArea.targetDecodePixels
                                }
                            }
                            // Zooming in leaves spare (hidden) tile slots so zooming back out
                            // reuses them; drop them once the zoom has rested.
                            Timer {
                                id: slotTrimTimer
                                interval: 2000
                                onTriggered: {
                                    if (gridArea.zoomBusy)
                                        restart()
                                    else
                                        backend.rowModel.trimTileSlots()
                                }
                            }
                            Timer {
                                id: zoomHudTimer
                                interval: 1350
                                onTriggered: if (!gridPinch.active && !touchCtrlWheelSettleTimer.running && !zoomHudResetBtn.activeFocus
                                                 && !zoomResetMouse.containsMouse) gridArea.zoomHudVisible = false
                            }
                            Timer {
                                id: detentResetTimer
                                interval: 600
                                onTriggered: {
                                    if (!gridPinch.active) {
                                        gridArea.detentProgress = 0
                                        gridArea.detentDirection = 0
                                    }
                                }
                            }
                            // Lifting the fingers ends a Ctrl+scroll zoom (ScrollEnd). This is only the
                            // fallback for an end that never arrives, e.g. Ctrl released first: long
                            // enough that resting fingers or a slow frame don't split one swipe into
                            // several gestures, each with its own view crossing.
                            Timer {
                                id: touchCtrlWheelSettleTimer
                                interval: 400
                                onTriggered: if (!gridPinch.active) gridArea.endPinch()
                            }
                            Timer {
                                id: wheelAccumResetTimer
                                interval: 300
                                onTriggered: gridArea.wheelAngleAccum = 0
                            }

                            onTargetDecodePixelsChanged: {
                                if (!zoomBusy)
                                    settledDecodePixels = targetDecodePixels
                                else
                                    decodeSettleTimer.restart()
                            }
                            onZoomBusyChanged: {
                                if (!zoomBusy && settledDecodePixels !== targetDecodePixels)
                                    decodeSettleTimer.restart()
                            }

                            // Ctrl+wheel that misses the grid's own WheelScroller: a zoom settle scales
                            // the grid down around the focal row, which can leave the cursor outside it.
                            WheelHandler {
                                objectName: "gridCtrlWheelFallback"
                                target: null
                                enabled: win.inGrid
                                acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                                acceptedModifiers: Qt.ControlModifier
                                onWheel: function(event) {
                                    event.accepted = true
                                    gridArea.handleControlWheel(point.position.x, point.position.y, event.angleDelta.y,
                                                                event.pixelDelta.y, event.phase)
                                }
                            }

                            // Native Wayland touchpad pinch (zwp_pointer_gestures) zooms tile size
                            // continuously around the fingers and crosses Years/Months/Days at extremes.
                            FingerPinchHandler {
                                id: gridPinch
                                objectName: "gridPinchHandler"
                                enabled: win.inGrid
                                property real lastScale: 1.0
                                onActiveChanged: {
                                    lastScale = 1.0
                                    if (active) {
                                        touchCtrlWheelSettleTimer.stop()
                                        gridArea.beginZoomGesture()
                                        gridWheelHandler.undoRecentTouchpadScroll(120)
                                        gridList.cancelFlick()
                                        if (win.activeCompressedView)
                                            win.activeCompressedView.undoRecentTouchpadScroll(120)
                                        gridArea.wakeZoomHud()
                                    } else {
                                        gridArea.endPinch()
                                    }
                                }
                                onFingerScaleChanged: {
                                    if (!active || fingerScale <= 0)
                                        return
                                    const ratio = fingerScale / Math.max(1e-4, lastScale)
                                    lastScale = fingerScale
                                    gridArea.applyPinchDelta(ratio, centroid.position.x, centroid.position.y)
                                }
                            }

                            function updateActiveMonthFromFocus() {
                                if (backend.viewerOpen || win.inMap || isCompressedView || backend.focusedIndex < 0)
                                    return
                                // Dense rows can span years: use the photo's date, not its row's.
                                const asset = backend.rowModel.assetAt(backend.focusedIndex)
                                if (asset.localDay === undefined)
                                    return
                                activeYear = Math.floor(asset.localDay / 10000)
                                activeMonth = Math.floor(asset.localDay / 100) % 100
                                activeMonthLabel = backend.rowModel.fullMonthLabel(activeYear, activeMonth)
                            }

                            // Catalog and layout refreshes re-read the viewport date without
                            // releasing a decade chosen on the rail: only navigation does that.
                            function refreshActiveMonth() {
                                scrubberRail.passiveRefresh = true
                                updateActiveMonth()
                                scrubberRail.passiveRefresh = false
                            }

                            function retryActiveMonth() {
                                updateActiveMonth(true)
                            }
                            function updateActiveMonth(isRetry) {
                                if (isCompressedView) {
                                    if (win.activeCompressedView)
                                        win.activeCompressedView.syncActiveFromView()
                                    return
                                }
                                if (gridList.count <= 0) {
                                    activeMonthLabel = ""
                                    activeYear = 0
                                    activeMonth = 0
                                    return
                                }
                                let first = gridList.indexAt(16, gridList.contentY + 8)
                                // The probe can fall in the gap between rows, or on rows not built yet
                                // after a long jump: look past the gap, else keep the current month and
                                // check again after layout. Row 0 here flashed the newest year on the rail.
                                if (first < 0)
                                    first = gridList.indexAt(16, gridList.contentY + 8 + gridList.spacing + 1)
                                if (first < 0) {
                                    if (isRetry !== true)
                                        Qt.callLater(gridArea.retryActiveMonth)
                                    return
                                }
                                activeMonthLabel = backend.rowModel.monthLabelForRow(first)
                                activeYear = backend.rowModel.yearForRow(first)
                                activeMonth = backend.rowModel.monthForRow(first)
                                const item = gridList.itemAtIndex(first)
                                backend.noteViewportTop(first, activeYear, activeMonth, item ? gridList.contentY - item.y : 0)
                            }

                            // At the top of the viewport, but for the offset scrolled past it.
                            function positionRow(row, offset) {
                                if (row >= gridList.count)
                                    return
                                gridList.positionViewAtIndex(row, ListView.Beginning)
                                const item = offset !== 0 ? gridList.itemAtIndex(row) : null
                                if (item)
                                    gridWheelHandler.setPosition(item.y + offset)
                            }

                            function jumpGridToYearMonth(year, month, label) {
                                const generation = ++jumpGeneration
                                gridWheelHandler.stop()
                                const row = backend.jumpToYearMonth(year, month)
                                if (row >= 0) {
                                    gridList.cancelFlick()
                                    gridList.positionViewAtIndex(row, ListView.Beginning)
                                    activeYear = year
                                    activeMonth = month
                                    activeMonthLabel = label !== "" ? label : backend.rowModel.monthLabelForRow(row)
                                    viewportPrioTimer.restart()
                                    jumpRow = row
                                    Qt.callLater(() => {
                                        if (gridArea.jumpGeneration !== generation || gridArea.jumpRow !== row)
                                            return // a newer navigation owns the position
                                        if (row < gridList.count)
                                            gridList.positionViewAtIndex(row, ListView.Beginning)
                                        activeYear = year
                                        activeMonth = month
                                        activeMonthLabel = label !== "" ? label : backend.rowModel.monthLabelForRow(row)
                                        viewportPrioTimer.restart()
                                        scrubberRail.noteJumpSettled()
                                    })
                                } else {
                                    scrubberRail.noteJumpSettled()
                                }
                            }

                            function jumpGridToYear(year) {
                                const generation = ++jumpGeneration
                                gridWheelHandler.stop()
                                const row = backend.jumpToYear(year)
                                if (row >= 0) {
                                    gridList.cancelFlick()
                                    gridList.positionViewAtIndex(row, ListView.Beginning)
                                    activeYear = year
                                    updateActiveMonth()
                                    viewportPrioTimer.restart()
                                    jumpRow = row
                                    Qt.callLater(() => {
                                        if (gridArea.jumpGeneration !== generation || gridArea.jumpRow !== row)
                                            return // a newer navigation owns the position
                                        if (row < gridList.count)
                                            gridList.positionViewAtIndex(row, ListView.Beginning)
                                        updateActiveMonth()
                                        viewportPrioTimer.restart()
                                        scrubberRail.noteJumpSettled()
                                    })
                                } else {
                                    scrubberRail.noteJumpSettled()
                                }
                            }

                            // The photo at the top of the viewport (and the focused one, if it
                            // was visible) stays in view when the column count changes.
                            function viewAnchor() {
                                if (gridList.count <= 0)
                                    return null
                                const row = gridList.indexAt(16, gridList.contentY + 8)
                                if (row < 0)
                                    return null
                                const header = backend.rowModel.assetIndexAt(row, 0) < 0
                                const asset = header ? backend.rowModel.assetIndexAt(row + 1, 0)
                                                     : backend.rowModel.assetIndexAt(row, 0)
                                const focused = backend.focusedIndex
                                const focusedRow = focused >= 0 ? backend.rowModel.rowForAssetIndex(focused) : -1
                                const lastRow = gridList.indexAt(16, gridList.contentY + gridList.height - 8)
                                const focusVisible = focusedRow >= row && (lastRow < 0 || focusedRow <= lastRow)
                                return { asset: asset, header: header, focused: focusVisible ? focused : -1,
                                         atTop: gridList.atYBeginning }
                            }
                            function restoreViewAnchor(anchor) {
                                if (!anchor || anchor.asset < 0 || gridList.count <= 0)
                                    return
                                if (anchor.atTop) {
                                    gridList.positionViewAtBeginning()
                                } else {
                                    const row = backend.rowModel.rowForAssetIndex(anchor.asset)
                                    gridList.positionViewAtIndex(anchor.header ? row - 1 : row, ListView.Beginning)
                                }
                                if (anchor.focused >= 0)
                                    gridList.positionViewAtIndex(backend.rowModel.rowForAssetIndex(anchor.focused), ListView.Contain)
                            }

                            onComputedColumnsChanged: {
                                const zoomAnchor = pendingZoomAnchor
                                const anchor = zoomAnchor ? zoomAnchor : viewAnchor()
                                reassigningTiles = true
                                backend.rowModel.columns = computedColumns
                                reassigningTiles = false
                                slotTrimTimer.restart()
                                if (zoomAnchor) {
                                    restoreFocalAnchor(zoomAnchor)
                                    // Row heights follow tileSize, whose binding can update after this
                                    // handler: correct once the new heights are in, unless a scroll
                                    // has started since.
                                    Qt.callLater(() => {
                                        if (!gridWheelHandler.easing && !gridWheelHandler.coasting && !gridList.moving)
                                            restoreFocalAnchor(zoomAnchor)
                                    })
                                } else
                                    restoreViewAnchor(anchor)
                            }

                            // Tiles kept alive (visible rows plus the ListView cacheBuffer) and their
                            // quantized decode bucket size the decoded-thumbnail memory budget.
                            readonly property int liveTiles: computedColumns
                                * (Math.ceil((height + 2 * gridList.cacheBuffer) / Math.max(1, tileSize + tileGap)) + 1)
                            readonly property int tilePixels: settledDecodePixels
                            function reportThumbnailViewport() {
                                backend.setThumbnailViewport(liveTiles, tilePixels)
                            }
                            onLiveTilesChanged: Qt.callLater(gridArea.reportThumbnailViewport)
                            onTilePixelsChanged: Qt.callLater(gridArea.reportThumbnailViewport)
                            Component.onCompleted: {
                                if (isDenseMode)
                                    lastGridMode = "all"
                                settledDecodePixels = targetDecodePixels
                                backend.rowModel.columns = computedColumns
                                backend.rowModel.trimTileSlots()
                                Qt.callLater(gridArea.updateActiveMonth)
                                Qt.callLater(gridArea.reportThumbnailViewport)
                            }

                            // Unscaled viewport clip so pinch / settle GPU transforms never paint over
                            // the toolbar, sidebar, or timeline rail when visualScale > 1.
                            Item {
                                id: gridViewportClip
                                objectName: "gridViewportClip"
                                anchors.top: parent.top
                                anchors.bottom: parent.bottom
                                anchors.left: parent.left
                                anchors.right: scrubberRail.visible ? scrubberRail.left : parent.right
                                clip: true

                            HoverHandler {
                                id: gridHover
                                onHoveredChanged: gridArea.updateHover()
                                onPointChanged: gridArea.updateHover()
                            }

                            // The hovered tile's tick: one for the whole grid, moved into that tile. It
                            // also takes the clicks on a selected tile's filled tick, which it covers.
                            Loader {
                                parent: gridArea.hoverTile
                                x: parent && !win.rightToLeft ? parent.width - width : 0
                                readonly property var tile: gridArea.hoverTile
                                active: Boolean(tile && tile.tileData && tile.tileData.sourceId !== "upload")
                                        && gridArea.chromeTier >= 1
                                sourceComponent: MouseArea {
                                    id: selectTick
                                    objectName: "tileSelectTick"
                                    readonly property var tile: gridArea.hoverTile
                                    readonly property bool tileSelected: Boolean(tile && tile.isTileSelected)
                                    width: gridArea.chromeTier === 2 ? 32 : 26
                                    height: width
                                    acceptedButtons: Qt.LeftButton
                                    Accessible.role: Accessible.CheckBox
                                    Accessible.name: qsTr("Select")
                                    Accessible.checkable: true
                                    Accessible.checked: tileSelected
                                    Accessible.onPressAction: activate()
                                    Accessible.onToggleAction: activate()
                                    function activate() {
                                        if (tile && tile.flatIdx >= 0)
                                            gridArea.toggleTile(tile.flatIdx)
                                    }
                                    onPressed: function(mouse) {
                                        // Shift+click and Ctrl+click mean the same here as on the tile.
                                        if (mouse.modifiers & (Qt.ShiftModifier | Qt.ControlModifier)) {
                                            mouse.accepted = false
                                            return
                                        }
                                        gridArea.forceActiveFocus(Qt.MouseFocusReason)
                                    }
                                    onClicked: {
                                        gridArea.clickToggledKey = ""
                                        activate()
                                    }

                                    Rectangle {
                                        objectName: "tileHoverTick"
                                        visible: !selectTick.tileSelected
                                        readonly property int inset: gridArea.chromeTier === 2 ? 6 : 4
                                        x: win.rightToLeft ? inset : parent.width - width - inset
                                        y: inset
                                        width: gridArea.chromeTier === 2 ? 20 : 16
                                        height: width
                                        radius: width / 2
                                        color: "#66000000"
                                        border.width: 1
                                        border.color: "#FFFFFF"
                                        Label {
                                            anchors.centerIn: parent
                                            text: "✓"
                                            font.pixelSize: gridArea.chromeTier === 2 ? 12 : 10
                                            font.bold: true
                                            color: "#FFFFFF"
                                            Accessible.ignored: true
                                        }
                                    }
                                }
                            }

                            ListView {
                                id: gridList
                                objectName: "gridList"
                                visible: !gridArea.isCompressedView
                                anchors.fill: parent
                                anchors.leftMargin: 12
                                anchors.rightMargin: 12
                                clip: true
                                reuseItems: true
                                cacheBuffer: 360
                                maximumFlickVelocity: 11000
                                flickDeceleration: 2400
                                // A mouse drag on a tile drags photos out (#2); the wheel scrolls.
                                // Touch still flicks.
                                acceptedButtons: Qt.NoButton
                                model: backend.rowModel
                                spacing: gridArea.tileGap
                                onDraggingChanged: if (dragging) gridArea.userScrollStarted()
                                opacity: gridArea.visualOpacity
                                transform: Scale {
                                    xScale: gridArea.visualScale
                                    yScale: gridArea.visualScale
                                    origin.x: gridArea.visualOriginX - gridViewportClip.x - gridList.x
                                    origin.y: gridArea.visualOriginY - gridViewportClip.y - gridList.y
                                }
                                onContentYChanged: {
                                    gridArea.clearHover()
                                    gridArea.updateActiveMonth()
                                    // Throttle, not debounce: a wheel ease moves the view every
                                    // frame, and the rows passing by need priority before it stops.
                                    if (!viewportPrioTimer.running)
                                        viewportPrioTimer.start()
                                }
                                onCountChanged: {
                                    gridArea.refreshActiveMonth()
                                    // Mid-gesture, column changes keep coming: throttle so it still fires.
                                    if (!gridArea.zoomBusy)
                                        viewportPrioTimer.restart()
                                    else if (!viewportPrioTimer.running)
                                        viewportPrioTimer.start()
                                }

                                // Web-page-like wheel scrolling: eased, faster the faster the wheel spins.
                                WheelScroller {
                                    id: gridWheelHandler
                                    objectName: "gridWheelScroller"
                                    onUserScroll: gridArea.userScrollStarted()
                                    flickable: gridList
                                    emitControlWheel: true
                                    onControlWheel: function(sceneX, sceneY, angleY, pixelY, phase) {
                                        gridArea.handleSceneControlWheel(sceneX, sceneY, angleY, pixelY, phase)
                                    }
                                }

                                delegate: Item {
                                    id: rowDelegate
                                    required property bool isHeader
                                    required property int localDay
                                    required property string headerLabel
                                    required property int headerCount
                                    required property int rowTileCount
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
                                                const _lang = translator.language
                                                return qsTr("%Ln items", "", rowDelegate.headerCount)
                                            }
                                            font.pixelSize: 12
                                            color: theme.colors.muted || theme.foreground
                                        }
                                        Item { Layout.fillWidth: true }
                                        DayToggle {
                                            localDay: rowDelegate.localDay
                                            daySelected: {
                                                const _rev = backend.selectionRevision
                                                return rowDelegate.isHeader && backend.selectedCount > 0
                                                    && rowDelegate.headerCount > 0 && backend.isDaySelected(localDay)
                                            }
                                            active: rowDelegate.isHeader && localDay > 0
                                                && (daySelected || gridArea.hoverHeading === rowDelegate || backend.accessibilityActive)
                                            sourceComponent: dayToggleButton
                                        }
                                    }

                                    // Fixed-slot N-tile thumbnail row (preserves delegate subtrees across ListView recycling)
                                    Row {
                                        visible: !rowDelegate.isHeader
                                        spacing: gridArea.tileGap
                                        height: gridArea.tileSize

                                        // Shared slots, not a column count: a column change then
                                        // creates or destroys only the tiles that differ (#367).
                                        Repeater {
                                            model: backend.rowModel.tileSlots

                                            delegate: Rectangle {
                                                id: tile
                                                required property int index
                                                readonly property var tileData: (!rowDelegate.isHeader && rowDelegate.rowTiles
                                                                                 && index < rowDelegate.rowTileCount
                                                                                 && index < rowDelegate.rowTiles.length)
                                                                                ? rowDelegate.rowTiles[index] : null
                                                readonly property int flatIdx: tileData ? tileData.flatIndex : -1
                                                readonly property string compositeKey: tileData ? (tileData.compositeKey || "") : ""
                                                readonly property bool isFocused: tileData !== null && backend.focusedIndex === flatIdx
                                                readonly property bool isTileSelected: {
                                                    const _rev = backend.selectionRevision
                                                    return tileData !== null && backend.isSelected(flatIdx)
                                                }
                                                property int thumbRetryRev: 0
                                                property int previewRetryRev: 0

                                                onCompositeKeyChanged: {
                                                    thumbRetryRev = 0
                                                    previewRetryRev = 0
                                                }

                                                visible: tileData !== null
                                                width: gridArea.tileSize
                                                height: gridArea.tileSize
                                                radius: gridArea.tileRadius
                                                clip: true
                                                color: theme.colors.lighter_background || theme.colors.selection

                                                // Named only while a screen reader listens: recycled tiles
                                                // format nothing during scrolling otherwise.
                                                Accessible.role: Accessible.ListItem
                                                Accessible.name: backend.accessibilityActive && tile.tileData
                                                    ? win.tileAccessibleName(tile.tileData, tile.isTileSelected) : ""
                                                Accessible.selectable: true
                                                Accessible.selected: tile.isTileSelected
                                                Accessible.focusable: true
                                                Accessible.focused: tile.isFocused
                                                Accessible.onPressAction: {
                                                    if (tile.flatIdx >= 0)
                                                        backend.openViewer(tile.flatIdx)
                                                }
                                                // A screen reader's focus action focuses the tile item:
                                                // make it the grid's focused photo, which keys act on.
                                                onActiveFocusChanged: {
                                                    if (activeFocus && tile.flatIdx >= 0) {
                                                        backend.setFocusedIndex(tile.flatIdx)
                                                        gridArea.forceActiveFocus()
                                                    }
                                                }

                                                Connections {
                                                    target: backend
                                                    enabled: tile.visible && tile.tileData !== null
                                                    function onAssetThumbReady(key) {
                                                        if (tile.compositeKey === key) {
                                                            if (tileImg.status === Image.Error || tileImg.status === Image.Null)
                                                                tile.thumbRetryRev += 1
                                                            if (!tileFallback.hasPreview)
                                                                tile.previewRetryRev += 1
                                                        }
                                                    }
                                                }

                                                // Reuse the cue loader: cached loads create no preview image
                                                // and issue no preview SQL while their sharp pixels arrive.
                                                Loader {
                                                    id: tileFallback
                                                    anchors.fill: parent
                                                    readonly property Image previewImage: item as Image
                                                    readonly property bool hasPreview: previewImage !== null && previewImage.status === Image.Ready
                                                        && (previewImage.implicitWidth > 1 || previewImage.implicitHeight > 1)
                                                    readonly property bool previewIsVideo: Boolean(tile.tileData && tile.tileData.isVideo)
                                                    readonly property string previewUrl: tile.tileData
                                                        ? "image://chitra/preview/" + encodeURIComponent(tile.compositeKey)
                                                            + "?r=" + encodeURIComponent(tile.tileData.thumbUrl)
                                                            + "&v=" + tile.previewRetryRev
                                                        : ""
                                                    active: Boolean(tile.tileData && (!tile.tileData.isVideo || tileImg.delayedLoad))
                                                        && tileImg.opacity < 1
                                                    sourceComponent: tileImg.delayedLoad ? gridPreviewPixels : gridPhotoCue
                                                }

                                                LoadingThumbnail {
                                                    id: tileImg
                                                    objectName: "tileThumbnail"
                                                    contentKey: tile.compositeKey
                                                    holdOnKeyChange: gridArea.reassigningTiles
                                                    anchors.fill: parent
                                                    animationAllowed: win.visible && !backend.viewerOpen && !gridList.moving
                                                        && rowDelegate.y + rowDelegate.height > gridList.contentY
                                                        && rowDelegate.y < gridList.contentY + gridList.height
                                                    fillMode: Image.PreserveAspectCrop
                                                    source: tile.tileData
                                                            ? (tile.tileData.thumbUrl + (tile.thumbRetryRev > 0 ? "&v=" + tile.thumbRetryRev : ""))
                                                            : ""
                                                    sourceSize: Qt.size(
                                                        gridArea.settledDecodePixels,
                                                        gridArea.settledDecodePixels
                                                    )
                                                }

                                                // Badges below are Loaders: most tiles show none, and a tile row creates a tile per column,
                                                // so creating only what is shown keeps resizes and new rows cheap (F0.8).

                                                // Subtle centered play indicator on blank video tiles while loading or on error
                                                Loader {
                                                    active: Boolean(tile.tileData && tile.tileData.isVideo)
                                                            && tileImg.status !== Image.Ready && !tileImg.retainTexture
                                                            && !tileFallback.hasPreview
                                                    anchors.centerIn: parent
                                                    sourceComponent: Rectangle {
                                                        width: 40
                                                        height: 40
                                                        radius: 20
                                                        color: "#66000000"

                                                        Label {
                                                            anchors.centerIn: parent
                                                            anchors.horizontalCenterOffset: 2
                                                            text: "▶"
                                                            font.pixelSize: 16
                                                            color: "#CCFFFFFF"
                                                        }
                                                    }
                                                }

                                                // Dual-ring focus / selection frame (inner dark contrast ring + outer accent border)
                                                Rectangle {
                                                    visible: tile.isFocused || tile.isTileSelected
                                                    anchors.fill: parent
                                                    anchors.margins: tile.isTileSelected ? 3 : 2
                                                    color: "transparent"
                                                    radius: Math.max(0, tile.radius - (tile.isTileSelected ? 3 : 2))
                                                    border.width: 1
                                                    border.color: "#CC000000"
                                                }

                                                Rectangle {
                                                    visible: tile.isFocused || tile.isTileSelected
                                                    anchors.fill: parent
                                                    color: "transparent"
                                                    radius: tile.radius
                                                    border.width: tile.isTileSelected ? 3 : 2
                                                    border.color: theme.accent
                                                }

                                                // Top-left corner: the accent dot on photos counted by the "new" badge, or in
                                                // Recently Deleted the days until iCloud removes the photo for good. No days
                                                // badge without a date iCloud gave that makes sense (deletedDaysLeft).
                                                Loader {
                                                    id: cornerBadge
                                                    readonly property bool inDeletedView: backend.activeView === "deleted"
                                                    readonly property int daysLeft: {
                                                        const _count = backend.deletedCount // re-read with the catalog
                                                        return inDeletedView && tile.compositeKey !== ""
                                                            ? backend.deletedDaysLeft(tile.compositeKey) : -1
                                                    }
                                                    active: inDeletedView ? daysLeft > 0 && gridArea.chromeTier >= 1
                                                                          : Boolean(tile.tileData && tile.tileData.isNew)
                                                    anchors.top: parent.top
                                                    anchors.left: parent.left
                                                    anchors.margins: gridArea.chromeTier === 2 ? (inDeletedView ? 5 : 6) : 4
                                                    sourceComponent: inDeletedView ? gridDaysLeftBadge : gridNewDot
                                                }

                                                // Multi-select checkmark badge
                                                Loader {
                                                    active: tile.isTileSelected
                                                    anchors.top: parent.top
                                                    anchors.right: parent.right
                                                    anchors.margins: gridArea.chromeTier === 2 ? 6 : 4
                                                    sourceComponent: Rectangle {
                                                        width: gridArea.chromeTier === 2 ? 20 : 16
                                                        height: width
                                                        radius: width / 2
                                                        color: theme.accent
                                                        Label {
                                                            anchors.centerIn: parent
                                                            text: "✓"
                                                            font.pixelSize: gridArea.chromeTier === 2 ? 12 : 10
                                                            font.bold: true
                                                            color: theme.accentForeground
                                                        }
                                                    }
                                                }

                                                // What kind of media it is; a plain photo says nothing. The items stay with the tile,
                                                // hidden and empty on a plain photo: made on demand, they were created anew for every
                                                // video and Live Photo a recycled tile came to show.
                                                Rectangle {
                                                    id: mediaOverlay
                                                    objectName: "tileMediaOverlay"
                                                    readonly property bool isVideo: Boolean(tile.tileData && tile.tileData.isVideo)
                                                    readonly property bool isLive: Boolean(tile.tileData && tile.tileData.isLivePhoto)
                                                    readonly property int hPad: gridArea.chromeTier === 2 ? 5 : 3
                                                    visible: isVideo || isLive
                                                    anchors.bottom: parent.bottom
                                                    anchors.left: parent.left
                                                    anchors.margins: gridArea.chromeTier === 2 ? 5 : (gridArea.chromeTier === 1 ? 4 : 3)
                                                    radius: Math.min(gridArea.tileRadius, theme.radius)
                                                    color: "#B3000000"
                                                    width: mediaGlyph.width + hPad * 2 + (kindLbl.visible ? kindLbl.implicitWidth + 4 : 0)
                                                    height: gridArea.chromeTier === 2 ? 18 : (gridArea.chromeTier === 1 ? 16 : 14)
                                                    // At compact/dense tile sizes it hides text so it never clips or collides with
                                                    // the corner heart.
                                                    Text {
                                                        id: mediaGlyph
                                                        objectName: "tileMediaGlyph"
                                                        anchors.left: parent.left
                                                        anchors.leftMargin: parent.hPad
                                                        anchors.verticalCenter: parent.verticalCenter
                                                        width: gridArea.chromeTier === 2 ? 14 : (gridArea.chromeTier === 1 ? 12 : 10)
                                                        height: width
                                                        text: mediaOverlay.isVideo ? "\ue001" : mediaOverlay.isLive ? "\ue000" : ""
                                                        font.family: mediaGlyphFont.name
                                                        font.pixelSize: width
                                                        color: "#FFFFFF"
                                                        horizontalAlignment: Text.AlignHCenter
                                                        verticalAlignment: Text.AlignVCenter
                                                        Accessible.ignored: true
                                                    }
                                                    Text {
                                                        id: kindLbl
                                                        objectName: "tileKindBadge"
                                                        // Compact tiles keep LIVE: the glyph alone only says "photo". Empty when not
                                                        // shown: every tile re-evaluates this on a column change, and hidden text is
                                                        // still laid out.
                                                        readonly property string badgeText: mediaOverlay.isVideo
                                                            ? (gridArea.chromeTier === 2 ? tile.tileData.durationText || "" : "")
                                                            : mediaOverlay.isLive && gridArea.chromeTier >= 1 ? gridArea.liveBadgeText : ""
                                                        visible: text.length > 0
                                                        anchors.left: mediaGlyph.right
                                                        anchors.leftMargin: 4
                                                        anchors.verticalCenter: parent.verticalCenter
                                                        text: badgeText
                                                        font.pixelSize: 10
                                                        font.bold: true
                                                        font.features: { "tnum": 1 }
                                                        color: "#FFFFFF"
                                                        Accessible.ignored: true
                                                    }
                                                }

                                                // One corner badge: a placeholder's upload state, or a favorite's heart
                                                // (a placeholder is never a favorite). Its components are shared by every
                                                // tile, so a tile without a badge costs one inactive Loader.
                                                TileCornerBadge {
                                                    uploadState: tile.tileData && tile.tileData.sourceId === "upload"
                                                        ? (backend.uploads.tileStates[tile.tileData.assetId] || "waiting") : ""
                                                    badgeSize: gridArea.chromeTier === 2 ? 20 : (gridArea.chromeTier === 1 ? 16 : 14)
                                                    active: uploadState !== "" || Boolean(tile.tileData && tile.tileData.isFavorite)
                                                    anchors.bottom: parent.bottom
                                                    anchors.right: parent.right
                                                    anchors.margins: gridArea.chromeTier === 2 ? 5 : (gridArea.chromeTier === 1 ? 4 : 3)
                                                    sourceComponent: uploadState !== "" ? tileUploadBadge : tileFavoriteBadge
                                                }

                                                // Drag-out (#2): a plain drag past the threshold drags this photo, or
                                                // the whole selection when it is selected. The backend downloads
                                                // what is missing and starts the system drag itself.
                                                DragHandler {
                                                    id: tileDrag
                                                    target: null
                                                    // A file waiting to upload is already on this computer.
                                                    enabled: !(tile.tileData && tile.tileData.sourceId === "upload")
                                                    onActiveChanged: {
                                                        if (active && tile.flatIdx >= 0) {
                                                            dragOutGhost.begin(tile.tileData ? tile.tileData.thumbUrl : "",
                                                                               centroid.scenePosition)
                                                            backend.beginDragOut(tile.flatIdx, theme.accent, theme.accentForeground)
                                                        } else if (!active) {
                                                            backend.endDragGesture()
                                                        }
                                                    }
                                                    onCentroidChanged: {
                                                        if (active)
                                                            dragOutGhost.moveTo(centroid.scenePosition)
                                                    }
                                                }

                                                MouseArea {
                                                    anchors.fill: parent
                                                    acceptedButtons: Qt.LeftButton | Qt.RightButton
                                                    onPressed: function(mouse) {
                                                        gridArea.forceActiveFocus(Qt.MouseFocusReason)
                                                        if (mouse.button === Qt.RightButton && tile.flatIdx >= 0) {
                                                            const pos = mapToItem(null, mouse.x, mouse.y)
                                                            win.openGridContextMenu(tile.flatIdx, pos.x, pos.y, false)
                                                            mouse.accepted = true
                                                        }
                                                    }
                                                    onClicked: function(mouse) {
                                                        if (mouse.button !== Qt.LeftButton || tile.flatIdx < 0)
                                                            return
                                                        gridArea.clickToggledKey = ""
                                                        if (mouse.modifiers & Qt.ShiftModifier) {
                                                            backend.selectRangeTo(tile.flatIdx)
                                                        } else if (mouse.modifiers & Qt.ControlModifier) {
                                                            backend.toggleSelected(tile.flatIdx)
                                                        } else if (backend.selectedCount > 0) {
                                                            backend.toggleSelected(tile.flatIdx)
                                                            gridArea.clickToggledKey = tile.compositeKey
                                                        }
                                                        backend.setFocusedIndex(tile.flatIdx)
                                                        // Clicking an already-focused tile after scrolling
                                                        // emits no focusChanged, but still selects its date.
                                                        gridArea.updateActiveMonthFromFocus()
                                                    }
                                                    onDoubleClicked: function(mouse) {
                                                        if (mouse.button !== Qt.LeftButton || tile.flatIdx < 0)
                                                            return
                                                        if (gridArea.clickToggledKey === tile.compositeKey)
                                                            backend.toggleSelected(tile.flatIdx)
                                                        gridArea.clickToggledKey = ""
                                                        backend.openViewer(tile.flatIdx)
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }

                            // Lazy-loaded Apple Photos-style compressed Years / Months views (zero cost in Days/All)
                            Loader {
                                id: compressedViewsLoader
                                objectName: "compressedViewsLoader"
                                active: gridArea.isCompressedView && backend.totalCount > 0
                                visible: active
                                anchors.fill: parent
                                opacity: gridArea.visualOpacity
                                transform: Scale {
                                    xScale: gridArea.visualScale
                                    yScale: gridArea.visualScale
                                    origin.x: gridArea.visualOriginX - gridViewportClip.x - compressedViewsLoader.x
                                    origin.y: gridArea.visualOriginY - gridViewportClip.y - compressedViewsLoader.y
                                }
                                source: "qrc:/CompressedViews.qml"
                                onLoaded: {
                                    const v = item
                                    if (!v)
                                        return
                                    v.granularity = Qt.binding(() => backend.gridGranularity)
                                    v.yearSummaries = Qt.binding(() => backend.yearSummaries)
                                    v.monthSummaries = Qt.binding(() => backend.monthSummaries)
                                    v.themeObj = Qt.binding(() => theme)
                                    v.languageKey = Qt.binding(() => translator.language)
                                    v.backendRef = Qt.binding(() => backend)
                                    v.openYearRequested.connect(function(year) {
                                        backend.recordNavigation()
                                        backend.gridGranularity = "months"
                                        Qt.callLater(() => {
                                            if (win.activeCompressedView)
                                                win.activeCompressedView.scrollToYear(year)
                                        })
                                    })
                                    v.openMonthRequested.connect(function(year, month) {
                                        backend.recordNavigation()
                                        backend.gridGranularity = "days"
                                        Qt.callLater(() => gridArea.jumpGridToYearMonth(year, month, ""))
                                    })
                                    v.userScroll.connect(() => gridArea.userScrollStarted())
                                    v.activeDateChanged.connect(function(year, month, label) {
                                        gridArea.activeYear = year
                                        gridArea.activeMonth = month
                                        gridArea.activeMonthLabel = label
                                        backend.noteViewportTop(-1, year, month)
                                    })
                                    v.controlWheelRequested.connect(gridArea.handleSceneControlWheel)
                                    Qt.callLater(() => v.syncActiveFromView())
                                }
                            }
                            } // end gridViewportClip

                            // Floating sticky date pill in dense All Photos view (no inline date headers)
                            Rectangle {
                                id: denseDatePill
                                objectName: "denseDatePill"
                                visible: backend.gridGranularity === "all" && backend.totalCount > 0 && gridArea.activeYear > 0
                                         && !win.rankedSearch
                                z: 10
                                anchors.top: parent.top
                                anchors.left: parent.left
                                anchors.topMargin: 10
                                anchors.leftMargin: 20
                                width: densePillLabel.implicitWidth + 22
                                height: 28
                                radius: 14
                                color: Qt.rgba(theme.background.r, theme.background.g, theme.background.b, 0.9)
                                border.width: 1
                                border.color: theme.colors.selection || theme.accent

                                Label {
                                    id: densePillLabel
                                    anchors.centerIn: parent
                                    text: {
                                        const _lang = translator.language
                                        return backend.rowModel.fullMonthLabel(gridArea.activeYear, gridArea.activeMonth)
                                    }
                                    font.pixelSize: 12
                                    font.bold: true
                                    color: theme.foreground
                                }
                            }

                            // Transient zero-chrome zoom HUD (Option D): wakes during pinch / Ctrl+Wheel / + - 0
                            // and fades away cleanly once settled.
                            Rectangle {
                                id: gridZoomHud
                                objectName: "gridZoomHud"
                                z: 14
                                anchors.top: parent.top
                                anchors.horizontalCenter: parent.horizontalCenter
                                anchors.topMargin: 10
                                width: zoomHudRow.implicitWidth + 20
                                height: 30
                                radius: 15
                                color: Qt.rgba(theme.background.r, theme.background.g, theme.background.b, 0.9)
                                border.width: 1
                                border.color: theme.colors.selection || theme.accent
                                opacity: gridArea.zoomHudVisible && backend.totalCount > 0 ? 1 : 0
                                visible: opacity > 0.01
                                Behavior on opacity { NumberAnimation { duration: 150; easing.type: Easing.OutCubic } }

                                RowLayout {
                                    id: zoomHudRow
                                    anchors.centerIn: parent
                                    spacing: 8

                                    Label {
                                        objectName: "gridZoomHudLabel"
                                        text: {
                                            const _lang = translator.language
                                            const g = backend.gridGranularity
                                            if (gridArea.detentProgress > 0.08 && gridArea.detentDirection < 0 && !gridArea.isCompressedView)
                                                return qsTr("→ Months")
                                            if (gridArea.detentProgress > 0.08 && g === "months")
                                                return gridArea.detentDirection < 0 ? qsTr("→ Years")
                                                    : (gridArea.lastGridMode === "all" ? qsTr("→ All Photos") : qsTr("→ Days"))
                                            if (gridArea.detentProgress > 0.08 && g === "years" && gridArea.detentDirection > 0)
                                                return qsTr("→ Months")
                                            if (g === "years")
                                                return qsTr("Years")
                                            if (g === "months")
                                                return qsTr("Months")
                                            return qsTr("%Ln columns", "", gridArea.computedColumns)
                                        }
                                        font.pixelSize: 12
                                        font.bold: true
                                        font.features: { "tnum": 1 }
                                        color: theme.foreground
                                    }

                                    Rectangle {
                                        visible: gridArea.detentProgress > 0.05
                                        Layout.preferredWidth: 42
                                        Layout.preferredHeight: 4
                                        radius: 2
                                        color: theme.colors.selection || theme.background
                                        clip: true
                                        Rectangle {
                                            anchors.left: parent.left
                                            anchors.top: parent.top
                                            anchors.bottom: parent.bottom
                                            width: Math.round(parent.width * Math.max(0, Math.min(1, gridArea.detentProgress)))
                                            radius: 2
                                            color: theme.accent
                                        }
                                    }

                                    Rectangle {
                                        id: zoomHudResetBtn
                                        objectName: "gridZoomHudReset"
                                        visible: gridArea.zoomIsCustom
                                        // Hidden (Auto again, or another view), it must not keep the keys.
                                        onVisibleChanged: if (!visible && activeFocus) gridArea.forceActiveFocus(Qt.OtherFocusReason)
                                        Layout.preferredHeight: 20
                                        Layout.preferredWidth: zoomResetLbl.implicitWidth + 12
                                        radius: 10
                                        activeFocusOnTab: true
                                        color: (zoomResetMouse.containsMouse || activeFocus) ? theme.accent : (theme.colors.selection || theme.background)
                                        border.width: activeFocus ? 2 : 0
                                        border.color: theme.foreground
                                        Accessible.role: Accessible.Button
                                        Accessible.name: qsTr("Reset")
                                        Accessible.focusable: true
                                        Accessible.onPressAction: gridArea.resetZoom()
                                        Keys.onReturnPressed: gridArea.resetZoom()
                                        Keys.onEnterPressed: gridArea.resetZoom()
                                        Keys.onSpacePressed: gridArea.resetZoom()
                                        onActiveFocusChanged: {
                                            if (activeFocus) {
                                                gridArea.zoomHudVisible = true
                                                zoomHudTimer.stop()
                                            } else if (gridArea.zoomHudVisible) {
                                                zoomHudTimer.restart()
                                            }
                                        }
                                        Label {
                                            id: zoomResetLbl
                                            anchors.centerIn: parent
                                            text: {
                                                const _lang = translator.language
                                                return qsTr("Reset")
                                            }
                                            font.pixelSize: 11
                                            font.bold: true
                                            color: (zoomResetMouse.containsMouse || zoomHudResetBtn.activeFocus) ? theme.accentForeground : theme.foreground
                                        }
                                        MouseArea {
                                            id: zoomResetMouse
                                            anchors.fill: parent
                                            hoverEnabled: true
                                            onClicked: gridArea.resetZoom()
                                            // Hover holds the HUD like focus does, so a click can't lose its target.
                                            onContainsMouseChanged: if (!containsMouse && gridArea.zoomHudVisible) zoomHudTimer.restart()
                                        }
                                    }
                                }
                            }

                            // All-in-one-page right timeline panel: Elastic Fisheye Ribbon (default) + 2D Heatmap toggle.
                            TimelineRail {
                                id: scrubberRail
                                onVisibleChanged: if (!visible && activeFocus) win.focusVisibleContent()
                                visible: gridArea.showTimeline
                                anchors.top: parent.top
                                anchors.bottom: parent.bottom
                                anchors.right: parent.right
                                z: 12
                                yearBuckets: backend.rowModel.yearBuckets
                                activeYear: gridArea.activeYear
                                activeMonth: gridArea.activeMonth
                                timelineStyle: backend.timelineStyle
                                heatmapPinned: backend.heatmapPinned
                                granularity: backend.gridGranularity
                                rightToLeft: win.rightToLeft
                                themeObj: theme
                                languageKey: translator.language

                                onJumpToYearMonthRequested: function(year, month, label) {
                                    // One history step per press or click, not per month dragged across.
                                    if (!scrubberRail.fisheyeDragging && !scrubberRail.heatmapDragging)
                                        backend.recordNavigation()
                                    if (gridArea.isCompressedView) {
                                        const generation = ++gridArea.jumpGeneration
                                        if (win.activeCompressedView)
                                            win.activeCompressedView.scrollToYearMonth(year, month)
                                        Qt.callLater(() => {
                                            if (generation === gridArea.jumpGeneration)
                                                scrubberRail.noteJumpSettled()
                                        })
                                    } else {
                                        gridArea.jumpGridToYearMonth(year, month, label)
                                    }
                                }
                                onJumpToYearRequested: function(year) {
                                    backend.recordNavigation()
                                    if (gridArea.isCompressedView) {
                                        const generation = ++gridArea.jumpGeneration
                                        if (win.activeCompressedView)
                                            win.activeCompressedView.scrollToYear(year)
                                        Qt.callLater(() => {
                                            if (generation === gridArea.jumpGeneration)
                                                scrubberRail.noteJumpSettled()
                                        })
                                    } else {
                                        gridArea.jumpGridToYear(year)
                                    }
                                }
                                onToggleStyleRequested: backend.toggleTimelineStyle()
                                onToggleHeatmapPinnedRequested: backend.heatmapPinned = !backend.heatmapPinned
                            }

                            Rectangle {
                                objectName: "libraryRemovalState"
                                visible: win.removingLibrary
                                anchors.fill: parent
                                z: 50
                                color: theme.background
                                // The photos below are on their way out: no clicks, no scrolling.
                                MouseArea {
                                    anchors.fill: parent
                                    acceptedButtons: Qt.LeftButton | Qt.RightButton | Qt.MiddleButton
                                    hoverEnabled: true
                                    onWheel: wheel => wheel.accepted = true
                                }
                                ColumnLayout {
                                    anchors.centerIn: parent
                                    width: Math.min(400, parent.width - 48)
                                    spacing: 14
                                    Label {
                                        Layout.fillWidth: true
                                        horizontalAlignment: Text.AlignHCenter
                                        wrapMode: Text.Wrap
                                        text: qsTr("Removing the library from this computer…")
                                        font.pixelSize: 20
                                        font.bold: true
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        horizontalAlignment: Text.AlignHCenter
                                        wrapMode: Text.Wrap
                                        color: theme.colors.muted || theme.foreground
                                        text: qsTr("Your photos stay in iCloud.")
                                    }
                                    Rectangle {
                                        id: removalTrack
                                        objectName: "libraryRemovalProgress"
                                        Layout.alignment: Qt.AlignHCenter
                                        implicitWidth: 260
                                        implicitHeight: 4
                                        color: theme.colors.selection
                                        Accessible.role: Accessible.ProgressBar
                                        Accessible.name: qsTr("Removing the library from this computer…")
                                        Rectangle {
                                            height: parent.height
                                            width: Math.round(removalTrack.width * backend.libraryRemovalPercent / 100)
                                            anchors.left: parent.left
                                            color: theme.accent
                                        }
                                    }
                                }
                            }

                            // A search without photos says why.
                            Loader {
                                id: searchStateLoader
                                objectName: "searchStateLoader"
                                active: win.inSearch && !backend.search.outdated && backend.totalCount === 0 && !backend.viewLoading && !win.removingLibrary
                                anchors.centerIn: parent
                                width: Math.min(440, parent.width - 48)
                                sourceComponent: SearchState {
                                    problem: backend.search.problem
                                    person: backend.search.problemPerson
                                    themeObj: theme
                                    languageKey: translator.language
                                    backendRef: backend
                                    onDiagnosticsRequested: debugDialog.open()
                                    onIndexRequested: kind => indexDialog.ask(kind)
                                }
                            }

                            // Kept while someone opened from it is on screen: going back is at once.
                            Loader {
                                id: peopleLoader
                                objectName: "peopleLoader"
                                active: false
                                visible: win.inPeople
                                anchors.fill: parent
                                source: "qrc:/PeopleView.qml"
                                Connections {
                                    target: backend
                                    function onViewChanged() {
                                        if (backend.activeView === "people")
                                            peopleLoader.active = true
                                        else if (backend.activeView !== "search")
                                            peopleLoader.active = false
                                    }
                                }
                                onLoaded: {
                                    const view = win.activePeopleView
                                    view.themeObj = Qt.binding(() => theme)
                                    view.languageKey = Qt.binding(() => translator.language)
                                    view.backendRef = backend
                                    view.people = backend.people
                                    view.indexRequested.connect(() => indexDialog.ask("faces"))
                                    view.personOpened.connect((id, name) => backend.openPerson(id, name))
                                }
                            }

                            // Empty state: never a blank pane.
                            ColumnLayout {
                                objectName: "emptyState"
                                visible: backend.totalCount === 0 && !win.removingLibrary && !win.inSearch && !win.inPeople
                                anchors.centerIn: parent
                                spacing: 14
                                width: Math.min(400, parent.width - 48)

                                Label {
                                    Layout.fillWidth: true
                                    horizontalAlignment: Text.AlignHCenter
                                    wrapMode: Text.Wrap
                                    text: win.viewLibrary === "shared" ? qsTr("No Shared Library photos here")
                                          : win.viewLibrary === "personal" ? qsTr("No Personal Library photos here")
                                          : backend.activeView === "album" ? qsTr("No photos in this album")
                                          : backend.activeView === "favorites" ? qsTr("No favorite photos yet")
                                          : backend.activeView === "recent" ? qsTr("No photos added in the last 30 days")
                                          : backend.activeView === "deletions" ? qsTr("No deletions to review")
                                          : backend.activeView === "deleted" ? qsTr("No recently deleted photos")
                                          : qsTr("No photos yet")
                                    font.pixelSize: 20
                                    font.bold: true
                                }

                                Label {
                                    objectName: "emptyHint"
                                    visible: win.signInAvailable
                                             || backend.authState === "sidecar_missing"
                                             || (backend.authState === "authenticated" && backend.syncBusy)
                                    Layout.fillWidth: true
                                    horizontalAlignment: Text.AlignHCenter
                                    wrapMode: Text.Wrap
                                    color: theme.colors.muted || theme.foreground
                                    text: {
                                        const _lang = translator.language
                                        if (backend.authState === "sidecar_missing")
                                            return qsTr("Could not find chitra-sync. Reinstall Chitra or set CHITRA_SYNC_BIN.")
                                        if (backend.authState === "authenticated")
                                            return backend.syncBusy
                                                ? qsTr("Syncing your library…")
                                                : qsTr("Photos matching this view will appear here.")
                                        return qsTr("Sign in to iCloud Photos to start browsing.")
                                    }
                                }

                                RowLayout {
                                    Layout.alignment: Qt.AlignHCenter
                                    spacing: 10

                                    PrimaryButton {
                                        id: emptySignInBtn
                                        objectName: "emptySignInButton"
                                        visible: win.signInAvailable
                                        text: backend.authState === "needs_2fa"
                                              ? qsTr("Enter Code")
                                              : (backend.authState === "adp_blocked"
                                                 ? qsTr("Retry")
                                                 : (backend.authState === "account_mismatch"
                                                    ? qsTr("Choose…")
                                                    : qsTr("Sign in to iCloud")))
                                        onClicked: win.openAuthentication()
                                    }

                                    PrimaryButton {
                                        objectName: "emptyShowBothButton"
                                        visible: win.viewLibrary !== "both"
                                        text: qsTr("Show Both Libraries")
                                        Keys.onReturnPressed: clicked()
                                        Keys.onEnterPressed: clicked()
                                        onClicked: backend.library = "both"
                                    }

                                    // Only on the signed-out start screen (#178): see Chitra first.
                                    SecondaryButton {
                                        objectName: "emptyDemoButton"
                                        visible: backend.authState === "needs_login" && backend.sampleLibraryAvailable
                                                 && backend.activeView === "all"
                                        text: qsTr("Explore Sample Library")
                                        Accessible.description: qsTr("Opens a sample library without signing in. Nothing in it is kept.")
                                        focusPolicy: Qt.StrongFocus
                                        Keys.onReturnPressed: clicked()
                                        Keys.onEnterPressed: clicked()
                                        onClicked: backend.exploreSampleLibrary()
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
                                anchors.leftMargin: 12 + win.sidebarButtonInset
                                anchors.rightMargin: 12
                                spacing: 10

                                SecondaryButton {
                                    id: viewerBack
                                    objectName: "viewerBackButton"
                                    text: win.backText(backend.backTarget)
                                    // Elides once the title has no room left to give, so a narrow
                                    // window never pushes the buttons on the far side out.
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 80
                                    Layout.maximumWidth: Math.min(240, Math.ceil(implicitWidth))
                                    Accessible.name: text
                                    onClicked: win.leaveViewer()
                                    contentItem: RowLayout {
                                        spacing: 6
                                        Text {
                                            text: win.rightToLeft ? win.glyphChevronRight : win.glyphChevronLeft
                                            font.family: mediaGlyphFont.name
                                            font.pixelSize: 12
                                            color: theme.foreground
                                            Accessible.ignored: true
                                        }
                                        Label {
                                            objectName: "viewerBackLabel"
                                            Layout.fillWidth: true
                                            textFormat: Text.PlainText
                                            text: viewerBack.text
                                            font: viewerBack.font
                                            elide: Text.ElideRight
                                        }
                                    }
                                }

                                // When and where, for everyone; the rest is behind Info (I).
                                ColumnLayout {
                                    id: viewerTitleBlock
                                    readonly property var info: backend.info.details.key === backend.viewerAsset.compositeKey
                                        ? backend.info.details : ({})
                                    Layout.fillWidth: true
                                    Layout.preferredWidth: 0
                                    spacing: 0

                                    Label {
                                        objectName: "viewerTitle"
                                        text: viewerTitleBlock.info.place || viewerTitleBlock.info.dateText
                                            || backend.viewerAsset.dateText || ""
                                        font.bold: true
                                        elide: Text.ElideRight
                                        Layout.fillWidth: true
                                    }
                                    Label {
                                        objectName: "viewerSubtitle"
                                        readonly property var i: viewerTitleBlock.info
                                        text: [i.place ? i.dateText : "", i.timeText].filter(p => !!p).join(" · ")
                                        visible: text !== ""
                                        font.pixelSize: 12
                                        color: theme.colors.muted || theme.foreground
                                        elide: Text.ElideRight
                                        Layout.fillWidth: true
                                    }
                                }

                                // What to do with the photo, as icons (Q48); More holds the rest.
                                RowLayout {
                                    spacing: 4

                                    IconButton {
                                        id: viewerFavoriteButton
                                        objectName: "viewerFavoriteButton"
                                        visible: backend.favoriteTarget.available
                                        enabled: backend.favoriteTarget.enabled
                                        opacity: 1 // no blink while a change is on its way to iCloud
                                        tintChecked: false // the filled heart says it
                                        contentItem: Item {
                                            HeartIcon {
                                                anchors.centerIn: parent
                                                filled: viewerFavoriteButton.checked
                                            }
                                        }
                                        checked: !!backend.viewerAsset.isFavorite
                                        focusPolicy: Qt.StrongFocus
                                        tip: checked ? qsTr("Remove from favorites") : qsTr("Add to favorites")
                                        Accessible.checkable: true
                                        Accessible.checked: checked
                                        ToolTip.text: tip + " (F)"
                                        onClicked: backend.toggleFavorite()
                                    }

                                    IconButton {
                                        objectName: "viewerCopyButton"
                                        glyph: win.glyphCopy
                                        tip: qsTr("Copy")
                                        ToolTip.text: tip + " (Ctrl+C)"
                                        onClicked: backend.copyAssetToClipboard(-1)
                                    }

                                    IconButton {
                                        objectName: "viewerExportButton"
                                        glyph: win.glyphExport
                                        tip: qsTr("Export Original…")
                                        ToolTip.text: tip + " (Ctrl+S)"
                                        onClicked: backend.exportCurrentOrSelected()
                                    }

                                    IconButton {
                                        objectName: "viewerInfoButton"
                                        glyph: win.glyphInfo
                                        tip: backend.info.open ? qsTr("Hide Info") : qsTr("Get Info")
                                        ToolTip.text: tip + " (I)"
                                        checked: backend.info.open
                                        onClicked: backend.info.toggle()
                                    }

                                    IconButton {
                                        id: viewerMoreButton
                                        objectName: "viewerMoreButton"
                                        glyph: win.glyphMore
                                        tip: qsTr("More")
                                        checked: photoContextMenu.opened && photoContextMenu.opener === viewerMoreButton
                                        Accessible.expandable: true
                                        Accessible.expanded: checked
                                        onClicked: win.toggleViewerMoreMenu(viewerMoreButton)
                                    }
                                }
                            }
                        }

                        // Viewer canvas. The still is a full-resolution pixel grid that fit, 100%
                        // and wheel zoom share; a region decode replaces the scaled display image
                        // once the gesture settles (#10).
                        Item {
                            id: viewerCanvas
                            objectName: "viewerCanvas"
                            focus: true
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            Accessible.role: Accessible.Graphic
                            Accessible.name: backend.viewerOpen && backend.viewerAsset.compositeKey
                                ? win.tileAccessibleName(backend.viewerAsset, false) : ""

                            Item {
                                id: viewerZoom
                                objectName: "viewerZoom"
                                anchors.fill: parent
                                anchors.margins: 16
                                clip: true
                                // A clip rarely has the still's exact shape, so the still would
                                // frame it. Opacity, not visible: gestures stay live.
                                opacity: win.activeVideoPlayer && win.activeVideoPlayer.showingFrame ? 0 : 1

                                readonly property int contentW: {
                                    const w = backend.viewerContentWidth
                                    if (w > 0)
                                        return w
                                    const aw = backend.viewerAsset.width || 0
                                    return aw > 0 ? aw : 1
                                }
                                readonly property int contentH: {
                                    const h = backend.viewerContentHeight
                                    if (h > 0)
                                        return h
                                    const ah = backend.viewerAsset.height || 0
                                    return ah > 0 ? ah : 1
                                }
                                readonly property real dpr: Math.max(0.1, Screen.devicePixelRatio)
                                readonly property real fitScale: (width < 2 || height < 2)
                                                                 ? 1
                                                                 : Math.min(width / contentW, height / contentH)
                                readonly property real oneToOne: 1 / dpr
                                readonly property real maxScale: Math.max(oneToOne * 8, fitScale * 4)
                                readonly property real panStepX: Math.max(24, width * 0.15)
                                readonly property real panStepY: Math.max(24, height * 0.15)
                                property real zoomScale: 1
                                property real originX: 0
                                property real originY: 0
                                property bool userZoomed: false
                                property bool detailReady: false
                                property int detailSlot: 0
                                property string photoKey: backend.viewerOpen
                                                          ? (backend.viewerAsset.compositeKey || "")
                                                          : ""
                                property int viewerImageRetryRev: 0
                                property int viewerThumbRetryRev: 0

                                readonly property bool needsFullRes: {
                                    const a = backend.viewerAsset
                                    if (!a || a.isEdited || a.isVideo)
                                        return false
                                    const dw = backend.viewerDisplayWidth
                                    if (dw <= 0 || contentW <= 0)
                                        return false
                                    return zoomScale * dpr > (dw / contentW) * 1.05
                                }

                                onPhotoKeyChanged: {
                                    viewerImageRetryRev = 0
                                    viewerThumbRetryRev = 0
                                    viewerThumb.loadedKey = ""
                                    viewerImage.loadedKey = ""
                                    resetToFit()
                                }
                                onWidthChanged: if (!userZoomed) resetToFit()
                                onHeightChanged: if (!userZoomed) resetToFit()
                                onContentWChanged: if (!userZoomed) resetToFit()
                                onContentHChanged: if (!userZoomed) resetToFit()
                                // Dimension handlers can run before this derived binding updates.
                                // Refit again with the final scale after an async size/orientation probe.
                                onFitScaleChanged: if (!userZoomed) resetToFit()
                                Component.onCompleted: resetToFit()

                                function clampPan() {
                                    // An overflowing axis never shows a gap past the photo's edge, and a
                                    // letterboxed one stays inside the viewport. Either way it is a clamp,
                                    // not a recentre, so the point under the cursor holds while zooming in
                                    // and an axis passes from letterboxed to overflowing without a jump.
                                    const sw = contentW * zoomScale
                                    const sh = contentH * zoomScale
                                    originX = Math.min(Math.max(0, width - sw), Math.max(Math.min(0, width - sw), originX))
                                    originY = Math.min(Math.max(0, height - sh), Math.max(Math.min(0, height - sh), originY))
                                }

                                function resetToFit() {
                                    zoomAnim.stop()
                                    applyFit()
                                }

                                function applyFit() {
                                    userZoomed = false
                                    zoomScale = fitScale
                                    originX = (width - contentW * zoomScale) / 2
                                    originY = (height - contentH * zoomScale) / 2
                                    clearDetail()
                                }

                                function zoomAt(sx, sy, next, allowBelowFit) {
                                    if (zoomScale <= 0)
                                        zoomScale = fitScale
                                    // A point in the letterbox is outside the photo. Zooming around it
                                    // pushes the photo off screen, so clamp onto the photo first.
                                    const imgLeft = originX
                                    const imgTop = originY
                                    const imgRight = originX + contentW * zoomScale
                                    const imgBottom = originY + contentH * zoomScale
                                    sx = Math.min(Math.max(sx, imgLeft), Math.max(imgLeft, imgRight - 1))
                                    sy = Math.min(Math.max(sy, imgTop), Math.max(imgTop, imgBottom - 1))
                                    const minScale = allowBelowFit ? Math.min(fitScale, oneToOne) : fitScale
                                    next = Math.min(maxScale, Math.max(minScale, next))
                                    if (!allowBelowFit && next <= fitScale * 1.001) {
                                        applyFit()
                                        return
                                    }
                                    const prev = zoomScale
                                    const cx = (sx - originX) / prev
                                    const cy = (sy - originY) / prev
                                    const sw = contentW * next
                                    const sh = contentH * next
                                    let ox = sx - cx * next
                                    let oy = sy - cy * next
                                    // Zooming out stays anchored at the cursor only as far as the photo
                                    // also closes in on centre in step with the scale, so it lands on
                                    // the fitted position instead of snapping there.
                                    if (next < prev && prev > fitScale) {
                                        const t = Math.max(0, (next - fitScale) / (prev - fitScale))
                                        const midX = (width - sw) / 2
                                        const midY = (height - sh) / 2
                                        const limX = Math.abs(originX - (width - contentW * prev) / 2) * t
                                        const limY = Math.abs(originY - (height - contentH * prev) / 2) * t
                                        ox = midX + Math.max(-limX, Math.min(limX, ox - midX))
                                        oy = midY + Math.max(-limY, Math.min(limY, oy - midY))
                                    }
                                    zoomScale = next
                                    originX = ox
                                    originY = oy
                                    // 100% of a photo smaller than the viewport is centered, not fitted.
                                    if (allowBelowFit) {
                                        if (sw <= width)
                                            originX = (width - sw) / 2
                                        if (sh <= height)
                                            originY = (height - sh) / 2
                                    }
                                    clampPan()
                                    userZoomed = zoomScale > fitScale * 1.01
                                    if (userZoomed)
                                        detailTimer.restart()
                                    else
                                        clearDetail()
                                }

                                // Wheel notches, keys and double-clicks glide to their scale. A step
                                // that lands mid-glide retargets it from the scale it was heading to,
                                // so a fast flick zooms as far as its notches add up to, smoothly.
                                property real animScale: 1
                                property real animX: 0
                                property real animY: 0
                                property bool animBelowFit: false
                                readonly property bool zoomAnimating: zoomAnim.running
                                readonly property real targetScale: zoomAnim.running ? zoomAnim.to : zoomScale

                                NumberAnimation {
                                    id: zoomAnim
                                    target: viewerZoom
                                    property: "animScale"
                                    duration: 140
                                    easing.type: Easing.OutCubic
                                }
                                onAnimScaleChanged: if (zoomAnim.running)
                                    zoomAt(animX, animY, animScale, animBelowFit)

                                function glideTo(sx, sy, next, allowBelowFit) {
                                    const minScale = allowBelowFit ? Math.min(fitScale, oneToOne) : fitScale
                                    next = Math.min(maxScale, Math.max(minScale, next))
                                    zoomAnim.stop()
                                    if (Math.abs(next - zoomScale) < 1e-6) {
                                        zoomAt(sx, sy, next, allowBelowFit)
                                        return
                                    }
                                    animX = sx
                                    animY = sy
                                    animBelowFit = allowBelowFit
                                    animScale = zoomScale
                                    zoomAnim.from = zoomScale
                                    zoomAnim.to = next
                                    zoomAnim.start()
                                }

                                function zoomBy(factor) {
                                    glideTo(width / 2, height / 2, targetScale * factor, false)
                                }

                                function zoomIn() { zoomBy(1.25) }
                                function zoomOut() { zoomBy(1 / 1.25) }
                                function zoomActual() { glideTo(width / 2, height / 2, oneToOne, true) }
                                function zoomToFit() { glideTo(width / 2, height / 2, fitScale, false) }

                                function toggleAt(sx, sy) {
                                    if (userZoomed)
                                        glideTo(sx, sy, fitScale, false)
                                    else
                                        glideTo(sx, sy, oneToOne, true)
                                }

                                function panBy(dx, dy) {
                                    if (!userZoomed)
                                        return
                                    if (contentW * zoomScale > width + 0.5)
                                        originX += dx
                                    if (contentH * zoomScale > height + 0.5)
                                        originY += dy
                                    clampPan()
                                    scheduleDetail()
                                }

                                function scheduleDetail() {
                                    detailTimer.restart()
                                }

                                // The visible part of the photo in content pixels, widened to whole
                                // pixels of the file the region is decoded from (tierW x tierH), so the
                                // decoded image lines up exactly with the base image under it.
                                function visibleRect(tierW, tierH) {
                                    const kx = tierW / contentW
                                    const ky = tierH / contentH
                                    const x0 = Math.max(0, Math.floor(-originX / zoomScale * kx))
                                    const y0 = Math.max(0, Math.floor(-originY / zoomScale * ky))
                                    const x1 = Math.min(tierW, Math.ceil((width - originX) / zoomScale * kx))
                                    const y1 = Math.min(tierH, Math.ceil((height - originY) / zoomScale * ky))
                                    return { x: x0 / kx, y: y0 / ky,
                                             w: Math.max(0, x1 - x0) / kx, h: Math.max(0, y1 - y0) / ky }
                                }

                                function regionUrl(tier, rect) {
                                    const key = backend.viewerAsset.compositeKey || ""
                                    if (!key)
                                        return ""
                                    return "image://chitra/region/" + encodeURIComponent(key)
                                        + "?s=" + tier
                                        + "&x=" + (rect.x / contentW).toFixed(7)
                                        + "&y=" + (rect.y / contentH).toFixed(7)
                                        + "&w=" + (rect.w / contentW).toFixed(7)
                                        + "&h=" + (rect.h / contentH).toFixed(7)
                                }

                                function clearDetail() {
                                    detailReady = false
                                    detailA.source = ""
                                    detailB.source = ""
                                    detailA.wanted = ""
                                    detailB.wanted = ""
                                }

                                function publishDetail() {
                                    if (!backend.viewerOpen || !userZoomed || win.viewerIsVideo) {
                                        clearDetail()
                                        return
                                    }
                                    if (needsFullRes && !backend.viewerOriginalReady && !backend.viewerOriginalFailed)
                                        backend.requestViewerOriginal()
                                    const tier = (needsFullRes && backend.viewerOriginalReady) ? "original" : "display"
                                    const original = tier === "original" || backend.viewerDisplayWidth <= 0
                                    const rect = visibleRect(original ? contentW : backend.viewerDisplayWidth,
                                                             original ? contentH : backend.viewerDisplayHeight)
                                    if (rect.w < 1 || rect.h < 1)
                                        return
                                    const url = regionUrl(tier, rect)
                                    const out = Qt.size(
                                        Math.max(1, Math.ceil(rect.w * zoomScale * dpr)),
                                        Math.max(1, Math.ceil(rect.h * zoomScale * dpr)))
                                    // Already showing exactly this region.
                                    const showingA = detailSlot === 0 && String(detailA.source) === url
                                            && detailA.status === Image.Ready
                                            && detailA.outSize.width === out.width && detailA.outSize.height === out.height
                                    const showingB = detailSlot === 1 && String(detailB.source) === url
                                            && detailB.status === Image.Ready
                                            && detailB.outSize.width === out.width && detailB.outSize.height === out.height
                                    if (detailReady && (showingA || showingB))
                                        return
                                    // The hidden buffer loads the new region; the other stays up until it is ready.
                                    if (detailSlot === 0)
                                        loadDetail(detailB, 1, url, rect, out)
                                    else
                                        loadDetail(detailA, 0, url, rect, out)
                                }

                                function loadDetail(img, slotIndex, url, rect, out) {
                                    img.cx = rect.x
                                    img.cy = rect.y
                                    img.cw = rect.w
                                    img.ch = rect.h
                                    img.outSize = out
                                    if (String(img.source) === url && img.status === Image.Ready) {
                                        detailSlot = slotIndex
                                        detailReady = true
                                        return
                                    }
                                    img.wanted = url
                                    img.source = url
                                }

                                Connections {
                                    target: backend
                                    function onViewerOriginalChanged() {
                                        if (viewerZoom.userZoomed && backend.viewerOriginalReady)
                                            viewerZoom.scheduleDetail()
                                    }
                                }

                                function noteDetailReady(slotIndex) {
                                    const readyA = slotIndex === 0 && detailA.status === Image.Ready
                                            && detailA.wanted !== "" && String(detailA.source) === detailA.wanted
                                    const readyB = slotIndex === 1 && detailB.status === Image.Ready
                                            && detailB.wanted !== "" && String(detailB.source) === detailB.wanted
                                    if (!readyA && !readyB)
                                        return
                                    detailSlot = slotIndex
                                    detailReady = true
                                    // Free the slot that was showing: two screen-sized detail
                                    // images would double the zoom's memory (#10).
                                    if (slotIndex === 0) {
                                        detailB.wanted = ""
                                        detailB.source = ""
                                    } else {
                                        detailA.wanted = ""
                                        detailA.source = ""
                                    }
                                }

                                Timer {
                                    id: detailTimer
                                    interval: 90
                                    repeat: false
                                    onTriggered: viewerZoom.publishDetail()
                                }

                                Image {
                                    id: viewerThumb
                                    objectName: "viewerThumb"
                                    property string loadedKey: ""
                                    readonly property url expectedSource: backend.viewerOpen && !backend.slideshowRunning && backend.viewerAsset.thumbUrl
                                            ? (backend.viewerAsset.thumbUrl
                                               + (viewerZoom.viewerThumbRetryRev > 0 ? "&v=" + viewerZoom.viewerThumbRetryRev : ""))
                                            : ""
                                    x: viewerZoom.originX
                                    y: viewerZoom.originY
                                    width: viewerZoom.contentW
                                    height: viewerZoom.contentH
                                    scale: viewerZoom.zoomScale
                                    transformOrigin: Item.TopLeft
                                    visible: backend.viewerOpen && !viewerImage.showingCurrent
                                             && loadedKey !== "" && loadedKey === viewerZoom.photoKey
                                    asynchronous: true
                                    cache: false
                                    fillMode: Image.PreserveAspectFit
                                    source: expectedSource
                                    onStatusChanged: {
                                        if (status === Image.Ready && expectedSource.toString() !== ""
                                                && source.toString() === expectedSource.toString()
                                                && viewerZoom.photoKey !== "")
                                            loadedKey = viewerZoom.photoKey
                                        else if (status === Image.Error || status === Image.Null)
                                            loadedKey = ""
                                    }
                                }

                                Image {
                                    id: viewerImage
                                    objectName: "viewerImage"
                                    property string loadedKey: ""
                                    // A slideshow draws the photo itself: don't decode it twice.
                                    readonly property url expectedSource: backend.viewerOpen && !backend.slideshowRunning && backend.viewerAsset.displayUrl
                                            ? (backend.viewerAsset.displayUrl
                                               + (viewerZoom.viewerImageRetryRev > 0 ? "&v=" + viewerZoom.viewerImageRetryRev : ""))
                                            : ""
                                    readonly property bool showingCurrent: backend.viewerOpen
                                            && loadedKey !== "" && loadedKey === viewerZoom.photoKey
                                            && status !== Image.Error
                                    x: viewerZoom.originX
                                    y: viewerZoom.originY
                                    width: viewerZoom.contentW
                                    height: viewerZoom.contentH
                                    scale: viewerZoom.zoomScale
                                    transformOrigin: Item.TopLeft
                                    visible: showingCurrent
                                    asynchronous: true
                                    cache: false
                                    fillMode: Image.PreserveAspectFit
                                    source: expectedSource
                                    sourceSize: Qt.size(
                                        Math.max(1, Math.ceil(viewerZoom.width * viewerZoom.dpr)),
                                        Math.max(1, Math.ceil(viewerZoom.height * viewerZoom.dpr))
                                    )
                                    onStatusChanged: {
                                        if (status === Image.Ready && expectedSource.toString() !== ""
                                                && source.toString() === expectedSource.toString()
                                                && viewerZoom.photoKey !== "")
                                            loadedKey = viewerZoom.photoKey
                                        else if (status === Image.Error || status === Image.Null)
                                            loadedKey = ""
                                    }
                                }

                                Image {
                                    id: detailA
                                    objectName: "viewerDetailA"
                                    property real cx: 0
                                    property real cy: 0
                                    property real cw: 0
                                    property real ch: 0
                                    property string wanted: ""
                                    property size outSize: Qt.size(1, 1)
                                    asynchronous: true
                                    cache: false
                                    fillMode: Image.Stretch
                                    z: 1
                                    x: viewerZoom.originX + cx * viewerZoom.zoomScale
                                    y: viewerZoom.originY + cy * viewerZoom.zoomScale
                                    width: Math.max(1, cw * viewerZoom.zoomScale)
                                    height: Math.max(1, ch * viewerZoom.zoomScale)
                                    sourceSize: outSize
                                    visible: viewerZoom.detailSlot === 0 && status === Image.Ready && wanted !== ""
                                    onStatusChanged: viewerZoom.noteDetailReady(0)
                                }
                                Image {
                                    id: detailB
                                    objectName: "viewerDetailB"
                                    property real cx: 0
                                    property real cy: 0
                                    property real cw: 0
                                    property real ch: 0
                                    property string wanted: ""
                                    property size outSize: Qt.size(1, 1)
                                    asynchronous: true
                                    cache: false
                                    fillMode: Image.Stretch
                                    z: 1
                                    x: viewerZoom.originX + cx * viewerZoom.zoomScale
                                    y: viewerZoom.originY + cy * viewerZoom.zoomScale
                                    width: Math.max(1, cw * viewerZoom.zoomScale)
                                    height: Math.max(1, ch * viewerZoom.zoomScale)
                                    sourceSize: outSize
                                    visible: viewerZoom.detailSlot === 1 && status === Image.Ready && wanted !== ""
                                    onStatusChanged: viewerZoom.noteDetailReady(1)
                                }

                                Rectangle {
                                    objectName: "viewerZoomLabel"
                                    visible: viewerZoom.userZoomed
                                    anchors.horizontalCenter: parent.horizontalCenter
                                    anchors.bottom: parent.bottom
                                    anchors.bottomMargin: 8
                                    z: 4
                                    width: zoomPct.implicitWidth + 16
                                    height: 26
                                    radius: Math.max(4, Math.min(8, theme.radius))
                                    color: theme.colors.lighter_background || theme.background
                                    border.width: 1
                                    border.color: theme.colors.selection || theme.accent
                                    Label {
                                        id: zoomPct
                                        anchors.centerIn: parent
                                        font.pixelSize: 12
                                        color: theme.foreground
                                        //: Viewer zoom level, e.g. "150%"
                                        text: qsTr("%1%").arg(Math.round(viewerZoom.zoomScale / viewerZoom.oneToOne * 100))
                                    }
                                }

                                // MouseArea, not WheelHandler: the handler's event position is not in
                                // this item's coordinates, so the point under the cursor would drift.
                                MouseArea {
                                    objectName: "viewerWheel"
                                    anchors.fill: parent
                                    acceptedButtons: Qt.NoButton
                                    enabled: backend.viewerOpen && !win.viewerIsVideo
                                    onWheel: function(wheel) {
                                        // A Wayland wheel notch also carries a small pixelDelta (~15 px), so
                                        // tell a touchpad by its scroll phase, as WheelScroller does.
                                        let factor = 1
                                        if (wheel.phase !== Qt.NoScrollPhase && wheel.pixelDelta.y !== 0)
                                            factor = Math.pow(1.0018, wheel.pixelDelta.y)
                                        else if (wheel.phase === Qt.NoScrollPhase && wheel.angleDelta.y !== 0)
                                            factor = Math.pow(1.25, wheel.angleDelta.y / 120)
                                        else
                                            return
                                        // A touchpad streams many small steps: follow it directly. A
                                        // mouse notch glides, adding up with notches still in flight.
                                        if (factor !== 1 && wheel.phase !== Qt.NoScrollPhase) {
                                            zoomAnim.stop()
                                            viewerZoom.zoomAt(wheel.x, wheel.y, viewerZoom.zoomScale * factor, false)
                                        } else {
                                            viewerZoom.glideTo(wheel.x, wheel.y, viewerZoom.targetScale * factor, false)
                                        }
                                        wheel.accepted = true
                                    }
                                }

                                TapHandler {
                                    enabled: backend.viewerOpen && !win.viewerIsVideo
                                    acceptedButtons: Qt.LeftButton
                                    onDoubleTapped: function(eventPoint) {
                                        viewerZoom.toggleAt(eventPoint.position.x, eventPoint.position.y)
                                    }
                                }

                                FingerPinchHandler {
                                    id: viewerPinch
                                    enabled: backend.viewerOpen && !win.viewerIsVideo
                                    property real startScale: 1
                                    onActiveChanged: {
                                        if (active) {
                                            zoomAnim.stop()
                                            startScale = viewerZoom.zoomScale
                                        }
                                        else
                                            viewerZoom.scheduleDetail()
                                    }
                                    onFingerScaleChanged: {
                                        if (active)
                                            viewerZoom.zoomAt(centroid.position.x, centroid.position.y,
                                                              startScale * fingerScale, false)
                                    }
                                }
                            }

                            // Lazy-loaded QtMultimedia video / Live Photo player (zero startup/idle cost).
                            Loader {
                                id: videoPlayerLoader
                                objectName: "videoPlayerLoader"
                                anchors.fill: parent
                                anchors.margins: 16
                                active: backend.viewerOpen
                                        && backend.viewerMediaUrl !== ""
                                        && (win.viewerIsVideo || (win.viewerIsLivePhoto && backend.viewerLivePlaying))
                                source: "qrc:/VideoPlayerView.qml"
                                onStatusChanged: {
                                    if (status === Loader.Error)
                                        backend.reportPlaybackError("")
                                }
                                onLoaded: {
                                    const p = win.activeVideoPlayer
                                    if (!p)
                                        return
                                    win.sampleVideoMute(true)
                                    p.mediaSource = Qt.binding(() => backend.viewerMediaUrl)
                                    p.livePhotoMode = Qt.binding(() => win.viewerIsLivePhoto)
                                    p.muted = Qt.binding(() => win.videoMuted)
                                    p.surfaceColor = Qt.binding(() => theme.colors.lighter_background || theme.background)
                                    p.foregroundColor = Qt.binding(() => theme.foreground)
                                    p.accentColor = Qt.binding(() => theme.accent)
                                    p.accentForegroundColor = Qt.binding(() => theme.accentForeground)
                                    p.mutedColor = Qt.binding(() => theme.colors.muted || theme.foreground)
                                    p.borderColor = Qt.binding(() => theme.colors.selection || theme.foreground)
                                    p.cornerRadius = Qt.binding(() => theme.radius)
                                    p.livePlaybackFinished.connect(() => backend.stopLivePhotoPlayback())
                                    p.livePlaybackFailed.connect(err => backend.reportPlaybackError(err))
                                    p.playbackFailed.connect(() => backend.fallbackViewerStream())
                                    p.muteRequested.connect(m => { win.setVideoMuted(m) })
                                }
                            }

                            // Press-and-hold anywhere on a Live Photo still to play its motion clip.
                            MouseArea {
                                id: viewerLiveHoldArea
                                objectName: "viewerLiveHoldArea"
                                anchors.fill: parent
                                enabled: win.viewerIsLivePhoto && !viewerZoom.userZoomed
                                pressAndHoldInterval: 220
                                property bool holdingLive: false
                                onPressAndHold: {
                                    holdingLive = true
                                    backend.startLivePhotoPlayback()
                                }
                                onReleased: {
                                    if (holdingLive) {
                                        holdingLive = false
                                        backend.stopLivePhotoPlayback()
                                    }
                                }
                                onCanceled: {
                                    if (holdingLive) {
                                        holdingLive = false
                                        backend.stopLivePhotoPlayback()
                                    }
                                }
                            }

                            // Right-click anywhere in the viewer canvas opens the photo context menu.
                            // Only accepts RightButton so left-button zoom, pan, Live Photo hold, and video clicks pass through.
                            MouseArea {
                                id: viewerContextArea
                                objectName: "viewerContextArea"
                                anchors.fill: parent
                                z: 4
                                acceptedButtons: Qt.RightButton
                                enabled: backend.viewerOpen
                                onPressed: function(mouse) {
                                    if (mouse.button === Qt.RightButton) {
                                        const pos = mapToItem(null, mouse.x, mouse.y)
                                        win.openViewerContextMenu(pos.x, pos.y, false)
                                        mouse.accepted = true
                                    }
                                }
                            }

                            // Interactive Live Photo badge in the viewer corner (click or Shift+Space to play).
                            Button {
                                id: viewerLiveBtn
                                objectName: "viewerLiveButton"
                                visible: win.viewerIsLivePhoto
                                anchors.top: parent.top
                                anchors.left: parent.left
                                anchors.margins: 24
                                z: 5
                                implicitHeight: 30
                                leftPadding: 10
                                rightPadding: 10
                                focusPolicy: Qt.NoFocus
                                Accessible.role: Accessible.Button
                                Accessible.name: backend.viewerLivePlaying
                                                 ? qsTr("Stop Live Photo")
                                                 : qsTr("Play Live Photo")
                                onClicked: backend.toggleLivePhotoPlayback()
                                background: Rectangle {
                                    radius: Math.max(4, Math.min(8, theme.radius))
                                    color: backend.viewerLivePlaying
                                           ? theme.accent
                                           : (viewerLiveBtn.hovered ? "#CC000000" : "#99000000")
                                    border.color: backend.viewerLivePlaying ? theme.accent : "#55FFFFFF"
                                    border.width: 1
                                }
                                contentItem: Label {
                                    text: qsTr("LIVE")
                                    font.pixelSize: 11
                                    font.bold: true
                                    color: backend.viewerLivePlaying ? theme.accentForeground : "#FFFFFF"
                                    horizontalAlignment: Text.AlignHCenter
                                    verticalAlignment: Text.AlignVCenter
                                }
                            }

                            // Quiet bottom-trailing corner status for all viewer loading, buffering,
                            // full-resolution and error states (Q25 / #177). At most one status is shown.
                            Rectangle {
                                id: viewerMediaStatusPill
                                objectName: "viewerMediaStatusPill"

                                readonly property string currentKey: viewerZoom.photoKey
                                readonly property bool videoPlaybackErrored: win.viewerIsVideo && !win.viewerIsLivePhoto
                                    && Boolean(win.activeVideoPlayer) && win.activeVideoPlayer.hasError
                                readonly property bool videoBufferingActive: win.viewerIsVideo && !win.viewerIsLivePhoto
                                    && Boolean(win.activeVideoPlayer) && win.activeVideoPlayer.showBuffering
                                    && !win.activeVideoPlayer.hasError
                                readonly property bool originalLoadingActive: !win.viewerIsVideo
                                    && viewerZoom.userZoomed && viewerZoom.needsFullRes
                                    && backend.viewerOriginalLoading
                                readonly property bool photoLoadingActive: !win.viewerIsVideo
                                    && viewerImage.status === Image.Loading && !viewerImage.showingCurrent
                                readonly property bool photoErrorActive: !win.viewerIsVideo
                                    && viewerImage.status === Image.Error

                                readonly property string rawState: {
                                    if (!backend.viewerOpen || currentKey === "")
                                        return ""
                                    if ((win.viewerIsVideo || win.viewerIsLivePhoto) && !backend.viewerMediaLoading
                                            && backend.viewerMediaError !== "")
                                        return "media_error"
                                    if (videoPlaybackErrored)
                                        return "playback_error"
                                    if (photoErrorActive)
                                        return "photo_error"
                                    if ((win.viewerIsVideo || win.viewerIsLivePhoto) && backend.viewerMediaLoading)
                                        return "media_loading"
                                    if (videoBufferingActive)
                                        return "video_buffering"
                                    if (originalLoadingActive)
                                        return "original_loading"
                                    if (photoLoadingActive)
                                        return "photo_loading"
                                    return ""
                                }

                                readonly property bool isImmediateState: rawState === "media_error"
                                    || rawState === "playback_error" || rawState === "photo_error"
                                    || rawState === "video_buffering"
                                readonly property bool isTransientState: rawState === "media_loading"
                                    || rawState === "original_loading" || rawState === "photo_loading"

                                property string graceKey: ""
                                property string graceState: ""
                                property bool graceReady: false

                                function syncGrace() {
                                    const transient = rawState === "media_loading"
                                        || rawState === "original_loading" || rawState === "photo_loading"
                                    if (!backend.viewerOpen || currentKey === "" || !transient) {
                                        viewerStatusGraceTimer.stop()
                                        graceKey = ""
                                        graceState = ""
                                        graceReady = false
                                        return
                                    }
                                    if (graceKey === currentKey && graceState === rawState)
                                        return
                                    viewerStatusGraceTimer.stop()
                                    graceKey = currentKey
                                    graceState = rawState
                                    graceReady = false
                                    viewerStatusGraceTimer.restart()
                                }

                                onCurrentKeyChanged: syncGrace()
                                onRawStateChanged: syncGrace()
                                onIsTransientStateChanged: syncGrace()

                                Connections {
                                    target: backend
                                    function onViewerChanged() {
                                        viewerMediaStatusPill.syncGrace()
                                    }
                                }

                                Timer {
                                    id: viewerStatusGraceTimer
                                    objectName: "viewerStatusGraceTimer"
                                    interval: 300
                                    repeat: false
                                    onTriggered: {
                                        if (backend.viewerOpen
                                                && viewerMediaStatusPill.currentKey !== ""
                                                && viewerMediaStatusPill.currentKey === viewerMediaStatusPill.graceKey
                                                && viewerMediaStatusPill.rawState === viewerMediaStatusPill.graceState
                                                && viewerMediaStatusPill.isTransientState) {
                                            viewerMediaStatusPill.graceReady = true
                                        }
                                    }
                                }

                                readonly property string visibleState: {
                                    if (!backend.viewerOpen || currentKey === "")
                                        return ""
                                    if (isImmediateState)
                                        return rawState
                                    if (isTransientState && graceReady && graceKey === currentKey && graceState === rawState)
                                        return rawState
                                    return ""
                                }
                                readonly property bool isError: visibleState === "media_error"
                                    || visibleState === "playback_error" || visibleState === "photo_error"
                                readonly property bool isLoading: visibleState === "media_loading"
                                    || visibleState === "video_buffering" || visibleState === "original_loading"
                                    || visibleState === "photo_loading"
                                readonly property bool canRetry: isError

                                readonly property string accessibleStateText: {
                                    const _lang = translator.language
                                    switch (visibleState) {
                                    case "media_error":
                                        return backend.viewerMediaError !== "" ? backend.viewerMediaError : qsTr("Could not load video.")
                                    case "playback_error":
                                        return (win.activeVideoPlayer && win.activeVideoPlayer.playbackError !== "")
                                               ? qsTr("Playback error: %1").arg(win.activeVideoPlayer.playbackError)
                                               : qsTr("Could not play this video.")
                                    case "photo_error":
                                        return backend.viewerImageError !== "" ? backend.viewerImageError : qsTr("Could not load photo.")
                                    case "media_loading":
                                        return win.viewerIsLivePhoto ? qsTr("Loading Live Photo…") : qsTr("Downloading video…")
                                    case "video_buffering":
                                        return qsTr("Buffering…")
                                    case "original_loading":
                                        return qsTr("Loading full resolution…")
                                    case "photo_loading":
                                        return qsTr("Loading photo…")
                                    default:
                                        return ""
                                    }
                                }

                                function retryCurrent() {
                                    if (visibleState === "photo_error") {
                                        backend.clearViewerImageError()
                                        viewerZoom.viewerImageRetryRev += 1
                                        if (viewerThumb.status === Image.Error)
                                            viewerZoom.viewerThumbRetryRev += 1
                                    } else if (visibleState === "media_error" || visibleState === "playback_error") {
                                        backend.retryViewerMedia()
                                    }
                                }

                                onVisibleStateChanged: {
                                    if (visibleState !== "" && accessibleStateText !== "")
                                        Accessible.announce(accessibleStateText, Accessible.Polite)
                                }

                                visible: visibleState !== ""
                                anchors.right: parent.right
                                anchors.rightMargin: 16
                                anchors.bottom: parent.bottom
                                anchors.bottomMargin: win.viewerIsVideo
                                                      ? 90
                                                      : (viewerZoom.userZoomed && width > Math.max(0, (viewerCanvas.width - 96) / 2)
                                                         ? 58 : 16)
                                z: 6
                                readonly property real maxStatusWidth: Math.max(120, Math.min(400, viewerCanvas.width - 32))
                                width: Math.min(maxStatusWidth, Math.ceil(mediaStatusRow.implicitWidth + 20))
                                height: Math.max(32, Math.ceil(mediaStatusRow.implicitHeight + 12))
                                radius: Math.max(6, Math.min(10, theme.radius + 2))
                                color: theme.colors.lighter_background || theme.background
                                border.width: 1
                                border.color: isError
                                              ? (theme.colors.red || theme.accent)
                                              : (theme.colors.selection || theme.accent)
                                Accessible.role: Accessible.StatusBar
                                Accessible.name: accessibleStateText

                                RowLayout {
                                    id: mediaStatusRow
                                    anchors.fill: parent
                                    anchors.leftMargin: 10
                                    anchors.rightMargin: 10
                                    anchors.topMargin: 6
                                    anchors.bottomMargin: 6
                                    spacing: 8

                                    BusyIndicator {
                                        id: viewerMediaSpinner
                                        objectName: "viewerMediaSpinner"
                                        visible: viewerMediaStatusPill.isLoading
                                        running: viewerMediaStatusPill.visible && viewerMediaStatusPill.isLoading
                                        padding: 0
                                        implicitWidth: 16
                                        implicitHeight: 16
                                        Layout.preferredWidth: 16
                                        Layout.preferredHeight: 16
                                        Layout.alignment: Qt.AlignVCenter
                                    }

                                    Label {
                                        id: viewerMediaStatusLabel
                                        objectName: "viewerMediaStatusLabel"
                                        Layout.fillWidth: true
                                        Layout.alignment: Qt.AlignVCenter
                                        font.pixelSize: 12
                                        textFormat: Text.PlainText
                                        wrapMode: viewerMediaStatusPill.isError ? Text.Wrap : Text.NoWrap
                                        maximumLineCount: viewerMediaStatusPill.isError ? 3 : 1
                                        elide: Text.ElideRight
                                        color: viewerMediaStatusPill.isError
                                               ? (theme.light
                                                  ? Qt.darker(theme.colors.red || theme.foreground, 1.5)
                                                  : (theme.colors.red || theme.foreground))
                                               : theme.foreground
                                        text: {
                                            const _lang = translator.language
                                            if (viewerMediaStatusPill.visibleState === "media_loading" && !win.viewerIsLivePhoto) {
                                                if (backend.viewerMediaTotalMb > 0.05) {
                                                    return qsTr("Downloading video… %1 / %2 MB")
                                                        .arg(backend.viewerMediaReceivedMb.toLocaleString(Qt.locale(), 'f', 1))
                                                        .arg(backend.viewerMediaTotalMb.toLocaleString(Qt.locale(), 'f', 1))
                                                }
                                                if (backend.viewerMediaReceivedMb > 0.05) {
                                                    return qsTr("Downloading video… %1 MB")
                                                        .arg(backend.viewerMediaReceivedMb.toLocaleString(Qt.locale(), 'f', 1))
                                                }
                                            }
                                            return viewerMediaStatusPill.accessibleStateText
                                        }
                                    }

                                    SecondaryButton {
                                        id: viewerMediaRetryButton
                                        objectName: "viewerMediaRetryButton"
                                        visible: viewerMediaStatusPill.canRetry
                                        Layout.alignment: Qt.AlignVCenter
                                        implicitHeight: 26
                                        leftPadding: 10
                                        rightPadding: 10
                                        font.pixelSize: 12
                                        focusPolicy: Qt.TabFocus
                                        Accessible.role: Accessible.Button
                                        Accessible.name: qsTr("Retry")
                                        text: qsTr("Retry")
                                        Keys.onReturnPressed: clicked()
                                        Keys.onEnterPressed: clicked()
                                        onVisibleChanged: {
                                            if (!visible && activeFocus && backend.viewerOpen)
                                                viewerCanvas.forceActiveFocus(Qt.TabFocusReason)
                                        }
                                        onClicked: viewerMediaStatusPill.retryCurrent()
                                    }
                                }
                            }

                            DragHandler {
                                id: viewerDrag
                                target: null
                                property point dragLast: Qt.point(0, 0)
                                property bool draggingOut: false
                                onActiveChanged: {
                                    if (active) {
                                        dragLast = centroid.scenePosition
                                        draggingOut = !viewerZoom.userZoomed
                                        if (draggingOut) {
                                            dragOutGhost.begin(backend.viewerAsset.thumbUrl || "", centroid.scenePosition)
                                            backend.beginDragOut(-1, theme.accent, theme.accentForeground)
                                        }
                                    } else {
                                        if (draggingOut) {
                                            draggingOut = false
                                            backend.endDragGesture()
                                        } else if (viewerZoom.userZoomed) {
                                            viewerZoom.scheduleDetail()
                                        }
                                    }
                                }
                                onCentroidChanged: {
                                    if (!active)
                                        return
                                    const p = centroid.scenePosition
                                    if (viewerZoom.userZoomed)
                                        viewerZoom.panBy(p.x - dragLast.x, p.y - dragLast.y)
                                    else if (draggingOut)
                                        dragOutGhost.moveTo(p)
                                    dragLast = p
                                }
                            }

                            Button {
                                id: prevBtn
                                objectName: "viewerPrevButton"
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
                                objectName: "viewerNextButton"
                                anchors.right: parent.right
                                anchors.verticalCenter: parent.verticalCenter
                                anchors.rightMargin: 16
                                visible: backend.viewerIndex >= 0 && backend.viewerIndex < backend.viewerTotalCount - 1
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

                // Page 2: Places (Interactive Clustered Photo Map — lazy-loaded via Loader)
                Item {
                    id: mapPage
                    objectName: "mapPage"

                    Loader {
                        id: mapViewLoader
                        objectName: "mapViewLoader"
                        anchors.fill: parent
                        active: backend.activeView === "map"
                        source: "qrc:/MapView.qml"
                        onLoaded: {
                            const m = win.activeMapView
                            if (!m)
                                return
                            m.controller = Qt.binding(() => backend.mapController)
                            m.backendRef = Qt.binding(() => backend)
                            m.backgroundColor = Qt.binding(() => theme.background)
                            m.surfaceColor = Qt.binding(() => theme.colors.lighter_background || theme.background)
                            m.foregroundColor = Qt.binding(() => theme.foreground)
                            m.mutedColor = Qt.binding(() => theme.colors.muted || theme.foreground)
                            m.selectionColor = Qt.binding(() => theme.colors.selection || theme.background)
                            m.accentColor = Qt.binding(() => theme.accent)
                            m.accentForegroundColor = Qt.binding(() => theme.accentForeground)
                            m.lightTheme = Qt.binding(() => theme.light)
                            m.cornerRadius = Qt.binding(() => theme.radius)
                            m.languageKey = Qt.binding(() => translator.language)
                            m.backText = Qt.binding(() => win.backText(backend.backTarget))
                            m.headerInset = Qt.binding(() => win.sidebarButtonInset)
                        }
                    }
                }
            }

            // Photo info (F1.4): beside the grid (right of its timeline rail) or the viewer,
            // so the photos shrink instead of being covered. One instance for both pages, built
            // only while shown: nothing at startup or while closed.
            Loader {
                id: infoDrawer
                objectName: "infoDrawerLoader"
                active: backend.info.open && !win.inMap && !win.inPeople
                visible: active
                Layout.fillHeight: true
                Layout.preferredWidth: Math.round(Math.max(240, Math.min(300, win.width * 0.24)))
                sourceComponent: InfoPanel {
                    details: backend.info.details
                    themeObj: theme
                    lightTheme: theme.light
                    languageKey: translator.language
                    onCopyCoordinates: backend.copyInfoCoordinates()
                    onShowOnMap: (latitude, longitude) => backend.showOnMap(latitude, longitude)
                }
            }
        }

        // Stands in for the hidden sidebar in the header of every page (grid, viewer, Places).
        SecondaryButton {
            id: showSidebarButton
            objectName: "showSidebarButton"
            visible: !win.sidebarOpen
            anchors.left: parent.left
            anchors.leftMargin: 12
            // Level with the page headers, which the demo banner pushes down.
            y: 7 + (demoBanner.visible ? demoBanner.height : 0)
            width: 34
            Accessible.name: qsTr("Show sidebar")
            ToolTip.visible: hovered
            ToolTip.delay: 400
            ToolTip.text: qsTr("Show sidebar") + " (S)"
            onClicked: win.sidebarOpen = true
            contentItem: Item {
                Rectangle {
                    anchors.centerIn: parent
                    width: 16
                    height: 14
                    radius: Math.min(3, theme.radius)
                    color: "transparent"
                    border.width: 1
                    border.color: theme.foreground
                    Rectangle {
                        anchors.left: parent.left
                        anchors.leftMargin: 5
                        width: 1
                        height: parent.height
                        color: theme.foreground
                    }
                }
            }
        }

        // Undo for a batch on its way to iCloud (Q29): nothing is sent until it closes.
        Rectangle {
            id: uploadUndoToast
            objectName: "uploadUndoToast"
            visible: backend.uploads.undoText !== ""
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: noticeToast.visible ? noticeToast.top : parent.bottom
            anchors.bottomMargin: noticeToast.visible ? 8 : 20
            z: 20
            width: Math.min(parent.width - 48, undoRow.implicitWidth + 24)
            height: Math.max(40, undoRow.implicitHeight + 14)
            radius: Math.max(6, Math.min(12, theme.radius + 4))
            color: theme.colors.lighter_background || theme.background
            border.width: 1
            border.color: theme.colors.selection || theme.accent
            HoverHandler {
                onHoveredChanged: backend.uploads.holdUndo(hovered)
            }

            RowLayout {
                id: undoRow
                anchors.fill: parent
                anchors.leftMargin: 14
                anchors.rightMargin: 10
                spacing: 12
                Label {
                    objectName: "uploadUndoText"
                    Layout.fillWidth: true
                    font.pixelSize: 13
                    color: theme.foreground
                    textFormat: Text.PlainText
                    text: backend.uploads.undoText
                }
                SecondaryButton {
                    objectName: "uploadUndoButton"
                    implicitHeight: 28
                    leftPadding: 10
                    rightPadding: 10
                    text: qsTr("Undo")
                    Accessible.description: qsTr("Don’t add these files (Ctrl+Z)")
                    onClicked: backend.uploads.undo()
                }
            }
        }

        // Window-level floating toast pill for transient notices/errors (visible in both Grid and Viewer)
        Rectangle {
            id: noticeToast
            objectName: "noticeToast"
            visible: backend.errorMessage !== "" || backend.noticeMessage !== ""
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom
            anchors.bottomMargin: 20
            z: 20
            width: Math.min(parent.width - 48, toastRow.implicitWidth + 24)
            height: Math.max(40, toastRow.implicitHeight + 14)
            radius: Math.max(6, Math.min(12, theme.radius + 4))
            color: theme.colors.lighter_background || theme.background
            border.width: 1
            border.color: backend.errorMessage !== ""
                          ? (theme.colors.red || theme.accent)
                          : (theme.colors.selection || theme.accent)

            RowLayout {
                id: toastRow
                anchors.fill: parent
                anchors.leftMargin: 14
                anchors.rightMargin: 10
                spacing: 12

                Label {
                    Layout.fillWidth: true
                    Layout.maximumWidth: Math.max(200, win.width - 180)
                    wrapMode: Text.Wrap
                    font.pixelSize: 13
                    color: backend.errorMessage !== "" ? (theme.colors.red || theme.foreground) : theme.foreground
                    textFormat: Text.PlainText
                    text: backend.errorMessage !== "" ? backend.errorMessage : backend.noticeMessage
                }

                SecondaryButton {
                    objectName: "toastDismissButton"
                    implicitHeight: 28
                    leftPadding: 10
                    rightPadding: 10
                    text: qsTr("Dismiss")
                    onClicked: backend.clearNotice()
                }
            }
        }

        // Drag-out placeholder (#2): follows the pointer while dragged photos download, until
        // the system drag takes over. Drags whose files are ready at once never show it.
        Item {
            id: dragOutGhost
            objectName: "dragOutGhost"
            property url thumbSource: ""
            property bool shown: false
            visible: shown && backend.dragOutPreparing
            enabled: false
            z: 30
            width: 92
            height: 92
            Accessible.ignored: true

            function begin(source, scenePos) {
                thumbSource = source
                shown = false
                moveTo(scenePos)
                ghostDelay.restart()
            }
            function moveTo(scenePos) {
                const p = parent.mapFromItem(null, scenePos.x, scenePos.y)
                x = p.x - width / 2
                y = p.y - height / 2
            }

            Timer {
                id: ghostDelay
                interval: 120
                onTriggered: dragOutGhost.shown = backend.dragOutPreparing
            }

            Rectangle {
                visible: backend.dragOutCount > 1
                anchors.fill: ghostFrame
                rotation: 6
                radius: ghostFrame.radius
                color: theme.colors.lighter_background || theme.background
                border.width: 1
                border.color: theme.colors.selection || theme.foreground
            }

            Rectangle {
                anchors.fill: ghostFrame
                anchors.topMargin: 3
                anchors.leftMargin: 2
                anchors.rightMargin: -2
                anchors.bottomMargin: -4
                radius: ghostFrame.radius
                color: "#66000000"
            }

            Rectangle {
                id: ghostFrame
                anchors.fill: parent
                anchors.margins: 10
                radius: Math.min(8, theme.radius + 2)
                color: theme.colors.selection || theme.background
                border.width: 2
                border.color: theme.accent
                clip: true

                Image {
                    anchors.fill: parent
                    anchors.margins: 2
                    asynchronous: true
                    fillMode: Image.PreserveAspectCrop
                    sourceSize: Qt.size(144, 144)
                    source: dragOutGhost.thumbSource
                    opacity: 0.75
                }

                BusyIndicator {
                    anchors.centerIn: parent
                    width: 36
                    height: 36
                    running: dragOutGhost.visible
                }
            }

            Rectangle {
                objectName: "dragOutGhostBadge"
                visible: backend.dragOutCount > 1
                anchors.top: parent.top
                anchors.right: parent.right
                height: 22
                width: Math.max(height, ghostCount.implicitWidth + 12)
                radius: height / 2
                color: theme.accent

                Label {
                    id: ghostCount
                    anchors.centerIn: parent
                    text: Number(backend.dragOutCount).toLocaleString(Qt.locale(), "f", 0)
                    font.pixelSize: 12
                    font.bold: true
                    color: theme.accentForeground
                }
            }
        }
    }

    // Apple Account Sign-In Dialog
    Dialog {
        id: signInDialog
        objectName: "signInDialog"
        anchors.centerIn: Overlay.overlay
        modal: true
        width: Math.min(428, win.width - 48)
        title: qsTr("Sign in to iCloud Photos")
        Overlay.modal: Rectangle { color: theme.light ? "#44000000" : "#AA000000" }
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        property string validationError: ""
        function submitIfValid() {
            if (appleIdField.text.trim() === "" || passwordField.text === "") {
                validationError = qsTr("Enter both your Apple Account email and password.")
                return
            }
            validationError = ""
            signInDialog.accept()
        }
        onOpened: {
            validationError = ""
            appleIdField.text = backend.appleId
            passwordField.text = ""
            if (appleIdField.text === "")
                appleIdField.forceActiveFocus()
            else
                passwordField.forceActiveFocus()
        }
        onClosed: {
            passwordField.text = ""
            validationError = ""
        }
        onAccepted: {
            if (appleIdField.text.trim() !== "" && passwordField.text !== "")
                backend.signIn(appleIdField.text.trim(), passwordField.text)
            passwordField.text = ""
        }

        contentItem: ColumnLayout {
            spacing: 12
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 12
                color: theme.colors.muted || theme.foreground
                text: qsTr("Your credentials go directly to Apple and your password is never stored on disk. Chitra collects no telemetry.")
            }

            TextField {
                id: appleIdField
                objectName: "appleIdField"
                Layout.fillWidth: true
                placeholderText: qsTr("Apple Account (email)")
                onTextEdited: signInDialog.validationError = ""
                onAccepted: passwordField.forceActiveFocus()
            }

            TextField {
                id: passwordField
                objectName: "passwordField"
                Layout.fillWidth: true
                placeholderText: qsTr("Password")
                echoMode: TextInput.Password
                onTextEdited: signInDialog.validationError = ""
                onAccepted: signInDialog.submitIfValid()
            }

            Label {
                visible: signInDialog.validationError !== ""
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 12
                color: theme.colors.red || theme.accent
                textFormat: Text.PlainText
                text: signInDialog.validationError
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: 4
                spacing: 10
                Item { Layout.fillWidth: true }
                SecondaryButton {
                    text: qsTr("Cancel")
                    focusPolicy: Qt.StrongFocus
                    onClicked: signInDialog.reject()
                }
                PrimaryButton {
                    objectName: "signInSubmitButton"
                    text: qsTr("Sign In")
                    focusPolicy: Qt.StrongFocus
                    onClicked: signInDialog.submitIfValid()
                }
            }
        }
    }

    // 2FA Verification Dialog
    Dialog {
        id: twoFactorDialog
        objectName: "twoFactorDialog"
        anchors.centerIn: Overlay.overlay
        modal: true
        width: Math.min(388, win.width - 48)
        title: qsTr("Two-Factor Verification")
        Overlay.modal: Rectangle { color: theme.light ? "#44000000" : "#AA000000" }
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        property bool showingEmptyCodeError: false
        property bool showingBackendError: false
        readonly property string validationError: showingEmptyCodeError
            ? qsTr("Enter the 6-digit verification code.")
            : (showingBackendError ? backend.errorMessage : "")
        function submitIfValid() {
            if (codeField.text.trim() === "") {
                showingEmptyCodeError = true
                showingBackendError = false
                return
            }
            showingEmptyCodeError = false
            showingBackendError = false
            twoFactorDialog.accept()
        }
        onOpened: {
            showingEmptyCodeError = false
            showingBackendError = backend.errorMessage !== ""
            codeField.text = ""
            codeField.forceActiveFocus()
        }
        onClosed: {
            codeField.text = ""
            showingEmptyCodeError = false
            showingBackendError = false
        }
        onAccepted: {
            if (codeField.text.trim() !== "")
                backend.submit2FA(codeField.text.trim())
        }

        contentItem: ColumnLayout {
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
                objectName: "twoFactorCodeField"
                Layout.fillWidth: true
                placeholderText: qsTr("6-digit code")
                onTextEdited: {
                    twoFactorDialog.showingEmptyCodeError = false
                    twoFactorDialog.showingBackendError = false
                }
                onAccepted: twoFactorDialog.submitIfValid()
            }

            Label {
                visible: twoFactorDialog.validationError !== ""
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 12
                color: theme.colors.red || theme.accent
                textFormat: Text.PlainText
                text: twoFactorDialog.validationError
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: 4
                spacing: 10
                Item { Layout.fillWidth: true }
                SecondaryButton {
                    text: qsTr("Cancel")
                    focusPolicy: Qt.StrongFocus
                    onClicked: twoFactorDialog.reject()
                }
                PrimaryButton {
                    objectName: "twoFactorSubmitButton"
                    text: qsTr("Verify")
                    focusPolicy: Qt.StrongFocus
                    onClicked: twoFactorDialog.submitIfValid()
                }
            }
        }
    }

    // Signed in to another Apple Account than the one this library came from. Escape is Cancel.
    Dialog {
        id: accountDialog
        objectName: "accountDialog"
        anchors.centerIn: Overlay.overlay
        contentWidth: 440
        modal: true
        closePolicy: Popup.CloseOnEscape
        title: qsTr("Different Apple Account")
        Overlay.modal: Rectangle { color: theme.light ? "#44000000" : "#AA000000" }
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        // Signing out clears the address while the dialog is still fading.
        property string appleId: ""
        onAboutToShow: appleId = backend.appleId
        onOpened: {
            keepLibraryButton.forceActiveFocus(Qt.TabFocusReason)
            keepLibraryButton.Accessible.announce(accountDialogText.text, Accessible.Assertive)
        }
        onAccepted: backend.clearLibrary()
        onRejected: backend.signOut()

        contentItem: ColumnLayout {
            spacing: 12
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Label {
                id: accountDialogText
                objectName: "accountDialogText"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 13
                textFormat: Text.PlainText
                text: qsTr("You signed in as %1, but the photos on this computer belong to another Apple Account. Chitra keeps one account per library.").arg(accountDialog.appleId)
            }

            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 13
                text: qsTr("Clear and Continue removes the old library, with its downloaded photos and videos, from this computer. Nothing is deleted from iCloud.")
            }

            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 13
                text: qsTr("Cancel signs you out and keeps the old library, so you can still browse it offline.")
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: 4
                spacing: 10

                Item { Layout.fillWidth: true }

                SecondaryButton {
                    id: clearLibraryButton
                    objectName: "clearLibraryButton"
                    text: qsTr("Clear and Continue")
                    Accessible.description: qsTr("Removes the old library from this computer")
                    focusPolicy: Qt.StrongFocus
                    Keys.onReturnPressed: clicked()
                    Keys.onEnterPressed: clicked()
                    onClicked: accountDialog.accept()
                }

                PrimaryButton {
                    id: keepLibraryButton
                    objectName: "keepLibraryButton"
                    text: qsTr("Cancel")
                    Accessible.description: qsTr("Signs out and keeps the old library")
                    focusPolicy: Qt.StrongFocus
                    Keys.onReturnPressed: clicked()
                    Keys.onEnterPressed: clicked()
                    onClicked: accountDialog.reject()
                }
            }
        }
    }

    // Folders and batches over 50 ask before anything goes to iCloud (Q29).
    Dialog {
        id: uploadConfirmDialog
        objectName: "uploadConfirmDialog"
        anchors.centerIn: Overlay.overlay
        contentWidth: 420
        modal: true
        closePolicy: Popup.CloseOnEscape
        enter: null
        exit: null
        title: qsTr("Add to iCloud")
        Overlay.modal: Rectangle { color: theme.light ? "#44000000" : "#AA000000" }
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        Connections {
            target: backend.uploads
            function onConfirmChanged() {
                if (backend.uploads.confirmText !== "")
                    uploadConfirmDialog.open()
                else
                    uploadConfirmDialog.close()
            }
        }
        onOpened: {
            if (uploadConfirmAlbumName.visible) {
                uploadConfirmAlbumName.text = backend.uploads.confirmAlbumName
                uploadConfirmAlbumName.selectAll()
                uploadConfirmAlbumName.forceActiveFocus(Qt.TabFocusReason)
            } else {
                uploadConfirmAddButton.forceActiveFocus(Qt.TabFocusReason)
            }
        }
        onRejected: backend.uploads.confirm(false)
        function add() {
            if (uploadConfirmAddButton.enabled)
                backend.uploads.confirm(true, uploadConfirmAlbumName.visible ? uploadConfirmAlbumName.text : "")
        }

        contentItem: ColumnLayout {
            spacing: 12
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true
            Label {
                objectName: "uploadConfirmText"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 13
                font.bold: true
                textFormat: Text.PlainText
                text: backend.uploads.confirmText
            }
            // A new album is named here, before anything is made in iCloud (#237).
            TextField {
                id: uploadConfirmAlbumName
                objectName: "uploadConfirmAlbumName"
                visible: backend.uploads.confirmAlbumName !== ""
                Layout.fillWidth: true
                placeholderText: qsTr("Album name")
                maximumLength: 255
                selectByMouse: true
                Accessible.name: qsTr("Album name")
                onAccepted: uploadConfirmDialog.add()
            }
            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 13
                color: theme.colors.muted || theme.foreground
                textFormat: Text.PlainText
                text: qsTr("They upload to your iCloud Photos library and appear on your devices. The files on this computer stay where they are.")
            }
            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: 4
                spacing: 10
                Item { Layout.fillWidth: true }
                SecondaryButton {
                    objectName: "uploadConfirmCancelButton"
                    text: qsTr("Cancel")
                    focusPolicy: Qt.StrongFocus
                    Keys.onReturnPressed: clicked()
                    Keys.onEnterPressed: clicked()
                    onClicked: uploadConfirmDialog.reject()
                }
                PrimaryButton {
                    id: uploadConfirmAddButton
                    objectName: "uploadConfirmAddButton"
                    text: qsTr("Add")
                    enabled: !uploadConfirmAlbumName.visible || uploadConfirmAlbumName.text.trim() !== ""
                    focusPolicy: Qt.StrongFocus
                    Keys.onReturnPressed: clicked()
                    Keys.onEnterPressed: clicked()
                    onClicked: uploadConfirmDialog.add()
                }
            }
        }
    }

    // Confirm moving one iCloud photo or video, or a selection, to Recently Deleted (F2.4, Q41).
    Dialog {
        id: deleteDialog
        objectName: "deleteDialog"
        anchors.centerIn: Overlay.overlay
        contentWidth: 420
        modal: true
        closePolicy: Popup.CloseOnEscape
        enter: null
        exit: null
        title: several ? qsTr("Delete %Ln photos", "", targetIds.length)
                       : targetIsVideo ? qsTr("Delete Video") : qsTr("Delete Photo")
        Overlay.modal: Rectangle { color: theme.light ? "#44000000" : "#AA000000" }
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        property var targetIds: []
        readonly property bool several: targetIds.length > 1
        property string targetFilename: ""
        property bool targetIsVideo: false

        Connections {
            target: backend
            function onCapabilitiesChanged() {
                if (deleteDialog.opened && !backend.canDelete)
                    deleteDialog.reject()
            }
        }

        onOpened: {
            deleteCancelButton.forceActiveFocus(Qt.TabFocusReason)
            deleteCancelButton.Accessible.announce(deleteDialogText.text, Accessible.Assertive)
        }
        onAccepted: backend.deleteAssets(targetIds)

        contentItem: ColumnLayout {
            spacing: 12
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Label {
                id: deleteDialogText
                objectName: "deleteDialogText"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 13
                font.bold: true
                textFormat: Text.PlainText
                text: deleteDialog.several
                      ? qsTr("Move %Ln photos to Recently Deleted?", "", deleteDialog.targetIds.length)
                      : deleteDialog.targetFilename !== ""
                      ? qsTr("Move %1 to Recently Deleted?").arg(deleteDialog.targetFilename)
                      : (deleteDialog.targetIsVideo
                         ? qsTr("Move this video to Recently Deleted?")
                         : qsTr("Move this photo to Recently Deleted?"))
            }

            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 13
                color: theme.colors.muted || theme.foreground
                textFormat: Text.PlainText
                text: deleteDialog.several
                      ? qsTr("This removes them from your iCloud Photos library across your devices. You can recover them from Recently Deleted on iCloud.com or an Apple device for 30 days.")
                      : qsTr("This removes it from your iCloud Photos library across your devices. You can recover it from Recently Deleted on iCloud.com or an Apple device for 30 days.")
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: 4
                spacing: 10

                Item { Layout.fillWidth: true }

                SecondaryButton {
                    id: deleteConfirmButton
                    objectName: "deleteConfirmButton"
                    text: qsTr("Delete")
                    Accessible.description: deleteDialog.several ? "" : qsTr("Moves this item to iCloud Recently Deleted")
                    focusPolicy: Qt.StrongFocus
                    contentItem: Label {
                        textFormat: Text.PlainText
                        text: deleteConfirmButton.text
                        font: deleteConfirmButton.font
                        color: theme.colors.red || theme.accent
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                        elide: Text.ElideRight
                    }
                    Keys.onReturnPressed: clicked()
                    Keys.onEnterPressed: clicked()
                    onClicked: deleteDialog.accept()
                }

                PrimaryButton {
                    id: deleteCancelButton
                    objectName: "deleteCancelButton"
                    text: qsTr("Cancel")
                    Accessible.description: deleteDialog.several ? "" : qsTr("Keeps this item in your library")
                    focusPolicy: Qt.StrongFocus
                    Keys.onReturnPressed: clicked()
                    Keys.onEnterPressed: clicked()
                    onClicked: deleteDialog.reject()
                }
            }
        }
    }

    // Redacted Debug Log & Cache Info Dialog (D)
    Dialog {
        id: debugDialog
        onClosed: win.restoreApplicationMenuFocus()
        objectName: "debugDialog"
        anchors.centerIn: Overlay.overlay
        modal: true
        title: qsTr("Diagnostics & Cache")
        // A fixed width and a log that scrolls: the log, up to 200 entries, never sizes it.
        width: Math.min(560, win.width - 48)
        height: Math.min(implicitHeight, win.height - 48)
        Overlay.modal: Rectangle { color: theme.light ? "#44000000" : "#AA000000" }
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        onAboutToShow: backend.refreshCacheStats()
        onOpened: {
            debugLog.forceActiveFocus()
            debugLog.showNewest()
        }

        // Tab, not a click, gives these the focus, so a click leaves no focus ring.
        component DebugButton: SecondaryButton {
            focusPolicy: Qt.TabFocus
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
        }

        contentItem: ColumnLayout {
            spacing: 6
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Label {
                objectName: "appVersionLabel"
                Layout.fillWidth: true
                font.pixelSize: 12
                color: theme.colors.muted || theme.foreground
                textFormat: Text.PlainText
                text: qsTr("Chitra %1").arg(backend.appVersion)
            }

            Label {
                objectName: "cacheUsageLabel"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 12
                text: {
                    const _lang = translator.language
                    if (!debugDialog.visible)
                        return ""
                    const loc = Qt.locale()
                    let lines = [qsTr("Cache: %1 GB of %2 GB (thumbnails %3 GB, opened photos and videos %4 GB)")
                        .arg(((backend.cacheThumbMb + backend.cacheOriginalsMb) / 1024).toLocaleString(loc, 'f', 1))
                        .arg(backend.cacheLimitInForceGb.toLocaleString(loc, 'f', 1))
                        .arg((backend.cacheThumbMb / 1024).toLocaleString(loc, 'f', 1))
                        .arg((backend.cacheOriginalsMb / 1024).toLocaleString(loc, 'f', 1))]
                    if (backend.cacheLowDisk)
                        lines.push(qsTr("Disk nearly full: the cache is held to %1 GB until space is freed")
                            .arg(backend.cacheLimitInForceGb.toLocaleString(loc, 'f', 1)))
                    return lines.join("\n")
                }
            }

            // Thumbnail disk use (F0.8c): files on disk, the whole library at today's
            // average size, and how far back the cache limit kept them.
            Label {
                objectName: "thumbnailDiskLabel"
                visible: text !== ""
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 12
                color: theme.colors.muted || theme.foreground
                text: {
                    const _lang = translator.language
                    if (!debugDialog.visible)
                        return ""
                    const loc = Qt.locale()
                    let lines = []
                    if (backend.thumbnailFiles > 0)
                        lines.push(qsTr("%1 thumbnails on disk; all %2 photos would take about %3 GB")
                            .arg(backend.thumbnailFiles.toLocaleString(loc, 'f', 0))
                            .arg(Math.max(backend.wholeLibraryCount, backend.thumbnailFiles).toLocaleString(loc, 'f', 0))
                            .arg((backend.thumbnailProjectedMb / 1024).toLocaleString(loc, 'f', 1)))
                    if (!isNaN(backend.thumbnailsKeptSince.getTime()))
                        lines.push(qsTr("Thumbnails from %1 on stay on disk; older ones download again when shown")
                            .arg(translator.formatYearMonth(backend.thumbnailsKeptSince, true)))
                    return lines.join("\n")
                }
            }

            Rectangle {
                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.topMargin: 6
                Layout.preferredHeight: 160
                Layout.minimumHeight: 60
                radius: Math.min(6, theme.radius)
                color: "transparent"
                border.color: debugLog.activeFocus ? (theme.colors.muted || theme.foreground) : theme.colors.selection

                Flickable {
                    id: debugLog
                    objectName: "debugLog"
                    anchors.fill: parent
                    anchors.margins: 8
                    contentWidth: width
                    contentHeight: debugLogText.implicitHeight
                    clip: true
                    boundsBehavior: Flickable.StopAtBounds
                    activeFocusOnTab: true
                    Accessible.role: Accessible.Pane
                    Accessible.name: qsTr("Diagnostics")
                    ScrollBar.vertical: ScrollBar { id: debugLogBar; policy: ScrollBar.AsNeeded }

                    readonly property real maxY: Math.max(0, contentHeight - height)
                    // Stays on the newest entry as more arrive, until scrolled away from it.
                    property bool atNewest: true
                    function showNewest() {
                        atNewest = true
                        contentY = maxY
                    }
                    function scrollTo(y: real) {
                        contentY = Math.max(0, Math.min(maxY, y))
                    }
                    // Not maxY: Flickable moves contentY for a shorter content before maxY updates.
                    onContentYChanged: atNewest = contentY >= contentHeight - height - 2
                    onMaxYChanged: if (atNewest || contentY > maxY) contentY = maxY
                    Keys.onUpPressed: scrollTo(contentY - 40)
                    Keys.onDownPressed: scrollTo(contentY + 40)
                    Keys.onPressed: event => {
                        const page = height * 0.9
                        if (event.key === Qt.Key_PageUp) scrollTo(contentY - page)
                        else if (event.key === Qt.Key_PageDown) scrollTo(contentY + page)
                        else if (event.key === Qt.Key_Home) scrollTo(0)
                        else if (event.key === Qt.Key_End) scrollTo(maxY)
                        else return
                        event.accepted = true
                    }

                    WheelScroller {
                        objectName: "debugLogWheelScroller"
                        flickable: debugLog
                    }

                    TextEdit {
                        id: debugLogText
                        objectName: "debugLogText"
                        // Clear of the scroll bar, which is on the left in RTL.
                        x: win.rightToLeft ? debugLogBar.width : 0
                        width: debugLog.width - debugLogBar.width
                        readOnly: true
                        selectByMouse: true
                        textFormat: TextEdit.PlainText
                        wrapMode: TextEdit.Wrap
                        font.pixelSize: 11
                        color: theme.foreground
                        selectionColor: theme.accent
                        selectedTextColor: theme.accentForeground
                        text: !debugDialog.visible
                              ? ""
                              : (backend.debugLogs.length > 0
                                 ? backend.debugLogs.join("\n")
                                 : qsTr("No sidecar diagnostic messages yet."))
                    }
                }
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: 8
                spacing: 10

                // Wraps where a language's labels don't fit on one line.
                Flow {
                    Layout.fillWidth: true
                    spacing: 10

                    DebugButton {
                        objectName: "copyDiagnosticsButton"
                        text: qsTr("Copy Diagnostics")
                        onClicked: backend.copyDiagnostics()
                    }

                    DebugButton {
                        objectName: "clearCacheButton"
                        // The demo's sample media can't be downloaded again.
                        visible: !backend.demoMode
                        text: qsTr("Clear Cache")
                        onClicked: backend.clearOriginalsCache()
                    }
                }

                DebugButton {
                    objectName: "debugCloseButton"
                    Layout.alignment: Qt.AlignBottom
                    text: qsTr("Close")
                    onClicked: debugDialog.close()
                }
            }
        }
    }

    // Preferences (Ctrl+, or the sidebar's gear): an in-window sheet whose content loads
    // on first open, so it costs no memory or startup time until then.
    Dialog {
        id: preferencesDialog
        onClosed: win.restoreApplicationMenuFocus()
        objectName: "preferencesDialog"
        anchors.centerIn: Overlay.overlay
        modal: true
        title: qsTr("Preferences")
        width: Math.min(720, win.width - 48)
        height: Math.min(500, win.height - 48)
        property bool everOpened: false
        function openSection(id) {
            everOpened = true // loads the sheet
            win.preferencesSheet.sectionIndex = win.preferencesSheet.sections.findIndex(section => section.id === id)
            open()
        }
        Overlay.modal: Rectangle { color: theme.light ? "#44000000" : "#AA000000" }
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        onAboutToShow: everOpened = true
        onOpened: if (win.preferencesSheet) win.preferencesSheet.focusSections()

        Loader {
            id: preferencesLoader
            objectName: "preferencesLoader"
            anchors.fill: parent
            active: preferencesDialog.everOpened
            source: "qrc:/PreferencesSheet.qml"
            onLoaded: {
                const sheet = win.preferencesSheet
                sheet.backendRef = backend
                sheet.themeObj = Qt.binding(() => theme)
                sheet.languageKey = Qt.binding(() => translator.language)
                sheet.rightToLeft = Qt.binding(() => win.rightToLeft)
                sheet.closeRequested.connect(preferencesDialog.close)
                if (preferencesDialog.opened)
                    sheet.focusSections()
            }
        }
    }

    // Sign out, or remove the library an earlier sign-out kept: from the cloud's popover.
    Dialog {
        id: signOutDialog
        objectName: "signOutDialog"
        anchors.centerIn: Overlay.overlay
        modal: true
        closePolicy: Popup.CloseOnEscape
        enter: null
        exit: null
        property bool removeOnly: false
        property bool everOpened: false
        title: removeOnly ? qsTr("Remove the library from this computer?") : qsTr("Sign out of iCloud?")
        width: Math.min(460, win.width - 48)
        height: Math.min(implicitHeight, win.height - 48)
        Overlay.modal: Rectangle { color: theme.light ? "#44000000" : "#AA000000" }
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        function ask(remove: bool) {
            removeOnly = remove
            open()
        }
        onAboutToShow: {
            everOpened = true
            backend.refreshCacheStats()
        }
        onOpened: if (win.signOutSheet) win.signOutSheet.reset()

        contentItem: Loader {
            id: signOutLoader
            objectName: "signOutLoader"
            active: signOutDialog.everOpened
            source: "qrc:/SignOutSheet.qml"
            onLoaded: {
                const sheet = win.signOutSheet
                sheet.backendRef = backend
                sheet.themeObj = Qt.binding(() => theme)
                sheet.languageKey = Qt.binding(() => translator.language)
                sheet.rightToLeft = Qt.binding(() => win.rightToLeft)
                sheet.removeOnly = Qt.binding(() => signOutDialog.removeOnly)
                sheet.closeRequested.connect(signOutDialog.close)
                if (signOutDialog.opened)
                    sheet.reset()
            }
        }
    }

    // Set up search, or look at more photos (#467): from a search without photos and from People.
    Dialog {
        id: indexDialog
        objectName: "indexDialog"
        anchors.centerIn: Overlay.overlay
        modal: true
        closePolicy: Popup.CloseOnEscape
        enter: null
        exit: null
        property string kind: "faces"
        property bool everOpened: false
        title: !backend.indexRunning && win.indexSheet && win.indexSheet.ready && !win.indexSheet.setup
               ? qsTr("Look at more photos?") : qsTr("Set up search?")
        width: Math.min(480, win.width - 48)
        height: Math.min(implicitHeight, win.height - 48)
        Overlay.modal: Rectangle { color: theme.light ? "#44000000" : "#AA000000" }
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        function ask(what: string) {
            kind = what
            open()
        }
        onAboutToShow: {
            everOpened = true
            backend.indexJob.check(kind)
        }
        onOpened: if (win.indexSheet) win.indexSheet.reset()
        onClosed: backend.indexJob.cancelCheck()

        contentItem: Loader {
            id: indexSheetLoader
            objectName: "indexSheetLoader"
            active: indexDialog.everOpened
            source: "qrc:/IndexSheet.qml"
            onLoaded: {
                const sheet = win.indexSheet
                sheet.backendRef = backend
                sheet.themeObj = Qt.binding(() => theme)
                sheet.languageKey = Qt.binding(() => translator.language)
                sheet.rightToLeft = Qt.binding(() => win.rightToLeft)
                sheet.kind = Qt.binding(() => indexDialog.kind)
                sheet.closeRequested.connect(indexDialog.close)
                if (indexDialog.opened)
                    sheet.reset()
            }
        }
    }

    // An album another program proposes (#436): the sheet exists only while it is asked about.
    Dialog {
        id: albumProposalDialog
        objectName: "albumProposalDialog"
        anchors.centerIn: Overlay.overlay
        modal: true
        closePolicy: Popup.CloseOnEscape
        enter: null
        exit: null
        title: qsTr("New Album")
        width: Math.min(580, win.width - 48)
        height: Math.min(implicitHeight, win.height - 48)
        Overlay.modal: Rectangle { color: theme.light ? "#44000000" : "#AA000000" }
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        Connections {
            target: backend.albumProposal
            function onChanged() {
                if (backend.albumProposal.asking)
                    albumProposalDialog.open()
                else
                    albumProposalDialog.close()
            }
        }
        onOpened: if (win.albumProposalSheet) win.albumProposalSheet.focusPhotos()
        // Escape, or anything else that closes it; does nothing once it was answered.
        onClosed: backend.albumProposal.cancel()

        contentItem: Loader {
            id: albumProposalLoader
            objectName: "albumProposalLoader"
            active: albumProposalDialog.visible
            source: "qrc:/AlbumProposalSheet.qml"
            onLoaded: {
                const sheet = win.albumProposalSheet
                sheet.backendRef = backend
                sheet.themeObj = Qt.binding(() => theme)
                sheet.languageKey = Qt.binding(() => translator.language)
                sheet.rightToLeft = Qt.binding(() => win.rightToLeft)
                sheet.proposal = backend.albumProposal
                if (albumProposalDialog.opened)
                    sheet.focusPhotos()
            }
        }
    }

    // Go to date (Ctrl+G): a small box whose content loads on first open, as Preferences does.
    Dialog {
        id: goToDateDialog
        objectName: "goToDateDialog"
        anchors.centerIn: Overlay.overlay
        modal: true
        title: qsTr("Go to Date")
        // No transitions: keys typed straight after Ctrl+G, or after Return, must not reach
        // the grid's shortcuts (or the box) while it fades.
        enter: null
        exit: null
        property bool everOpened: false
        Overlay.modal: Rectangle { color: theme.light ? "#44000000" : "#AA000000" }
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        onAboutToShow: everOpened = true
        onOpened: if (win.goToDateSheet) win.goToDateSheet.focusField()

        Loader {
            id: goToDateLoader
            objectName: "goToDateLoader"
            active: goToDateDialog.everOpened
            source: "qrc:/GoToDateSheet.qml"
            onLoaded: {
                const sheet = win.goToDateSheet
                sheet.backendRef = backend
                sheet.themeObj = Qt.binding(() => theme)
                sheet.languageKey = Qt.binding(() => translator.language)
                sheet.rightToLeft = Qt.binding(() => win.rightToLeft)
                sheet.closeRequested.connect(goToDateDialog.close)
                // After a jump the grid takes the keys, so Return opens the photo rather than
                // pressing the sidebar row or button that had focus; Cancel restores that.
                sheet.went.connect(() => {
                    goToDateDialog.close()
                    gridArea.forceActiveFocus(Qt.OtherFocusReason)
                })
                if (goToDateDialog.opened)
                    sheet.focusField()
            }
        }
    }

    Dialog {
        id: aboutDialog
        objectName: "aboutDialog"
        anchors.centerIn: Overlay.overlay
        width: Math.min(360, win.width - 48)
        modal: true
        title: qsTr("About Chitra")
        onClosed: win.restoreApplicationMenuFocus()
        Overlay.modal: Rectangle { color: theme.light ? "#44000000" : "#AA000000" }
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        contentItem: Loader {
            active: aboutDialog.visible
            sourceComponent: ColumnLayout {
                Component.onCompleted: aboutCloseButton.forceActiveFocus(Qt.TabFocusReason)
                spacing: 16
                LayoutMirroring.enabled: win.rightToLeft
                LayoutMirroring.childrenInherit: true
                Label {
                    objectName: "aboutVersionLabel"
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    text: qsTr("Chitra %1").arg(backend.appVersion)
                    font.pixelSize: 18
                    font.bold: true
                }
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    text: qsTr("iCloud Photos for Linux")
                }
                SecondaryButton {
                    id: aboutCloseButton
                    objectName: "aboutCloseButton"
                    Layout.alignment: Qt.AlignRight
                    text: qsTr("Close")
                    focusPolicy: Qt.StrongFocus
                    Keys.onReturnPressed: clicked()
                    Keys.onEnterPressed: clicked()
                    onClicked: aboutDialog.close()
                }
            }
        }
    }

    // Keyboard Shortcuts Overlay (?)
    Popup {
        id: help
        onClosed: win.restoreApplicationMenuFocus()
        objectName: "help"
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        padding: 24
        Overlay.modal: Rectangle { color: theme.light ? "#44000000" : "#AA000000" }
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }

        ColumnLayout {
            spacing: 8
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            // The window's "?" shortcut doesn't reach past a modal popup.
            Shortcut { sequence: "?"; enabled: help.visible; onActivated: help.close() }

            Label {
                text: qsTr("Keyboard Shortcuts")
                font.pixelSize: 16
                font.bold: true
                Layout.bottomMargin: 6
            }

            Flickable {
                id: helpScroll
                objectName: "helpScroll"
                Layout.fillWidth: true
                Layout.preferredHeight: Math.min(shortcutListCol.implicitHeight, Math.max(180, win.height - 170))
                implicitWidth: shortcutListCol.implicitWidth
                contentWidth: width
                contentHeight: shortcutListCol.implicitHeight
                clip: true
                boundsBehavior: Flickable.StopAtBounds

                WheelScroller {
                    id: helpWheelScroller
                    objectName: "helpWheelScroller"
                    flickable: helpScroll
                }

                ColumnLayout {
                    id: shortcutListCol
                    width: parent.width
                    spacing: 8

                    Repeater {
                        objectName: "shortcutRows"
                        model: [
                            { keys: "← → ↑ ↓ / H J K L", action: qsTr("Navigate photos, or pan a zoomed photo") },
                            { keys: "PgUp / PgDn / Home / End", action: qsTr("Jump by page or to start/end") },
                            { keys: "g g / G", action: qsTr("Go to the top or the bottom") },
                            { keys: "[ / ]", action: qsTr("Go to the month above or below") },
                            { keys: "Enter / Space", action: qsTr("Open, close, or play/pause video") },
                            { keys: "Shift+Space / Hold", action: qsTr("Play Live Photo") },
                            { keys: "← → / , .", action: qsTr("Seek video or step frames") },
                            { keys: "M", action: qsTr("Mute or unmute video") },
                            { keys: "X / Shift+Click / Ctrl+Click", action: qsTr("Select several photos") },
                            { keys: "Shift+X", action: qsTr("Select or deselect the photo’s whole day") },
                            { keys: "Ctrl+A", action: qsTr("Select every photo in the view") },
                            { keys: "Ctrl+C", action: qsTr("Copy photo or video to clipboard") },
                            { keys: "Ctrl+S", action: qsTr("Export original photo(s)") },
                            { keys: "Ctrl+O", action: qsTr("Open photo or video with another app") },
                            { keys: "R", action: qsTr("Refresh library") },
                            { keys: "Shift+R", action: qsTr("Pause or resume library updates") },
                            { keys: "P", action: qsTr("Open or close Places map") },
                            { keys: "Alt+← / Alt+→", action: qsTr("Go back or forward (or the mouse side buttons)") },
                            { keys: "+ / - / 0 / 1", action: qsTr("Zoom gallery tiles, a photo, or the map") },
                            { keys: "Ctrl+= / Ctrl+- / Ctrl+0", action: qsTr("Zoom gallery tiles in, out, or back to Auto") },
                            { keys: "Ctrl+wheel / pinch", action: qsTr("Resize gallery tiles; zoom out past the densest into Months and Years") },
                            { keys: "1 / 2 / 3 / 4", action: qsTr("Switch Years / Months / Days / All Photos") },
                            { keys: "/ or Ctrl+F", action: qsTr("Search photos, or places in Places") },
                            { keys: "Ctrl+G", action: qsTr("Go to a date") },
                            { keys: "T", action: qsTr("Switch timeline style") },
                            { keys: "Shift+L", action: qsTr("Switch between both libraries, Personal and Shared") },
                            { keys: "F", action: qsTr("Toggle favorite photo or video (when writes are enabled)") },
                            { keys: "Del / Backspace", action: qsTr("Delete photo or video (when writes are enabled)") },
                            { keys: "Ctrl+Shift+I / Ctrl+V", action: qsTr("Add photos to iCloud, or paste them (when writes are enabled)") },
                            { keys: "Ctrl+Z", action: qsTr("Take back the files just added") },
                            { keys: "I", action: qsTr("Show or hide photo info; hold to peek") },
                            { keys: "Menu / Shift+F10", action: qsTr("Open context menu") },
                            { keys: "S", action: qsTr("Toggle sidebar") },
                            { keys: "Shift+S", action: qsTr("Slideshow: Esc ends, ← → step, Space pauses") },
                            { keys: "D", action: qsTr("Diagnostics and cache") },
                            { keys: "Ctrl+,", action: qsTr("Preferences") },
                            { keys: "Esc", action: qsTr("Fit photo, close viewer, clear selection, or end the search") },
                            { keys: "?", action: qsTr("Show or hide the shortcuts") },
                            { keys: "Q", action: qsTr("Quit") }
                        ].filter(row => !backend.demoMode || (row.keys !== "R" && row.keys !== "Shift+R"))
                         .filter(row => backend.hasSharedLibrary || row.keys !== "Shift+L")
                        delegate: RowLayout {
                            required property var modelData
                            spacing: 20

                            Label {
                                Layout.preferredWidth: 190
                                text: modelData.keys
                                color: theme.accent
                                font.bold: true
                            }
                            Label { text: modelData.action }
                        }
                    }
                }
            }

            Label {
                Layout.topMargin: 8
                Layout.alignment: Qt.AlignHCenter
                text: qsTr("Press Esc to close")
                font.pixelSize: 12
                color: theme.colors.muted || theme.foreground
            }
        }
    }

    // A grid tile's corner badge and the two badges it shows, shared by every tile.
    component TileCornerBadge: Loader {
        property string uploadState
        property int badgeSize: 20
    }
    Component {
        id: tileUploadBadge
        Rectangle {
            objectName: "tileUploadBadge"
            readonly property string uploadState: (parent as TileCornerBadge)?.uploadState ?? ""
            readonly property int sz: (parent as TileCornerBadge)?.badgeSize ?? 20
            readonly property bool failed: uploadState === "failed"
            width: sz
            height: sz
            radius: sz / 2
            color: failed ? (theme.colors.red || theme.accent) : "#B3000000"
            Accessible.role: Accessible.StaticText
            Accessible.name: failed ? qsTr("Upload failed")
                : uploadState === "uploading" ? qsTr("Uploading")
                : uploadState === "paused" ? qsTr("Upload paused") : qsTr("Waiting to upload")
            Label {
                anchors.centerIn: parent
                text: parent.failed ? "!" : "↑"
                font.pixelSize: Math.max(9, Math.round(parent.sz * 0.6))
                font.bold: true
                color: "#FFFFFF"
                opacity: parent.uploadState === "uploading" || parent.failed ? 1
                       : parent.uploadState === "paused" ? 0.45 : 0.75
                Accessible.ignored: true
            }
        }
    }
    Component {
        id: tileFavoriteBadge
        // Outlined, so it reads on any photo without a disc behind it.
        Text {
            objectName: "tileFavoriteBadge"
            readonly property int sz: (parent as TileCornerBadge)?.badgeSize ?? 20
            width: sz
            height: sz
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            text: "♥"
            font.pixelSize: Math.round(sz * 0.8)
            color: "#FFFFFF"
            style: Text.Outline
            styleColor: "#B3000000"
            Accessible.ignored: true
        }
    }

    // A day heading's Select Day.
    component DayToggle: Loader {
        property int localDay: 0
        property bool daySelected: false
    }
    Component {
        id: dayToggleButton
        Button {
            id: dayBtn
            objectName: "daySelectButton"
            readonly property DayToggle day: parent as DayToggle
            text: {
                const _lang = translator.language
                return day && day.daySelected ? qsTr("Deselect Day") : qsTr("Select Day")
            }
            implicitHeight: 26
            topInset: 0
            bottomInset: 0
            topPadding: 0
            bottomPadding: 0
            leftPadding: 8
            rightPadding: 8
            focusPolicy: Qt.NoFocus
            Accessible.role: Accessible.Button
            Accessible.name: text
            onClicked: {
                gridArea.forceActiveFocus(Qt.MouseFocusReason)
                backend.toggleDaySelected(day.localDay)
            }
            background: Rectangle {
                radius: Math.min(6, theme.radius)
                color: Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, dayBtn.down ? 0.25 : dayBtn.hovered ? 0.14 : 0)
            }
            contentItem: Label {
                text: dayBtn.text
                font.pixelSize: 12
                color: theme.accent
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                Accessible.ignored: true
            }
        }
    }

    PhotoContextMenu {
        id: applicationMenu
        objectName: "applicationMenu"
        // Exclude the opener from outside-press dismissal: its own click toggles the menu.
        // Popup still draws its content in the window overlay.
        parent: syncHeaderControl.applicationMenuButton
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutsideParent
        function clampPosition() {
            x = win.rightToLeft ? anchorX - width : anchorX
            y = anchorY
        }
        themeObj: theme
        rightToLeft: win.rightToLeft
        menuName: qsTr("Chitra menu")
        items: {
            const _lang = translator.language
            if (!opened)
                return []
            return [
                { id: "appPreferences", text: qsTr("Preferences…"), shortcut: "Ctrl+," },
                { id: "appConnectAgents", text: qsTr("Connect AI agents") },
                { separator: true },
                { id: "appShortcuts", text: qsTr("Keyboard Shortcuts"), shortcut: "?" },
                { id: "appDiagnostics", text: qsTr("Diagnostics"), shortcut: "D" },
                { separator: true },
                { id: "appAbout", text: qsTr("About Chitra") }
            ]
        }
        onTriggered: actionId => {
            win.applicationDialogFromMenu = true
            switch (actionId) {
            case "appPreferences": preferencesDialog.open(); break
            case "appConnectAgents":
                backend.connectAgents()
                win.restoreApplicationMenuFocus() // no dialog will close and give it back
                break
            case "appShortcuts": help.open(); break
            case "appDiagnostics": debugDialog.open(); break
            case "appAbout": aboutDialog.open(); break
            }
        }
    }

    PhotoContextMenu {
        id: photoContextMenu
        parent: opener || Overlay.overlay
        closePolicy: Popup.CloseOnEscape
                     | (opener ? Popup.CloseOnPressOutsideParent : Popup.CloseOnPressOutside)
        themeObj: theme
        rightToLeft: win.rightToLeft
        property string contextKind: ""
        property int targetFlatIndex: -1
        property string targetCompositeKey: ""
        property int multiCount: 0
        items: opened ? win.buildContextMenuItems() : []
        onTriggered: function(actionId) { win.handleContextMenuAction(actionId) }
    }

    // An album's own ways in (Q29): its sidebar row's context menu.
    PhotoContextMenu {
        id: albumContextMenu
        objectName: "albumContextMenu"
        parent: Overlay.overlay
        themeObj: theme
        rightToLeft: win.rightToLeft
        property string albumId: ""
        items: [
            { id: "addPhotos", text: qsTr("Add Photos…") },
            { id: "addFolder", text: qsTr("Add Folder…") },
            { id: "pasteIntoAlbum", text: qsTr("Paste into Album") }
        ]
        onTriggered: function(actionId) {
            if (actionId === "addPhotos")
                backend.uploads.importFiles(albumId)
            else if (actionId === "addFolder")
                backend.uploads.importFolder(albumId)
            else if (actionId === "pasteIntoAlbum")
                backend.uploads.paste(albumId)
        }
    }

    // The mouse's back and forward side buttons, anywhere in the window, as in a browser.
    // Only those buttons: clicks and the wheel pass through to what's underneath.
    MouseArea {
        id: historyMouse
        objectName: "historyMouse"
        anchors.fill: parent
        z: 10000
        acceptedButtons: Qt.BackButton | Qt.ForwardButton
        enabled: !win.dialogTyping
        onPressed: mouse => {
            if (mouse.button === Qt.BackButton)
                backend.goBack()
            else
                backend.goForward()
        }
    }
}

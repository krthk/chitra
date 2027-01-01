// The sidebar: the sync status, the library's views and albums, and the way to sign in.
// Main.qml shows and sizes it.

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Rectangle {
    id: root
    objectName: "sidebar"

    required property bool rightToLeft
    required property string authMessage
    required property bool signInAvailable
    required property bool applicationMenuOpen
    required property var mediaTypes // [{ view, glyph, label }] in MediaKind bit order
    required property var libraryName // function(key): the name of a library to show
    required property bool filesDragged // over the window, to be uploaded
    required property var dropTarget // what albumAt() found under them or dragged photos, or null
    required property string glyphChevronDown
    required property string glyphChevronRight
    required property string glyphChevronLeft
    required property string glyphPlus
    property real surfaceScale: 1.0
    readonly property int rowHeight: Math.round(34 * (1 + (surfaceScale - 1) * 0.35))
    readonly property int coverSize: Math.round(22 * (1 + (surfaceScale - 1) * 0.6))

    signal applicationMenuRequested(bool fromKeyboard)
    // `row` is where the keyboard returns to, null for a menu opened with the mouse.
    signal albumMenuRequested(string sourceId, string albumId, string title, int itemCount, bool shared, real sceneX, real sceneY, Item row)
    signal authenticationRequested()
    signal signOutRequested()
    signal libraryRemovalRequested()
    signal preferencesRequested()
    signal focusReleased() // the keyboard goes back to the photos

    property alias headerFocused: syncHeaderControl.controlFocused
    readonly property bool newAlbumFocused: newAlbumButton.activeFocus
    property alias syncDetailsOpen: syncHeaderControl.detailsOpen
    property alias applicationMenuButton: syncHeaderControl.applicationMenuButton
    readonly property bool dropdownOpen: (albumSortCombo.popup && albumSortCombo.popup.visible)
                                         || Boolean(librarySwitcherLoader.item && (librarySwitcherLoader.item as SidebarCombo).popup.visible)

    // Whether Return and Space belong to this item: a row or a dropdown.
    function takesReturn(item): bool {
        return item instanceof SidebarStop
            || item instanceof SidebarCombo
            || item === newAlbumButton
    }

    // Whether this is a list itself, which has the focus once the row that had it is gone.
    function isList(item): bool {
        return item === userAlbumsListView || item === sharedAlbumsListView || item === sourcesListView
    }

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

    // The album at a point of `source`, if any: {albumId, title, kind, expanded}.
    function albumAt(source, x, y) {
        const seen = sidebarScroll.mapFromItem(source, x, y)
        if (seen.x < 0 || seen.y < 0 || seen.x >= sidebarScroll.width || seen.y >= sidebarScroll.height)
            return null // a row there is scrolled out of sight
        if (newAlbumDropRow.visible) {
            const p = newAlbumDropRow.mapFromItem(source, x, y)
            if (p.x >= 0 && p.y >= 0 && p.x < newAlbumDropRow.width && p.y < newAlbumDropRow.height)
                return { albumId: "", title: "", kind: "new", expanded: false }
        }
        for (const list of [userAlbumsListView, sharedAlbumsListView]) {
            if (!list.visible)
                continue
            const p = list.mapFromItem(source, x, y)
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

    component SidebarHeading: Label {
        font.pixelSize: 11
        font.bold: true
        color: theme.colors.muted
    }

    component SidebarCount: Label {
        property int count: 0
        property bool lit: false
        text: {
            const _lang = translator.language
            return count.toLocaleString(Qt.locale(), 'f', 0)
        }
        font.pixelSize: 12
        color: lit ? theme.foreground : theme.colors.muted
    }

    component SidebarRow: Rectangle {
        id: row
        property bool isActive: false
        property int indent: 0
        property alias trailingRoom: rowLayout.anchors.rightMargin
        property alias spacing: rowLayout.spacing
        property alias acceptedButtons: rowMouse.acceptedButtons
        default property alias content: rowLayout.data
        signal clicked(var mouse)
        Layout.fillWidth: true
        Layout.preferredHeight: root.rowHeight
        radius: Math.min(4, theme.radius)
        color: isActive ? theme.colors.selection : rowMouse.containsMouse ? root.hoverColor : "transparent"
        border.width: 0
        border.color: theme.accent
        Accessible.role: Accessible.Button

        RowLayout {
            id: rowLayout
            anchors.fill: parent
            anchors.leftMargin: 10 + row.indent
            anchors.rightMargin: 10
        }
        MouseArea {
            id: rowMouse
            hoverEnabled: true
            anchors.fill: parent
            onClicked: mouse => row.clicked(mouse)
        }
    }

    // Tab reaches it and Return opens it; arrows stay with the grid's shortcuts.
    component SidebarStop: SidebarRow {
        id: stop
        required property string label
        signal activated()
        spacing: 8
        border.width: activeFocus ? 1 : 0
        activeFocusOnTab: true
        Accessible.name: label
        Accessible.onPressAction: activated()
        Keys.onReturnPressed: activated()
        Keys.onEnterPressed: activated()
        onClicked: mouse => { if (mouse.button === Qt.LeftButton) activated() }
        onActiveFocusChanged: if (activeFocus) root.revealSidebarItem(stop)
        // A row emptied by sync hides; it must not keep focus (and Return) while hidden.
        onVisibleChanged: if (!visible && activeFocus) root.focusReleased()
    }

    // A row with a name and a count: a view of its own, or a source.
    component SidebarPlainRow: SidebarStop {
        id: plainRow
        property alias count: plainCount.count
        property alias countShown: plainCount.visible
        signal opened()
        onActivated: {
            opened()
            root.focusReleased()
        }
        Label {
            text: plainRow.label
            textFormat: Text.PlainText // a source's name is stored data
            Layout.fillWidth: true
            elide: Text.ElideRight
        }
        SidebarCount {
            id: plainCount
            lit: plainRow.isActive
        }
    }

    // A row that opens a filtered library view (a media type, Recently Added, Edited).
    component SidebarViewRow: SidebarStop {
        id: viewRow
        required property string view
        property string glyph: ""
        property int count: 0
        property bool opening: false // it takes a moment, and the search icon may not be in sight
        isActive: backend.activeView === view
        // Hand focus to visible content, including compressed and Places views.
        onActivated: {
            backend.setView(view)
            root.focusReleased()
        }

        Text {
            objectName: "mediaTypeIcon"
            visible: viewRow.glyph !== ""
            text: viewRow.glyph
            font.family: "Chitra Media"
            font.pixelSize: 15
            color: viewRow.isActive ? theme.foreground : theme.colors.muted
            Layout.preferredWidth: 15
            Accessible.ignored: true
        }
        Label {
            text: viewRow.label
            Layout.fillWidth: true
            elide: Text.ElideRight
        }
        SidebarCount {
            count: viewRow.count
            color: viewRow.opening ? theme.accent : viewRow.isActive ? theme.foreground : theme.colors.muted
        }
    }

    // The row that folds a sidebar section (Q46): click or Return opens and closes it in place.
    component SidebarFoldRow: SidebarStop {
        id: foldRow
        required property bool open
        property int count: 0 // the rows the section holds
        Accessible.expandable: true
        Accessible.expanded: open

        Text {
            objectName: "foldChevron"
            text: foldRow.open ? root.glyphChevronDown
                               : root.rightToLeft ? root.glyphChevronLeft : root.glyphChevronRight
            font.family: "Chitra Media"
            font.pixelSize: 12
            color: theme.colors.muted
            horizontalAlignment: Text.AlignHCenter
            Layout.preferredWidth: 12
            Accessible.ignored: true
        }
        Label {
            text: foldRow.label
            Layout.fillWidth: true
            elide: Text.ElideRight
        }
        SidebarCount {
            objectName: "foldCount"
            count: foldRow.count
        }
    }

    // An album of the user's, a folder of them, or a Shared Album.
    component SidebarAlbumRow: SidebarStop {
        id: albumRow
        required property var modelData
        property bool shared: false
        property bool takesFiles: true
        readonly property bool isFolder: !shared && modelData.kind === "folder"
        readonly property bool isDropTarget: !isFolder && takesFiles && root.dropTarget !== null
                                             && root.dropTarget.albumId === modelData.albumId
        readonly property string coverKey: modelData.coverKey || ""
        property int thumbRetryRev: 0
        onCoverKeyChanged: thumbRetryRev = 0
        readonly property bool isActiveAlbum: backend.activeView === "album" && backend.activeAlbumId === modelData.albumId
        isActive: isActiveAlbum
        width: ListView.view ? ListView.view.width : 0
        height: root.rowHeight
        border.width: isDropTarget ? 2 : activeFocus ? 1 : 0
        trailingRoom: 8
        spacing: 7
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        label: modelData.title
        Accessible.expandable: isFolder
        Accessible.expanded: isFolder && Boolean(modelData.expanded)
        onActivated: {
            if (isFolder) {
                backend.toggleAlbumFolder(modelData.albumId)
            } else {
                backend.openAlbum(modelData.sourceId, modelData.albumId)
                root.focusReleased()
            }
        }
        function openMenu(x, y, fromKeyboard) {
            const count = modelData.itemCount || 0
            const canChange = shared ? modelData.canPost && backend.canPostFiles && backend.canUpload : backend.canAlbums
            if (!isFolder && (count > 0 || canChange)) {
                const p = mapToItem(null, x, y)
                root.albumMenuRequested(modelData.sourceId, modelData.albumId, modelData.title, count, shared, p.x, p.y,
                                        fromKeyboard ? albumRow : null)
            }
        }
        onClicked: mouse => { if (mouse.button === Qt.RightButton) openMenu(mouse.x, mouse.y, false) }
        function isMenuKey(event): bool {
            return event.key === Qt.Key_Menu || (event.key === Qt.Key_F10 && (event.modifiers & Qt.ShiftModifier) !== 0)
        }
        Keys.onShortcutOverride: event => { event.accepted = isMenuKey(event) } // before the photo's menu
        Keys.onPressed: event => {
            if (!isMenuKey(event))
                return
            openMenu(width / 2, height / 2, true)
            event.accepted = true
        }

        Connections {
            target: backend
            enabled: !albumRow.isFolder && albumRow.coverKey !== ""
            function onAssetThumbReady(key) {
                if (albumRow.coverKey === key)
                    albumRow.thumbRetryRev += 1
            }
        }

        Label {
            visible: albumRow.isFolder
            Layout.preferredWidth: 16
            horizontalAlignment: Text.AlignHCenter
            text: albumRow.modelData.expanded ? "▾" : "▸"
            font.pixelSize: 11
            color: theme.colors.muted
        }
        Rectangle {
            visible: !albumRow.isFolder
            Layout.preferredWidth: root.coverSize
            Layout.preferredHeight: root.coverSize
            radius: Math.min(4, theme.radius)
            clip: true
            color: albumRow.isActive ? theme.colors.lighter_background : theme.colors.selection

            Image {
                anchors.fill: parent
                asynchronous: true
                cache: false
                fillMode: Image.PreserveAspectCrop
                source: albumRow.modelData.coverUrl
                        ? albumRow.modelData.coverUrl + (albumRow.thumbRetryRev > 0 ? "?v=" + albumRow.thumbRetryRev : "")
                        : ""
                // Decode once at the max scaled cover size so resizing across 1440x900
                // never re-decodes or re-queries SQLite for every sidebar album.
                sourceSize: Qt.size(Math.ceil(28 * Screen.devicePixelRatio), Math.ceil(28 * Screen.devicePixelRatio))
            }
        }
        Label {
            textFormat: Text.PlainText
            text: albumRow.modelData.title
            Layout.fillWidth: true
            font.bold: albumRow.isFolder
            elide: Text.ElideRight
        }
        SidebarCount {
            visible: !albumRow.isFolder
            count: albumRow.modelData.itemCount || 0
            font.pixelSize: 11
            lit: albumRow.isActive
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
        onActiveFocusChanged: if (activeFocus) root.revealSidebarItem(combo)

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
                readonly property bool flipped: combo.compact ? root.rightToLeft : combo.mirrored
                leftPadding: combo.compact ? (flipped ? 18 : 4) : flipped ? 20 : 8 // the arrow's side
                rightPadding: combo.compact ? (flipped ? 4 : 18) : flipped ? 8 : 20
                LayoutMirroring.enabled: false // the padding above says which side is which
                horizontalAlignment: flipped ? Text.AlignRight : Text.AlignLeft
                text: combo.displayText
                font.pixelSize: 11
                color: combo.compact ? theme.colors.muted : theme.foreground
                verticalAlignment: Text.AlignVCenter
                elide: Text.ElideRight
            }
        }

        indicator: Text {
            anchors.right: parent.right
            anchors.rightMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            text: root.glyphChevronDown
            font.family: "Chitra Media"
            font.pixelSize: 10
            color: theme.colors.muted
        }

        background: Rectangle {
            implicitHeight: 26
            radius: Math.min(4, theme.radius)
            color: combo.hovered || combo.pressed
                   ? theme.colors.selection
                   : combo.compact ? "transparent" : theme.colors.lighter_background
            border.width: combo.compact && !combo.activeFocus ? 0 : 1
            border.color: combo.activeFocus ? theme.accent : theme.colors.selection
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
            x: combo.compact && !root.rightToLeft ? combo.width - width : 0
            y: combo.height + 2
            width: Math.max(combo.width, 148)
            padding: 4
            margins: combo.compact ? 4 : -1 // kept inside the window
            // Return and Space belong to the photos again once a choice is made or dismissed.
            onClosed: if (combo.activeFocus) root.focusReleased()
            contentItem: ListView {
                clip: true
                implicitHeight: contentHeight
                model: combo.popup.visible ? combo.delegateModel : null
                currentIndex: combo.highlightedIndex
                spacing: 1
            }
            background: Rectangle {
                radius: Math.min(6, theme.radius)
                color: theme.colors.lighter_background
                border.width: 1
                border.color: theme.colors.selection
            }
        }
    }

    color: theme.colors.lighter_background
    // Under the pointer: weaker than the selected row.
    readonly property color hoverColor: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.08)

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 12
        spacing: 8

        SyncStatus {
            id: syncHeaderControl
            Layout.fillWidth: true
            authMessage: root.authMessage
            applicationMenuOpen: root.applicationMenuOpen
            onApplicationMenuRequested: fromKeyboard => root.applicationMenuRequested(fromKeyboard)
            onAuthenticationRequested: root.authenticationRequested()
            onSignOutRequested: root.signOutRequested()
            onLibraryRemovalRequested: root.libraryRemovalRequested()
            onPreferencesRequested: root.preferencesRequested()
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

                    SidebarHeading {
                        text: qsTr("Library")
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
                            options: ["both", "personal", "shared"].map(key => ({ key, label: root.libraryName(key) }))
                            currentKey: backend.library
                            onChosen: key => backend.library = key
                            Accessible.name: qsTr("Library to show")
                        }
                    }
                }

                SidebarPlainRow {
                    objectName: "navAll"
                    isActive: backend.activeView === "all" && backend.activeSourceId === ""
                    label: qsTr("All Photos")
                    count: backend.allCount
                    onOpened: backend.showSource("")
                }

                SidebarPlainRow {
                    objectName: "navFavorites"
                    isActive: backend.activeView === "favorites"
                    label: qsTr("Favorites")
                    count: backend.favoritesCount
                    onOpened: backend.setView("favorites")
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

                SidebarPlainRow {
                    objectName: "navMap"
                    isActive: backend.activeView === "map"
                    label: qsTr("Places")
                    count: backend.geoCount
                    countShown: count > 0
                    onOpened: backend.openMap()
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
                    onActivated: backend.mediaTypesOpen = !backend.mediaTypesOpen
                }

                // A fixed model, so a count changing during sync keeps rows (and focus) alive;
                // a kind the library doesn't have hides its row.
                Repeater {
                    model: root.mediaTypes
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
                    onActivated: backend.utilitiesOpen = !backend.utilitiesOpen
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
                    visible: backend.userAlbums.count > 0 || backend.canAlbums || newAlbumDropRow.visible
                    Layout.fillWidth: true
                    Layout.topMargin: 6
                    spacing: 6

                    SidebarHeading {
                        objectName: "myAlbumsHeading"
                        Layout.fillWidth: true
                        Layout.minimumWidth: implicitWidth
                        text: qsTr("My Albums")
                    }

                    // An empty album (#573): asks for its name first.
                    IconButton {
                        id: newAlbumButton
                        objectName: "newAlbumButton"
                        visible: backend.canAlbums
                        implicitWidth: 26
                        implicitHeight: 26
                        glyph: root.glyphPlus
                        glyphSize: 11
                        focusPolicy: Qt.StrongFocus
                        tip: qsTr("New Album")
                        Keys.onReturnPressed: clicked()
                        Keys.onEnterPressed: clicked()
                        onActiveFocusChanged: if (activeFocus) root.revealSidebarItem(newAlbumButton)
                        // Gone with canAlbums: it must not keep focus (and Return) while hidden.
                        onVisibleChanged: if (!visible && activeFocus) root.focusReleased()
                        onClicked: backend.albumPicker?.openNew()
                    }

                    // The order of My Albums and Shared Albums, on whichever heading comes
                    // first (Q46).
                    SidebarCombo {
                        id: albumSortCombo
                        objectName: "albumSortCombo"
                        parent: backend.userAlbums.count > 0 ? myAlbumsHeadingRow : sharedAlbumsHeadingRow
                        compact: true
                        Layout.maximumWidth: naturalWidth
                        Layout.preferredWidth: naturalWidth
                        implicitHeight: 26
                        optionPrefix: "albumSortOption_"
                        options: [
                            { key: "recent", label: qsTr("Last Updated") },
                            { key: "count", label: qsTr("Most Photos") },
                            { key: "name_asc", label: qsTr("Name (A–Z)") },
                            { key: "name_desc", label: qsTr("Name (Z–A)") },
                            { key: "custom", label: qsTr("Apple Order") }
                        ]
                        currentKey: backend.albumSortOrder
                        onChosen: key => backend.setAlbumSortOrder(key)
                        Accessible.name: qsTr("Sort albums")
                    }
                }

                ListView {
                    id: userAlbumsListView
                    objectName: "userAlbumsList"
                    visible: backend.userAlbums.count > 0
                    interactive: false
                    Layout.fillWidth: true
                    Layout.preferredHeight: contentHeight
                    spacing: 2
                    model: backend.userAlbums
                    delegate: SidebarAlbumRow {
                        required property int index
                        objectName: "userAlbum_" + index
                        indent: Math.min(4, modelData.depth || 0) * 12
                    }
                }

                // Only while files are dragged over the window: a drop here makes an album
                // for them, after asking for its name (Q29, #237).
                Rectangle {
                    id: newAlbumDropRow
                    objectName: "newAlbumDropRow"
                    visible: root.filesDragged && backend.canAlbums
                    readonly property bool isDropTarget: root.dropTarget !== null
                                                         && root.dropTarget.kind === "new"
                    Layout.fillWidth: true
                    Layout.preferredHeight: root.rowHeight
                    radius: Math.min(4, theme.radius)
                    color: "transparent"
                    border.width: isDropTarget ? 2 : 1
                    border.color: isDropTarget ? theme.accent : theme.colors.selection
                    Accessible.role: Accessible.StaticText
                    Accessible.name: qsTr("New Album")
                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 10
                        anchors.rightMargin: 8
                        spacing: 7
                        LayoutMirroring.enabled: root.rightToLeft
                        LayoutMirroring.childrenInherit: true
                        Label {
                            Layout.preferredWidth: 22
                            horizontalAlignment: Text.AlignHCenter
                            text: "+"
                            font.pixelSize: 16
                            color: newAlbumDropRow.isDropTarget ? theme.accent : theme.colors.muted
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
                    visible: backend.sharedAlbums.count > 0
                    Layout.fillWidth: true
                    Layout.topMargin: 10
                    spacing: 6

                    SidebarHeading {
                        objectName: "sharedAlbumsHeading"
                        Layout.fillWidth: true
                        Layout.minimumWidth: implicitWidth
                        text: qsTr("Shared Albums")
                    }
                }

                ListView {
                    id: sharedAlbumsListView
                    objectName: "sharedAlbumsList"
                    visible: backend.sharedAlbums.count > 0
                    interactive: false
                    Layout.fillWidth: true
                    Layout.preferredHeight: contentHeight
                    spacing: 2
                    model: backend.sharedAlbums
                    delegate: SidebarAlbumRow {
                        required property int index
                        objectName: "sharedAlbum_" + index
                        shared: true
                        // Photos from the library are posted here, and files from other apps once uploaded (#670).
                        takesFiles: !root.filesDragged || (!!modelData.canPost && backend.canPostFiles)
                    }
                }

                // Nothing to choose between while iCloud is the only source.
                SidebarHeading {
                    objectName: "sourcesHeading"
                    visible: backend.sources.length > 1
                    Layout.topMargin: 10
                    text: qsTr("Sources")
                }

                ListView {
                    id: sourcesListView
                    objectName: "sourcesList"
                    visible: backend.sources.length > 1
                    interactive: false
                    Layout.fillWidth: true
                    Layout.preferredHeight: contentHeight
                    spacing: 2
                    model: backend.sources
                    delegate: SidebarPlainRow {
                        required property var modelData
                        width: ListView.view ? ListView.view.width : 0
                        height: root.rowHeight
                        trailingRoom: 8
                        spacing: 6
                        isActive: backend.activeSourceId === modelData.sourceId
                        label: modelData.label
                        count: modelData.itemCount
                        onOpened: backend.showSource(modelData.sourceId)
                    }
                }
            }
        }

        PrimaryButton {
            objectName: "sidebarSignInButton"
            focusPolicy: Qt.NoFocus
            Layout.fillWidth: true
            visible: root.signInAvailable
            text: backend.authState === "needs_2fa" ? qsTr("Enter Code") : qsTr("Sign in to iCloud")
            onClicked: root.authenticationRequested()
        }
    }
}

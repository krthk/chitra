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
    required property string glyphFamily
    required property string glyphChevronDown
    required property string glyphChevronRight
    required property string glyphChevronLeft
    required property string glyphPlus
    property real surfaceScale: 1.0
    readonly property int rowHeight: Math.round(34 * (1 + (surfaceScale - 1) * 0.35))
    readonly property int coverSize: Math.round(22 * (1 + (surfaceScale - 1) * 0.6))

    signal applicationMenuRequested(bool fromKeyboard)
    signal albumMenuRequested(string sourceId, string albumId, string title, int itemCount, bool shared, real sceneX, real sceneY)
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
        return item instanceof SidebarViewRow
            || item instanceof SidebarFoldRow
            || item instanceof SidebarCombo
            || item === newAlbumButton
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
        Layout.preferredHeight: root.rowHeight
        radius: Math.min(4, theme.radius)
        color: isActive ? theme.colors.selection
                           : viewMouse.containsMouse ? root.hoverColor : "transparent"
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
            root.focusReleased()
        }
        Keys.onReturnPressed: open()
        Keys.onEnterPressed: open()
        onActiveFocusChanged: if (activeFocus) root.revealSidebarItem(viewRow)
        // A row emptied by sync hides; it must not keep focus (and Return) while hidden.
        onVisibleChanged: if (!visible && activeFocus) root.focusReleased()

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: 10 + viewRow.indent
            anchors.rightMargin: 10
            spacing: 8
            Text {
                objectName: "mediaTypeIcon"
                visible: viewRow.glyph !== ""
                text: viewRow.glyph
                font.family: root.glyphFamily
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
            id: viewMouse
            hoverEnabled: true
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
        Layout.preferredHeight: root.rowHeight
        radius: Math.min(4, theme.radius)
        color: foldMouse.containsMouse ? root.hoverColor : "transparent"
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
        onActiveFocusChanged: if (activeFocus) root.revealSidebarItem(foldRow)
        onVisibleChanged: if (!visible && activeFocus) root.focusReleased()

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            spacing: 8
            Text {
                objectName: "foldChevron"
                text: foldRow.open ? root.glyphChevronDown
                                   : root.rightToLeft ? root.glyphChevronLeft : root.glyphChevronRight
                font.family: root.glyphFamily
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
            id: foldMouse
            hoverEnabled: true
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
                color: combo.compact ? (theme.colors.muted || theme.foreground) : theme.foreground
                verticalAlignment: Text.AlignVCenter
                elide: Text.ElideRight
            }
        }

        indicator: Text {
            anchors.right: parent.right
            anchors.rightMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            text: root.glyphChevronDown
            font.family: root.glyphFamily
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
                color: theme.colors.lighter_background || theme.background
                border.width: 1
                border.color: theme.colors.selection || theme.foreground
            }
        }
    }

    color: theme.colors.lighter_background || theme.background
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
                            options: ["both", "personal", "shared"].map(key => ({ key, label: root.libraryName(key) }))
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
                    Layout.preferredHeight: root.rowHeight
                    radius: Math.min(4, theme.radius)
                    color: isActive ? theme.colors.selection
                           : allMouse.containsMouse ? root.hoverColor : "transparent"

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
                        id: allMouse
                        hoverEnabled: true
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
                    Layout.preferredHeight: root.rowHeight
                    radius: Math.min(4, theme.radius)
                    color: isActive ? theme.colors.selection
                           : favMouse.containsMouse ? root.hoverColor : "transparent"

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
                        id: favMouse
                        hoverEnabled: true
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
                    Layout.preferredHeight: root.rowHeight
                    radius: Math.min(4, theme.radius)
                    color: isActive ? theme.colors.selection
                           : mapMouse.containsMouse ? root.hoverColor : "transparent"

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
                        id: mapMouse
                        hoverEnabled: true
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
                    visible: backend.userAlbums.count > 0 || backend.canAlbums || newAlbumDropRow.visible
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

                    // An empty album (#573): asks for its name first. Drawn as Main.qml's icon buttons are.
                    Button {
                        id: newAlbumButton
                        objectName: "newAlbumButton"
                        visible: backend.canAlbums
                        implicitWidth: 26
                        implicitHeight: 26
                        padding: 0
                        leftPadding: 0 // Material sets these itself, which `padding` doesn't undo
                        rightPadding: 0
                        topPadding: 0
                        bottomPadding: 0
                        topInset: 0
                        bottomInset: 0
                        hoverEnabled: true
                        focusPolicy: Qt.StrongFocus
                        Accessible.role: Accessible.Button
                        Accessible.name: qsTr("New Album")
                        ToolTip.visible: hovered
                        ToolTip.delay: 400
                        ToolTip.text: qsTr("New Album")
                        background: Rectangle {
                            radius: Math.min(6, theme.radius)
                            color: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b,
                                           newAlbumButton.down ? 0.2 : newAlbumButton.hovered ? 0.1 : 0)
                            border.width: newAlbumButton.activeFocus ? 1 : 0
                            border.color: theme.accent
                        }
                        contentItem: Text {
                            text: root.glyphPlus
                            font.family: root.glyphFamily
                            font.pixelSize: 11
                            color: theme.foreground
                            horizontalAlignment: Text.AlignHCenter
                            verticalAlignment: Text.AlignVCenter
                            Accessible.ignored: true
                        }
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
                    visible: backend.userAlbums.count > 0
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
                        readonly property bool isDropTarget: !isFolder && root.dropTarget !== null
                                                             && root.dropTarget.albumId === modelData.albumId
                        readonly property string coverKey: modelData.coverKey || ""
                        property int thumbRetryRev: 0
                        onCoverKeyChanged: thumbRetryRev = 0
                        width: ListView.view ? ListView.view.width : 0
                        height: root.rowHeight
                        radius: Math.min(4, theme.radius)
                        color: isActiveAlbum ? theme.colors.selection
                           : userAlbumMouse.containsMouse ? root.hoverColor : "transparent"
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
                                Layout.preferredWidth: root.coverSize
                                Layout.preferredHeight: root.coverSize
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
                                    // Decode once at the max scaled cover size so resizing across 1440x900
                                    // never re-decodes or re-queries SQLite for every sidebar album.
                                    sourceSize: Qt.size(
                                        Math.ceil(28 * Screen.devicePixelRatio),
                                        Math.ceil(28 * Screen.devicePixelRatio)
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
                            id: userAlbumMouse
                            hoverEnabled: true
                            anchors.fill: parent
                            acceptedButtons: Qt.LeftButton | Qt.RightButton
                            onClicked: mouse => {
                                if (mouse.button === Qt.RightButton) {
                                    const count = Number(userAlbumDelegate.modelData.itemCount || 0)
                                    if (!userAlbumDelegate.isFolder && (backend.canAlbums || count > 0)) {
                                        const p = mapToItem(null, mouse.x, mouse.y)
                                        root.albumMenuRequested(userAlbumDelegate.modelData.sourceId,
                                                                userAlbumDelegate.modelData.albumId,
                                                                userAlbumDelegate.modelData.title,
                                                                count, false, p.x, p.y)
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
                    visible: root.filesDragged && backend.canAlbums
                    readonly property bool isDropTarget: root.dropTarget !== null
                                                         && root.dropTarget.kind === "new"
                    Layout.fillWidth: true
                    Layout.preferredHeight: root.rowHeight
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
                        LayoutMirroring.enabled: root.rightToLeft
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
                    visible: backend.sharedAlbums.count > 0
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
                    visible: backend.sharedAlbums.count > 0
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
                        // Photos from the library are posted here, and files from other apps once uploaded (#670).
                        readonly property bool isDropTarget: (!root.filesDragged || (!!modelData.canPost && backend.canPostFiles))
                                                             && root.dropTarget !== null
                                                             && root.dropTarget.albumId === modelData.albumId
                        readonly property string coverKey: modelData.coverKey || ""
                        property int thumbRetryRev: 0
                        onCoverKeyChanged: thumbRetryRev = 0
                        width: ListView.view ? ListView.view.width : 0
                        height: root.rowHeight
                        radius: Math.min(4, theme.radius)
                        color: isActiveAlbum ? theme.colors.selection
                           : sharedAlbumMouse.containsMouse ? root.hoverColor : "transparent"
                        border.width: isDropTarget ? 2 : 0
                        border.color: theme.accent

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
                                Layout.preferredWidth: root.coverSize
                                Layout.preferredHeight: root.coverSize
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
                                    // Decode once at the max scaled cover size so resizing across 1440x900
                                    // never re-decodes or re-queries SQLite for every sidebar album.
                                    sourceSize: Qt.size(
                                        Math.ceil(28 * Screen.devicePixelRatio),
                                        Math.ceil(28 * Screen.devicePixelRatio)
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
                            id: sharedAlbumMouse
                            hoverEnabled: true
                            anchors.fill: parent
                            acceptedButtons: Qt.LeftButton | Qt.RightButton
                            onClicked: mouse => {
                                if (mouse.button === Qt.RightButton) {
                                    const count = Number(sharedAlbumDelegate.modelData.itemCount || 0)
                                    if (count > 0) {
                                        const p = mapToItem(null, mouse.x, mouse.y)
                                        root.albumMenuRequested(sharedAlbumDelegate.modelData.sourceId,
                                                                sharedAlbumDelegate.modelData.albumId,
                                                                sharedAlbumDelegate.modelData.title,
                                                                count, true, p.x, p.y)
                                    }
                                } else {
                                    backend.openAlbum(sharedAlbumDelegate.modelData.sourceId, sharedAlbumDelegate.modelData.albumId)
                                }
                            }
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
                        height: root.rowHeight
                        radius: Math.min(4, theme.radius)
                        color: isActiveSource ? theme.colors.selection
                           : sourceMouse.containsMouse ? root.hoverColor : "transparent"

                        Accessible.role: Accessible.Button
                        Accessible.name: String(sourceDelegate.modelData.label || "")
                        Accessible.onPressAction: backend.showSource(sourceDelegate.modelData.sourceId)

                        MouseArea {
                            id: sourceMouse
                            hoverEnabled: true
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
            visible: root.signInAvailable
            text: backend.authState === "needs_2fa" ? qsTr("Enter Code") : qsTr("Sign in to iCloud")
            onClicked: root.authenticationRequested()
        }
    }
}

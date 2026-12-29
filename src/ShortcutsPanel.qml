// Keyboard Shortcuts (?, #513): the content of the help popup, loaded by Main.qml on first
// open, so its rows cost nothing until then. Groups of shortcuts in one to three columns,
// with a field that narrows them down as you type.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Templates as T

Item {
    id: root
    objectName: "shortcutsPanel"

    property var backendRef: null
    property var themeObj: null
    property string languageKey: "en"
    property bool rightToLeft: false
    property string glyphFamily: ""
    property string searchGlyph: ""

    signal closeRequested()

    readonly property color fg: themeObj ? themeObj.foreground : "white"
    readonly property color bg: themeObj ? themeObj.background : "black"
    readonly property color muted: themeObj ? (themeObj.colors.muted || themeObj.foreground) : "gray"
    readonly property color line: themeObj ? themeObj.colors.selection : "#333"
    readonly property color accent: themeObj ? themeObj.accent : "#4DA3FF"
    readonly property int cornerRadius: themeObj ? themeObj.radius : 8

    // Each row's `combos` are its alternatives, each a list of keys pressed together. Key
    // names aren't translated.
    readonly property var groups: {
        const _lang = root.languageKey
        const b = root.backendRef
        const demo = Boolean(b && b.demoMode) // no iCloud library to refresh or pause
        const canUpload = Boolean(b && b.canUpload)
        const list = [
            { id: "move", title: qsTr("Move around"), rows: [
                { combos: [["←"], ["→"], ["↑"], ["↓"], ["H"], ["J"], ["K"], ["L"]], action: qsTr("Move between photos") },
                { combos: [["PgUp"], ["PgDn"]], action: qsTr("A page up or down") },
                { combos: [["Home"], ["End"]], action: qsTr("First or last photo") },
                { combos: [["g", "g"], ["G"]], action: qsTr("Go to the top or the bottom") },
                { combos: [["["], ["]"]], action: qsTr("Go to the month above or below") },
                { combos: [["Ctrl", "G"]], action: qsTr("Go to a date") },
                { combos: [["Alt", "←"], ["Alt", "→"]], action: qsTr("Go back or forward (or the mouse side buttons)") }
            ] },
            { id: "search", title: qsTr("Search and add"), rows: [
                { combos: [["/"], ["Ctrl", "F"]], action: qsTr("Search photos, or places in Places") },
                { combos: [["↓"]], action: qsTr("Go to suggestions, then to the photos") },
                { combos: [["←"], ["→"], ["Enter"]], action: qsTr("Choose a suggestion") },
                { combos: [["Del"]], action: qsTr("Remove a recent search") },
                { combos: [["Shift", "←"], ["Shift", "→"]], action: qsTr("Stretch the chosen dates") },
                { combos: [["Esc"]], action: qsTr("Go back, close suggestions, or clear the search") },
                { combos: [["Ctrl", "Shift", "I"]], action: qsTr("Add photos to iCloud"), hidden: !canUpload },
                { combos: [["Ctrl", "V"]], action: qsTr("Add copied photos or files"), hidden: !canUpload },
                // Works for files already added, whatever has become of adding since.
                { combos: [["Ctrl", "Z"]], action: qsTr("Undo adding files"),
                  hidden: !canUpload && !(b && b.uploads.undoText !== "") },
                { combos: [["R"]], action: qsTr("Sync now"), hidden: demo },
                { combos: [["Shift", "R"]], action: qsTr("Pause or resume syncing"), hidden: demo }
            ] },
            { id: "views", title: qsTr("Views"), rows: [
                { combos: [["1"], ["2"], ["3"], ["4"]], action: qsTr("Switch Years / Months / Days / All Photos") },
                { combos: [["+"], ["-"], ["0"], ["Ctrl", "="], ["Ctrl", "-"], ["Ctrl", "0"]], action: qsTr("Larger, smaller or automatic thumbnails") },
                { combos: [["Ctrl", "wheel"], ["pinch"]], action: qsTr("Resize thumbnails, out to Months and Years") },
                { combos: [["P"]], action: qsTr("Open or close Places") },
                { combos: [["+"], ["-"], ["0"]], action: qsTr("Zoom the map") },
                { combos: [["T"]], action: qsTr("Switch timeline style") },
                { combos: [["S"]], action: qsTr("Show or hide the sidebar") },
                { combos: [["I"]], action: qsTr("Show or hide photo info; hold to peek") },
                { combos: [["Shift", "L"]], action: qsTr("Switch between both libraries, Personal and Shared"), hidden: !(b && b.hasSharedLibrary) }
            ] },
            { id: "select", title: qsTr("Select"), rows: [
                { combos: [["X"]], action: qsTr("Select or deselect the photo") },
                { combos: [["Shift", "X"]], action: qsTr("Select or deselect the photo’s whole day") },
                { combos: [["Ctrl", "A"]], action: qsTr("Select every photo in the view") },
                { combos: [["Shift", "Click"]], action: qsTr("Select a range") },
                { combos: [["Ctrl", "Click"]], action: qsTr("Add or remove one") },
                { combos: [["Esc"]], action: qsTr("Clear the selection") }
            ] },
            { id: "photos", title: qsTr("Photos"), rows: [
                { combos: [["Enter"], ["Space"]], action: qsTr("Open photo") },
                { combos: [["F"]], action: qsTr("Add to or remove from favorites"), hidden: !(b && b.canFavorite) },
                { combos: [["A"]], action: qsTr("Add photos to an album"), hidden: !(b && b.canAlbums) },
                { combos: [["Ctrl", "C"]], action: qsTr("Copy photo or video to clipboard") },
                { combos: [["Ctrl", "Shift", "S"]], action: qsTr("Export as JPEG, PNG, TIFF, or PDF") },
                { combos: [["Ctrl", "S"]], action: qsTr("Export originals") },
                { combos: [["Ctrl", "O"]], action: qsTr("Open photo or video with another app") },
                { combos: [["Del"], ["Backspace"]], action: qsTr("Delete photo or video, or remove it from an album"),
                  hidden: !(b && b.canDelete) },
                { combos: [["Ctrl", "Z"]], action: qsTr("Undo removing photos from an album"), hidden: !(b && b.canAlbums) },
                { combos: [["Menu"], ["Shift", "F10"]], action: qsTr("Open context menu") }
            ] },
            { id: "viewer", title: qsTr("In a photo or video"), rows: [
                { combos: [["←"], ["→"]], action: qsTr("Previous or next") },
                { combos: [["←"], ["→"], ["↑"], ["↓"], ["H"], ["J"], ["K"], ["L"]], action: qsTr("Pan a zoomed photo") },
                { combos: [["+"], ["-"], ["0"], ["1"]], action: qsTr("Zoom in, out, fit or 100%") },
                { combos: [["Space"]], action: qsTr("Play or pause a video, or close a photo") },
                { combos: [["←"], ["→"]], action: qsTr("Seek in a playing video") },
                { combos: [[","], ["."]], action: qsTr("One frame back or forward") },
                { combos: [["Shift", "Space"], ["Hold"]], action: qsTr("Play Live Photo") },
                { combos: [["M"]], action: qsTr("Mute or unmute video") },
                { combos: [["Shift", "S"]], action: qsTr("Slideshow: Esc ends, ← → step, Space pauses") },
                { combos: [["Esc"]], action: qsTr("Zoom to fit, then close") }
            ] },
            { id: "chitra", title: "Chitra", rows: [
                { combos: [["Ctrl", ","]], action: qsTr("Preferences") },
                { combos: [["D"]], action: qsTr("Diagnostics and cache") },
                { combos: [["!"]], action: qsTr("Mark something that felt slow or wrong"), hidden: !(b && b.recording) },
                { combos: [["?"]], action: qsTr("Show or hide the shortcuts") },
                { combos: [["Q"]], action: qsTr("Quit") }
            ] }
        ]
        for (const group of list)
            group.rows = group.rows.filter(row => !row.hidden)
        return list
    }

    // The group for where the user is, drawn in the accent colour.
    readonly property string currentGroup: !backendRef ? "" : backendRef.viewerOpen ? "viewer"
                                           : backendRef.selectedCount > 0 ? "select" : ""

    readonly property var words: field.text.toLowerCase().split(/\s+/).filter(word => word !== "")
    readonly property bool anyMatch: groups.some(group => group.rows.some(row => matches(row, group.title)))

    function keysText(combos: var): string {
        // "g g" is one key pressed twice, not two together.
        return combos.map(combo => combo.join(combo[0] === combo[1] ? " " : "+")).join(" / ")
    }

    function matches(row: var, title: string): bool {
        if (words.length === 0)
            return true
        const text = [keysText(row.combos), row.action, title].join(" ").toLowerCase()
        return words.every(word => text.includes(word))
    }

    // Each time the popup opens.
    function reset() {
        field.clear()
        scroll.contentY = 0
    }

    function scrollBy(distance: real) {
        scroll.contentY = Math.max(0, Math.min(scroll.contentHeight - scroll.height, scroll.contentY + distance))
    }

    readonly property int columnGap: 28
    readonly property int groupGap: 12
    readonly property int minColumnWidth: 290
    readonly property int columnCount: Math.max(1, Math.min(3, Math.floor((width + columnGap) / (minColumnWidth + columnGap))))
    readonly property real columnWidth: (width - (columnCount - 1) * columnGap) / columnCount

    // Where each group goes: in reading order, split so that the tallest column is as short
    // as possible.
    readonly property var arrangement: {
        const heights = []
        for (let i = 0; i < groupRepeater.count; ++i) {
            const group = groupRepeater.itemAt(i) as ShortcutGroup
            heights.push(group && group.shown ? group.implicitHeight : 0)
        }
        const fill = limit => {
            const places = []
            let column = 0, bottom = 0, tallest = 0
            for (const height of heights) {
                let y = bottom > 0 ? bottom + root.groupGap : 0
                if (height > 0 && y > 0 && y + height > limit) {
                    ++column
                    y = 0
                }
                places.push({ column: column, y: y })
                if (height > 0)
                    bottom = y + height
                tallest = Math.max(tallest, bottom)
            }
            return { places: places, columns: column + 1, height: tallest }
        }
        let best = fill(Number.POSITIVE_INFINITY) // one column
        for (let first = 0; first < heights.length; ++first) {
            let limit = -root.groupGap
            for (let last = first; last < heights.length; ++last) {
                if (heights[last] === 0)
                    continue
                limit += root.groupGap + heights[last]
                const candidate = fill(limit)
                if (candidate.columns <= root.columnCount && candidate.height < best.height)
                    best = candidate
            }
        }
        return best
    }

    // The height with every group shown: the popup stays where that puts it while a filter
    // makes it shorter, so the field doesn't move under the user's typing.
    property real fullHeight: 0
    implicitHeight: header.implicitHeight + column.spacing
                    + (anyMatch ? arrangement.height : nothing.implicitHeight)
    onImplicitHeightChanged: if (field.text === "") fullHeight = implicitHeight

    LayoutMirroring.enabled: rightToLeft
    LayoutMirroring.childrenInherit: true

    component ShortcutRow: Item {
        id: shortcutRow
        required property var modelData
        property string groupTitle: ""
        readonly property string keys: root.keysText(modelData.combos)
        objectName: "shortcutRow"
        visible: root.matches(modelData, groupTitle)
        implicitHeight: Math.max(keyFlow.implicitHeight, actionLabel.implicitHeight)
        Accessible.role: Accessible.ListItem
        Accessible.name: qsTr("%1, %2").arg(keys).arg(modelData.action)

        Flow {
            id: keyFlow
            objectName: "shortcutKeys"
            anchors.left: parent.left
            anchors.verticalCenter: parent.verticalCenter
            width: 132
            spacing: 8
            Repeater {
                model: shortcutRow.modelData.combos
                delegate: Row {
                    id: comboRow
                    required property var modelData
                    spacing: 3
                    // Ctrl+G reads left to right in every language.
                    LayoutMirroring.enabled: false
                    Repeater {
                        model: comboRow.modelData
                        delegate: KeyCap {
                            bg: root.bg
                            fg: root.fg
                            cornerRadius: root.cornerRadius
                        }
                    }
                }
            }
        }
        Label {
            id: actionLabel
            objectName: "shortcutAction"
            anchors.left: keyFlow.right
            anchors.leftMargin: 10
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            text: shortcutRow.modelData.action
            wrapMode: Text.Wrap
            font.pixelSize: 13
            color: root.fg
            horizontalAlignment: Text.AlignLeft
            Accessible.ignored: true
        }
    }

    component ShortcutGroup: Column {
        id: shortcutGroup
        required property var modelData
        readonly property bool shown: modelData.rows.some(row => root.matches(row, modelData.title))
        objectName: "shortcutGroup_" + modelData.id
        visible: shown
        spacing: 4

        Label {
            objectName: "shortcutHeading"
            width: parent.width
            bottomPadding: 2
            text: shortcutGroup.modelData.title
            font.pixelSize: 11
            font.bold: true
            font.capitalization: Font.AllUppercase
            elide: Text.ElideRight
            horizontalAlignment: Text.AlignLeft
            color: shortcutGroup.modelData.id === root.currentGroup ? root.accent : root.muted
            Accessible.role: Accessible.Heading
            Accessible.name: text
        }
        Repeater {
            model: shortcutGroup.modelData.rows
            delegate: ShortcutRow {
                groupTitle: shortcutGroup.modelData.title
                width: shortcutGroup.width
            }
        }
    }

    ColumnLayout {
        id: column
        anchors.fill: parent
        spacing: 12

        RowLayout {
            id: header
            Layout.fillWidth: true
            spacing: 16

            Label {
                text: qsTr("Keyboard Shortcuts")
                font.pixelSize: 16
                font.bold: true
                color: root.fg
            }

            // The template: the style's own field floats its placeholder over the border.
            T.TextField {
                id: field
                objectName: "shortcutFilter"
                focus: true
                Layout.fillWidth: true
                Layout.preferredHeight: 32
                leftPadding: root.rightToLeft ? 10 : 32
                rightPadding: root.rightToLeft ? 32 : 10
                topPadding: 0
                bottomPadding: 0
                horizontalAlignment: TextInput.AlignLeft // mirrored, whatever is typed
                verticalAlignment: TextInput.AlignVCenter
                font.pixelSize: 13
                color: root.fg
                selectionColor: root.accent
                selectedTextColor: root.themeObj ? root.themeObj.accentForeground : "black"
                selectByMouse: true
                Accessible.name: qsTr("Filter shortcuts")
                background: Rectangle {
                    radius: Math.min(6, root.cornerRadius)
                    color: root.bg
                    border.color: field.activeFocus ? root.accent : root.line
                    Label {
                        objectName: "shortcutFilterPlaceholder"
                        visible: field.length === 0 && field.preeditText === ""
                        anchors.left: parent.left
                        anchors.leftMargin: 34
                        anchors.right: parent.right
                        anchors.rightMargin: 10
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("Filter shortcuts")
                        elide: Text.ElideRight
                        font.pixelSize: 13
                        horizontalAlignment: Text.AlignLeft
                        color: root.muted
                        Accessible.ignored: true
                    }
                    Label {
                        anchors.left: parent.left
                        anchors.leftMargin: 10
                        anchors.verticalCenter: parent.verticalCenter
                        text: root.searchGlyph
                        font.family: root.glyphFamily
                        font.pixelSize: 14
                        color: root.muted
                        Accessible.ignored: true
                    }
                }
                onTextChanged: scroll.contentY = 0

                Keys.onPressed: event => {
                    if (event.key === Qt.Key_Escape && text !== "")
                        clear()
                    else if (event.text === "?" && text === "") {
                        if (!event.isAutoRepeat) // still held from opening the panel
                            root.closeRequested()
                    } else if (event.key === Qt.Key_Up)
                        root.scrollBy(-60)
                    else if (event.key === Qt.Key_Down)
                        root.scrollBy(60)
                    else if (event.key === Qt.Key_PageUp)
                        root.scrollBy(-scroll.height * 0.9)
                    else if (event.key === Qt.Key_PageDown)
                        root.scrollBy(scroll.height * 0.9)
                    else
                        return
                    event.accepted = true
                }
            }

            Label {
                text: qsTr("Press Esc to close")
                font.pixelSize: 12
                color: root.muted
            }
        }

        Label {
            id: nothing
            objectName: "shortcutsNoMatch"
            visible: !root.anyMatch
            Layout.fillWidth: true
            Layout.fillHeight: true
            text: qsTr("No matching shortcuts.")
            font.pixelSize: 13
            color: root.muted
            horizontalAlignment: Text.AlignLeft
        }

        Flickable {
            id: scroll
            objectName: "helpScroll"
            visible: root.anyMatch
            Layout.fillWidth: true
            Layout.fillHeight: true
            contentWidth: width
            contentHeight: root.arrangement.height
            clip: true
            boundsBehavior: Flickable.StopAtBounds

            WheelScroller {
                objectName: "helpWheelScroller"
                flickable: scroll
            }

            Repeater {
                id: groupRepeater
                model: root.groups
                delegate: ShortcutGroup {
                    required property int index
                    readonly property var place: root.arrangement.places[index] ?? { column: 0, y: 0 }
                    readonly property int slot: root.rightToLeft ? root.columnCount - 1 - place.column : place.column
                    x: slot * (root.columnWidth + root.columnGap)
                    y: place.y
                    width: root.columnWidth
                }
            }
        }
    }
}

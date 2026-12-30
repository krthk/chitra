// The shelf under the search field (#697): recent searches, people, places and years to pick from, and
// Dates…, which opens the date picker in the shelf's place. Main.qml loads it when the field is first used,
// between the bar and the photos, which move down for it: nothing covers them. A pick adds its chip to the
// field and searches at once (backend.search.pick*()), and the keyboard stays where it was. The lists are
// search.suggestions', counted only while this is open (`active`); until new ones are there the old stay.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Templates as T

FocusScope {
    id: root
    objectName: "searchShelf"

    property var field: null // PhotoSearchField
    property var themeObj: null
    property var translatorRef: null // for lists of names
    property string languageKey: "en"
    property string glyphFamily: ""
    property string glyphBack: "" // pointing back, in the direction the language reads
    property bool open: false // the field is in use
    property real surfaceScale: 1.0

    readonly property var search: field ? field.search : null
    readonly property var suggestions: search ? search.suggestions : null
    readonly property var chips: search ? search.chips : []
    readonly property bool mirrored: LayoutMirroring.enabled

    readonly property color fg: themeObj ? themeObj.foreground : "white"
    readonly property color muted: themeObj ? (themeObj.colors.muted || themeObj.foreground) : "gray"
    readonly property color accent: themeObj ? themeObj.accent : "#4DA3FF"
    readonly property color surface: themeObj ? (themeObj.colors.lighter_background || themeObj.colors.selection) : "#333"
    readonly property color line: themeObj ? (themeObj.colors.selection || muted) : "#444"
    readonly property color background: themeObj ? themeObj.background : "black"

    // "" shows the tiles; "months" or "days" the date picker.
    property string mode: ""
    readonly property bool picking: mode !== ""

    // Shown once there is something to show: at first, when the first lists are here.
    property bool everReady: false
    readonly property bool hasContent: Boolean(suggestions) && (suggestions.people.length > 0 || suggestions.places.length > 0
                                                               || suggestions.years.length > 0 || suggestions.months.length > 0
                                                               || suggestions.recents.length > 0 || suggestions.towns.length > 0)
    readonly property bool filled: everReady && hasContent
    readonly property bool shown: (open || lingering) && filled
    // Emptied (a recount found nothing to offer) while it has the keyboard: the keyboard goes back to the field, or the
    // arrows and Enter would work a shelf no longer on screen.
    onFilledChanged: if (!filled && activeFocus) focusField()
    // Closed, but kept on screen a moment longer: linger().
    property bool lingering: false
    // Nothing to offer, rather than lists still being counted.
    readonly property bool empty: everReady && !hasContent
    readonly property bool menuOpen: recentMenu.visible
    // The window counts the field as in use while the keyboard is here.
    readonly property bool holdsKeyboard: activeFocus || menuOpen

    implicitHeight: Math.round(128 * surfaceScale) // the tiles and the date picker alike: the photos stay put between them
    clip: true

    // A click into the photos closed it: its room stays until a second click of a double-click could come, so that it
    // opens the photo the first one was on.
    function linger() {
        lingering = true
        lingerTimer.restart()
    }
    Timer {
        id: lingerTimer
        interval: Qt.styleHints.mouseDoubleClickInterval
        onTriggered: root.lingering = false
    }

    // After a pick by mouse, the tiles or pictures move under the pointer: the second click of a double-click there
    // would pick what came there. A click elsewhere is one of its own. `at`: where in the window.
    property point clickedAt
    function pauseClicks(at) {
        clickedAt = at
        clickPause.restart()
    }
    function secondClick(at) {
        const near = Qt.styleHints.startDragDistance
        return clickPause.running && Math.abs(at.x - clickedAt.x) <= near && Math.abs(at.y - clickedAt.y) <= near
    }
    Timer {
        id: clickPause
        interval: Qt.styleHints.mouseDoubleClickInterval
    }
    readonly property bool clicksPaused: clickPause.running

    // Typing goes on in the field, from anywhere here.
    Keys.onShortcutOverride: event => { if (field) field.overrideShortcut(event) }

    function setActive() {
        if (!suggestions)
            return
        suggestions.active = open
        suggestions.typed = typedWord
    }
    onTypedWordChanged: if (suggestions) suggestions.typed = typedWord
    onOpenChanged: {
        if (open)
            lingering = false
        setActive()
        if (!open) // after a moment: a menu that takes the keyboard closes it for no longer than that
            Qt.callLater(() => { if (!root.open) root.reset() })
    }
    onSuggestionsChanged: {
        setActive()
        if (suggestions && suggestions.ready)
            everReady = true
    }
    Component.onCompleted: {
        if (field)
            field.shelf = root
        setActive()
        if (suggestions && suggestions.ready)
            everReady = true
        syncMonths()
    }
    Component.onDestruction: {
        if (field && field.shelf === root)
            field.shelf = null
        if (suggestions)
            suggestions.active = false
    }

    function reset() {
        mode = ""
        currentTile = 0
        pendingFirst = 0
        pendingLast = 0
    }

    Connections {
        target: root.suggestions
        function onReadyChanged() {
            if (root.suggestions.ready)
                root.everReady = true
        }
        function onChanged() { root.syncMonths() }
        function onDaysChanged() { root.syncDays() }
        function onForgotten() { root.everReady = false } // the next library's lists wait to be whole too
    }
    Connections {
        target: root.field
        function onTyped() { // back to the tiles, which follow what is typed
            if (root.picking)
                root.mode = ""
        }
    }

    // Up: back to the field.
    function focusField() {
        if (field)
            field.focusInput()
    }

    // The shelf is one stop: Down goes on to the photos and Tab to what is next, mostly them. Shift+Tab goes back to
    // the field, and Up a level back at a time (the days to their months, those to the tiles, the tiles to the field).
    function moveOut(event) {
        if (!field)
            return false
        if (event.key === Qt.Key_Tab || event.key === Qt.Key_Down)
            field.leave(event.key === Qt.Key_Tab)
        else if (event.key === Qt.Key_Up && picking)
            back()
        else if (event.key === Qt.Key_Up || event.key === Qt.Key_Backtab)
            focusField()
        else
            return false
        return true
    }

    // From the field (Down, Tab): the first tile, or the picker.
    function focusTiles() {
        if (!picking)
            currentTile = Math.min(currentTile, tiles.length - 1)
        root.forceActiveFocus(Qt.TabFocusReason)
    }

    // What is typed narrows the tiles: names with a word that starts with the last word typed, in capitals or
    // not, with accents or without, and with a hyphen or a space.
    function fold(text) {
        return suggestions ? suggestions.folded(String(text)) : ""
    }
    readonly property string typedWord: {
        if (!field || !field.edited)
            return ""
        const last = /(\S+)$/.exec(field.text)
        return last ? fold(last[1]) : ""
    }
    function matches(label) {
        return typedWord === "" || (" " + root.fold(label)).includes(" " + typedWord)
    }
    // Where the words typed last that a tile's name begins with start in the field ("thomas jef" for Thomas
    // Jefferson, "jef" alone too): a pick takes them all. -1: none. Of a guess, the last stands for `guess`.
    function typedPartOf(label, guess) {
        if (!field)
            return -1
        const name = " " + root.fold(label)
        const words = []
        const word = /\S+/g
        for (let match = word.exec(field.text); match; match = word.exec(field.text))
            words.push({ text: root.fold(match[0]), at: match.index })
        if (guess && words.length > 0)
            words[words.length - 1].text = guess
        for (let first = 0; first < words.length; ++first) {
            if (name.includes(" " + words.slice(first).map(word => word.text).join(" ")))
                return words[first].at
        }
        return -1
    }

    // The tiles that fit, by kind.
    readonly property var recentItems: suggestions
        ? suggestions.recents.filter(recent => recent.names.some(name => root.matches(name))) : []
    readonly property var peopleItems: suggestions ? suggestions.people.filter(person => root.matches(person.name)).concat(root.guessed("person")) : []
    // Then the few groups and towns that what is typed finds (#744): there can be thousands.
    readonly property var placeItems: suggestions ? suggestions.places.filter(place => root.matches(place.label)).concat(suggestions.towns, root.guessed("place"))
                                                  : []
    function guessed(kind) {
        return suggestions.guesses.filter(guess => guess.kind === kind)
    }
    readonly property var yearItems: suggestions ? suggestions.years.filter(year => root.matches(year.year) || root.matches(year.label)) : []

    // Tiles are as wide as they can be when few are shown, all alike, between these.
    // On larger monitors, frame/card dimensions scale with surfaceScale and the second pass
    // packs by packTileWidth so wide shelves show fewer, more readable cards.
    readonly property int frameSize: Math.round(64 * surfaceScale)
    // Decode at a constant max size across monitor resizes so faces/covers aren't re-read or re-cached.
    readonly property int maxFaceDecodePx: Math.ceil(88 * Screen.devicePixelRatio)
    readonly property int maxTogetherFaceDecodePx: Math.ceil(32 * Screen.devicePixelRatio)
    readonly property int maxCoverDecodeW: Math.ceil(190 * Screen.devicePixelRatio)
    readonly property int maxCoverDecodeH: Math.ceil(88 * Screen.devicePixelRatio)
    readonly property int maxDateCoverDecodeW: Math.ceil(120 * Screen.devicePixelRatio)
    readonly property int maxDateCoverDecodeH: Math.ceil(74 * Screen.devicePixelRatio)
    readonly property int minTileWidth: Math.round(88 * surfaceScale)
    readonly property int maxTileWidth: Math.round(140 * surfaceScale)
    readonly property int packTileWidth: Math.round((88 + 32 * Math.min(1, (surfaceScale - 1.0) / 0.25)) * surfaceScale)
    readonly property int tileGap: Math.round(8 * surfaceScale)
    readonly property int groupGap: Math.round(20 * surfaceScale)
    readonly property int sideMargin: Math.round(16 * surfaceScale)
    readonly property int labelFontSize: Math.round(12 * (1 + (surfaceScale - 1) * 0.5))
    readonly property int countFontSize: Math.round(11 * (1 + (surfaceScale - 1) * 0.45))

    // As many as fit, without scrolling: the first of every kind before a second of any, and then people first.
    // The order of each kind is the one the lists have.
    function fill(lengths, room) {
        const counts = lengths.map(() => 0)
        let used = 0
        const add = (kind, tileCost) => {
            if (counts[kind] >= lengths[kind])
                return true
            const cost = tileCost + (used === 0 ? 0 : counts[kind] === 0 ? root.groupGap : root.tileGap)
            if (used + cost > room)
                return false
            used += cost
            ++counts[kind]
            return true
        }
        for (let kind = 0; kind < lengths.length; ++kind) {
            if (!add(kind, root.minTileWidth))
                return counts
        }
        for (;;) {
            const before = used
            for (const kind of [1, 0, 2, 3]) {
                if (!add(kind, root.packTileWidth))
                    return counts
            }
            if (used === before)
                return counts
        }
    }

    readonly property var tiles: {
        const kinds = [{ kind: "recent", items: recentItems }, { kind: "person", items: peopleItems },
                       { kind: "place", items: placeItems }, { kind: "year", items: yearItems }]
        const room = width - 2 * sideMargin - minTileWidth - groupGap // Dates… is always there
        const counts = fill(kinds.map(kind => kind.items.length), room)
        const out = []
        kinds.forEach((kind, k) => {
            for (let i = 0; i < counts[k]; ++i)
                out.push({ kind: kind.kind, data: kind.items[i], index: i, lead: out.length === 0 ? 0 : i === 0 ? groupGap : tileGap })
        })
        out.push({ kind: "dates", data: null, index: 0, lead: out.length === 0 ? 0 : groupGap })
        return out
    }
    readonly property int tileWidth: {
        let gaps = 0
        for (const tile of tiles)
            gaps += tile.lead
        return Math.max(minTileWidth, Math.min(maxTileWidth, Math.floor((width - 2 * sideMargin - gaps) / Math.max(1, tiles.length))))
    }
    property int currentTile: 0
    onTilesChanged: currentTile = Math.max(0, Math.min(currentTile, tiles.length - 1))

    // Who is chosen already, and how the last one looks: the tiles of those in photos with them show it.
    readonly property var chosenPeople: chips.filter(chip => chip.kind === "person").map(chip => chip.label)
    readonly property string chosenFace: suggestions ? suggestions.chosenFace : ""

    function count(photos) {
        return Number(photos).toLocaleString(Qt.locale(), 'f', 0)
    }

    function tileName(tile) {
        const _lang = root.languageKey
        const data = tile.data
        switch (tile.kind) {
        case "recent":
            return qsTr("Recent search: %1").arg(data.label)
        case "person":
            if (data.photos < 0)
                return data.name
            if (data.together && chosenPeople.length > 0) {
                const others = translatorRef ? translatorRef.formatList(chosenPeople) : chosenPeople.join(", ")
                return qsTr("%1, in %Ln photos with %2", "", data.photos).arg(data.name).arg(others)
            }
            return qsTr("%1, %Ln photos", "", data.photos).arg(data.name)
        case "place":
        case "year":
            return data.photos < 0 ? data.label : qsTr("%1, %Ln photos", "", data.photos).arg(data.label)
        }
        return qsTr("Dates…")
    }

    // A tile was picked: its chip, and the search for it, at once. A tile that the last typed word found
    // takes that word: it is the chip now.
    function pickTile(tile, byKeyboard) {
        if (!tile || !search)
            return
        if (tile.kind === "dates") {
            search.recordShelf("pick", "dates")
            const date = chips.find(chip => chip.kind === "date")
            openDates(date ? date.firstDay : 0, date ? date.lastDay : 0, byKeyboard)
            return
        }
        // The names it was found by, as the lists match them. A recent search is all of what is searched for.
        const labels = tile.kind === "person" ? [tile.data.name] : tile.kind === "year" ? [tile.data.year, tile.data.label]
            : tile.kind === "place" ? [tile.data.label].concat(tile.data.names || []) : []
        let typed = tile.kind === "recent" ? 0 : -1 // where the words it takes start: the most of them
        for (const label of typedWord !== "" ? labels : []) {
            const at = typedPartOf(label, tile.data.guess)
            if (at >= 0 && (typed < 0 || at < typed))
                typed = at
        }
        const rest = field ? field.typedBefore(typed) : undefined // in place of the description
        let picked = false
        if (tile.kind === "recent")
            picked = search.pickRecent(tile.data.index)
        else if (tile.kind === "person")
            picked = search.pickPerson(tile.data.name, rest)
        else if (tile.kind === "place")
            picked = tile.data.town ? search.pickTown(tile.data.town, rest)
                : tile.data.lat !== undefined ? search.pickNearTown(tile.data.name, tile.data.lat, tile.data.lon, rest)
                : search.pickPlace(tile.data.id, rest)
        else if (tile.kind === "year")
            picked = search.pickDates(tile.data.firstDay, tile.data.lastDay, rest)
        if (picked)
            search.recordShelf("pick", tile.kind)
        if (picked && field)
            field.pickedFrom(typed)
        else if (tile.kind === "recent" && field)
            field.revert() // it is the search shown already: only what was typed goes
    }

    function forgetRecent(index, focusAfter) {
        suggestions.forgetRecent(index)
        if (focusAfter)
            focusAfter.forceActiveFocus(Qt.OtherFocusReason)
    }

    function openMenu(tile, sceneX, sceneY, byKeyboard) {
        recentMenu.recent = tile.data.index
        recentMenu.focusAfter = byKeyboard || !field ? root : field
        recentMenu.openAt(sceneX, sceneY, byKeyboard, recentMenu.focusAfter)
    }

    // The date picker.

    property var monthsModel: []
    property var daysModel: []
    property var barsModel: []
    property string monthsJson: ""
    property string barsJson: ""
    property string daysJson: ""
    // Only another list is a new model: the row would jump back to its start for the same one, and a drag along it end.
    function syncMonths() {
        if (!suggestions)
            return
        const months = JSON.stringify(suggestions.months), bars = JSON.stringify(suggestions.bars)
        if (bars !== barsJson) {
            barsJson = bars
            barsModel = suggestions.bars
        }
        if (months === monthsJson)
            return
        monthsJson = months
        const first = monthsModel.length === 0
        keepPlace("months", () => { root.monthsModel = root.suggestions.months })
        if (first && mode === "months") // opened before the months were counted
            Qt.callLater(() => root.scrollTo(root.chosenFirst > 0 ? root.chosenFirst : root.newest))
    }
    function syncDays() {
        const json = JSON.stringify(suggestions.days)
        if (json === daysJson)
            return
        daysJson = json
        keepPlace("days", () => { root.daysModel = root.suggestions.days })
    }
    // The row shown gets another list (a count that came after the shelf opened): the dates in sight stay there, and
    // the keyboard on its date, rather than both going back to the start of the row.
    function keepPlace(row, replace) {
        const shown = mode === row && pictures.count > 0
        const current = shown ? pictureModel[pictures.currentIndex] : undefined
        const middle = shown ? pictureModel[pictureAt(pictures.width / 2)] : undefined
        replace()
        const at = entry => {
            const index = pictureModel.findIndex(other => other.lastDay >= entry.firstDay)
            return index < 0 ? pictureModel.length - 1 : index
        }
        if (current)
            pictures.currentIndex = at(current)
        if (middle)
            pictures.positionViewAtIndex(at(middle), ListView.Center)
    }

    readonly property var pictureModel: mode === "days" ? daysModel : monthsModel
    // Shift and the arrows begin again in another row, or one opened again.
    onPictureModelChanged: {
        pictureKeys.anchorIndex = -1
        picturesMouse.cancel() // a count brought other pictures: those a drag went over aren't where they were
    }
    onBarsModelChanged: timelineMouse.cancel()
    onModeChanged: pictureKeys.anchorIndex = -1
    // The days shown, of the months from one to another.
    property int daysFirst: 0
    property int daysLast: 0

    // The chosen stretch: the date chip's, or what a drag would choose.
    readonly property var dateChip: chips.find(chip => chip.kind === "date") || null
    property int pendingFirst: 0
    property int pendingLast: 0
    readonly property int chosenFirst: pendingFirst > 0 ? pendingFirst : dateChip ? dateChip.firstDay : 0
    readonly property int chosenLast: pendingFirst > 0 ? pendingLast : dateChip ? dateChip.lastDay : 0

    // The stretch Shift goes on from: the last pick's, also while its photos are still on their way and the field
    // doesn't have it yet; or null.
    function pickedDates() {
        const picked = search ? search.pickedDates() : null
        return picked && picked.firstDay > 0 ? picked : null
    }

    function dateOf(day) {
        return new Date(Math.floor(day / 10000), Math.floor(day / 100) % 100 - 1, day % 100)
    }
    function monthStart(day) {
        return Math.floor(day / 100) * 100 + 1
    }
    function monthEnd(day) {
        const date = dateOf(day)
        return Math.floor(day / 100) * 100 + new Date(date.getFullYear(), date.getMonth() + 1, 0).getDate()
    }
    function spanDays(first, last) {
        return Math.round((dateOf(last) - dateOf(first)) / 86400000) + 1
    }

    // Opens on the chosen stretch, or else the newest months.
    function openDates(first, last, byKeyboard) {
        syncMonths()
        mode = "months"
        if (first > 0)
            showStretch(first, last)
        else
            Qt.callLater(() => root.scrollTo(root.newest))
        if (byKeyboard)
            root.forceActiveFocus(Qt.TabFocusReason)
    }

    // A stretch shorter than about two months is shown as days, a longer one as months.
    function showStretch(first, last) {
        if (spanDays(first, last) <= 62)
            showDays(monthStart(first), monthEnd(last), first)
        else
            showMonths(first)
    }
    function showDays(first, last, at) {
        daysFirst = first
        daysLast = last
        mode = "days"
        suggestions.loadDays(first, last)
        syncDays()
        Qt.callLater(() => root.scrollTo(at))
    }
    function showMonths(at) {
        mode = "months"
        Qt.callLater(() => root.scrollTo(at))
    }
    readonly property int newest: 99991231
    // The picture of this day, or the first after it (or else the last), in sight.
    function scrollTo(day) {
        pictureKeys.anchorIndex = -1 // Shift and the arrows begin again where it is now
        const model = pictureModel
        let index = model.findIndex(entry => entry.lastDay >= day)
        if (index < 0)
            index = model.length - 1
        pictures.currentIndex = index
        if (day === newest)
            pictures.positionViewAtEnd()
        else
            pictures.positionViewAtIndex(index, ListView.Center)
    }

    // Back: days to their months, months to the tiles.
    function back() {
        if (mode === "days") {
            mode = "months"
            const at = daysFirst
            Qt.callLater(() => root.scrollTo(at))
        } else {
            mode = ""
            currentTile = tiles.length - 1 // Dates…
        }
    }

    function pickStretch(first, last) {
        if (!search)
            return
        if (!search.pickDates(Math.min(first, last), Math.max(first, last), field ? field.typedBefore(-1) : undefined))
            return
        search.recordShelf("pick", "stretch")
        if (field)
            field.pickedFrom(-1)
    }

    // A click on a picture, Enter or a screen reader's press: a month shows its days, a day is chosen. The keyboard is
    // there now, and Shift and the arrows begin again from it.
    function choose(index) {
        const entry = pictureModel[index]
        if (!entry)
            return
        pictureKeys.anchorIndex = -1
        pictures.currentIndex = index
        pickStretch(entry.firstDay, entry.lastDay)
        if (mode === "months")
            showDays(entry.firstDay, entry.lastDay, entry.firstDay)
    }

    // The picture at a point of the row, or -1.
    function pictureAt(x) {
        for (const dx of [0, -pictures.spacing, pictures.spacing]) {
            const index = pictures.indexAt(pictures.contentX + x + dx, pictures.contentY + pictures.height / 2)
            if (index >= 0)
                return index
        }
        return -1
    }

    // The row scrolls, by so many pixels to the end (newer).
    function scrollPictures(by) {
        const max = pictures.originX + Math.max(0, pictures.contentWidth - pictures.width)
        pictures.contentX = Math.max(pictures.originX, Math.min(max, pictures.contentX + by))
    }

    // Where in the timeline the row is: the bars of the first and last pictures in sight. A bar is a month, or more
    // (suggestions.bars).
    function barOf(day) {
        const bars = barsModel
        if (bars.length === 0 || day <= 0)
            return -1
        let low = 0, high = bars.length - 1
        while (low < high) {
            const middle = (low + high) >> 1
            if (bars[middle].lastDay < day)
                low = middle + 1
            else
                high = middle
        }
        return low
    }

    // The tiles.
    Item {
        id: tileKeys
        objectName: "searchShelfTiles"
        anchors.fill: parent
        visible: !root.picking
        focus: !root.picking
        Accessible.role: Accessible.List
        Accessible.name: {
            const _lang = root.languageKey
            return qsTr("Suggestions")
        }

        Keys.onPressed: event => {
            const tile = root.tiles[root.currentTile]
            const forward = (event.key === Qt.Key_Right) !== root.mirrored
            if (event.key === Qt.Key_Left || event.key === Qt.Key_Right) {
                root.currentTile = Math.max(0, Math.min(root.tiles.length - 1, root.currentTile + (forward ? 1 : -1)))
            } else if (event.key === Qt.Key_Home || event.key === Qt.Key_End) {
                root.currentTile = (event.key === Qt.Key_Home) ? 0 : root.tiles.length - 1
            } else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter || event.key === Qt.Key_Space) {
                root.pickTile(tile, true)
            } else if (event.key === Qt.Key_Delete && tile && tile.kind === "recent") {
                root.forgetRecent(tile.data.index, null)
            } else if (tile && tile.kind === "recent" && (event.key === Qt.Key_Menu
                                                          || (event.key === Qt.Key_F10 && (event.modifiers & Qt.ShiftModifier)))) {
                const item = tileRepeater.itemAt(root.currentTile)
                const at = item.mapToItem(null, item.width / 2, item.height / 2)
                root.openMenu(tile, at.x, at.y, true)
            } else if (!root.moveOut(event) && !(root.field && root.field.takeKey(event))) {
                return
            }
            event.accepted = true
        }

        Row {
            anchors.left: parent.left
            anchors.leftMargin: root.sideMargin
            anchors.top: parent.top
            anchors.bottom: parent.bottom

            Repeater {
                id: tileRepeater
                model: root.tiles

                delegate: Item {
                    id: tile
                    required property var modelData
                    required property int index
                    readonly property var entry: modelData.data
                    readonly property bool person: modelData.kind === "person"
                    readonly property bool current: root.currentTile === index && tileKeys.activeFocus
                    objectName: "searchShelfTile_" + modelData.kind + "_" + modelData.index
                    width: modelData.lead + root.tileWidth
                    height: parent ? parent.height : root.implicitHeight
                    Accessible.role: Accessible.Button
                    Accessible.name: root.tileName(modelData)
                    Accessible.focusable: true
                    Accessible.focused: current
                    Accessible.onPressAction: root.pickTile(tile.modelData, false)

                    Item {
                        id: body
                        anchors.right: parent.right
                        width: root.tileWidth
                        height: parent.height

                        Rectangle {
                            id: frame
                            y: Math.round(14 * root.surfaceScale)
                            anchors.horizontalCenter: parent.horizontalCenter
                            width: tile.person ? root.frameSize : root.tileWidth
                            height: root.frameSize
                            radius: tile.person ? root.frameSize / 2 : Math.min(6, root.themeObj ? root.themeObj.radius : 6)
                            color: tile.person && picture.status === Image.Ready ? "transparent" : root.surface
                            clip: !tile.person
                            border.width: tile.current ? 2 : 0
                            border.color: root.accent

                            CoverImage {
                                id: picture
                                objectName: "picture"
                                anchors.fill: parent
                                anchors.margins: tile.current && !tile.person ? 2 : 0 // inside the focus border
                                visible: source !== ""
                                source: !tile.entry ? "" : tile.person ? tile.entry.face : (tile.entry.cover || "")
                                asynchronous: true
                                // A face is already cropped around its person.
                                focusX: tile.person || !tile.entry ? undefined : tile.entry.focusX
                                focusY: tile.person || !tile.entry ? undefined : tile.entry.focusY
                                clip: tile.person || tile.current // else the frame clips
                                sourceSize: tile.person ? Qt.size(root.maxFaceDecodePx, root.maxFaceDecodePx)
                                                        : Qt.size(root.maxCoverDecodeW, root.maxCoverDecodeH)
                                opacity: hover.hovered ? 0.88 : 1
                            }
                            // Someone without a picture: the initial.
                            Text {
                                visible: tile.person && (picture.status === Image.Null || picture.status === Image.Error)
                                anchors.centerIn: parent
                                textFormat: Text.PlainText
                                text: tile.person ? Array.from(tile.entry.name)[0].toLocaleUpperCase() : ""
                                font.pixelSize: Math.round(28 * root.surfaceScale)
                                color: root.muted
                                Accessible.ignored: true
                            }
                            CalendarIcon {
                                visible: tile.modelData.kind === "dates"
                                anchors.centerIn: parent
                            }
                        }
                        // A focus ring round a face.
                        Rectangle {
                            visible: tile.person && tile.current
                            anchors.centerIn: frame
                            width: frame.width + 6
                            height: width
                            radius: width / 2
                            color: "transparent"
                            border.width: 2
                            border.color: root.accent
                        }
                        // In photos with the one chosen last: their face, small, at the corner.
                        Rectangle {
                            objectName: "togetherFace"
                            visible: tile.person && tile.entry.together && root.chosenFace !== ""
                            anchors.right: frame.right
                            anchors.bottom: frame.bottom
                            anchors.rightMargin: -Math.round(6 * root.surfaceScale)
                            anchors.bottomMargin: -Math.round(2 * root.surfaceScale)
                            width: Math.round(26 * root.surfaceScale)
                            height: Math.round(26 * root.surfaceScale)
                            radius: width / 2
                            color: root.background
                            Image {
                                anchors.fill: parent
                                anchors.margins: 2
                                source: parent.visible ? root.chosenFace : ""
                                asynchronous: true
                                sourceSize: Qt.size(root.maxTogetherFaceDecodePx, root.maxTogetherFaceDecodePx)
                            }
                        }
                        // A recent search: a clock in the corner.
                        Rectangle {
                            visible: tile.modelData.kind === "recent"
                            anchors.right: frame.right
                            anchors.bottom: frame.bottom
                            anchors.margins: 4
                            width: Math.round(18 * root.surfaceScale)
                            height: Math.round(18 * root.surfaceScale)
                            radius: width / 2
                            color: root.background
                            opacity: 0.9
                            Rectangle {
                                anchors.centerIn: parent
                                width: Math.round(12 * root.surfaceScale)
                                height: Math.round(12 * root.surfaceScale)
                                radius: width / 2
                                color: "transparent"
                                border.width: 1.5
                                border.color: root.fg
                            }
                            Rectangle { // the hands
                                x: parent.width / 2 - 0.75
                                y: Math.round(5 * root.surfaceScale)
                                width: 1.5
                                height: 4.5 * root.surfaceScale
                                color: root.fg
                            }
                            Rectangle {
                                x: parent.width / 2 - 0.75
                                y: parent.height / 2 - 0.75
                                width: 3.5 * root.surfaceScale
                                height: 1.5
                                color: root.fg
                            }
                        }

                        // The name with the whole width, and how many photos under it.
                        Column {
                            id: label
                            anchors.top: frame.bottom
                            anchors.topMargin: Math.round(5 * root.surfaceScale)
                            anchors.horizontalCenter: parent.horizontalCenter
                            width: root.tileWidth
                            readonly property string name: {
                                const _lang = root.languageKey
                                const data = tile.entry
                                switch (tile.modelData.kind) {
                                case "recent": return data.label
                                case "person": return data.name
                                case "place": return data.label
                                case "year": return data.label
                                }
                                return qsTr("Dates…")
                            }
                            readonly property string photos: tile.entry && tile.entry.photos !== undefined && tile.entry.photos >= 0
                                                             && tile.modelData.kind !== "recent" ? root.count(tile.entry.photos) : ""

                            Text {
                                id: nameText
                                objectName: "tileName"
                                width: parent.width
                                horizontalAlignment: Text.AlignHCenter
                                textFormat: Text.PlainText
                                text: label.name
                                elide: Text.ElideRight
                                // A recent search has no count: its chips have two lines.
                                wrapMode: tile.modelData.kind === "recent" ? Text.Wrap : Text.NoWrap
                                maximumLineCount: tile.modelData.kind === "recent" ? 2 : 1
                                font.pixelSize: root.labelFontSize
                                color: root.fg
                                Accessible.ignored: true
                            }
                            Text {
                                objectName: "tileCount"
                                visible: label.photos !== ""
                                width: parent.width
                                horizontalAlignment: Text.AlignHCenter
                                textFormat: Text.PlainText
                                text: label.photos
                                font.pixelSize: root.countFontSize
                                color: root.muted
                                Accessible.ignored: true
                            }
                        }

                        PlainToolTip {
                            objectName: "tileTip"
                            themeObj: root.themeObj
                            text: label.name
                            visible: hover.hovered && nameText.truncated
                            delay: 500
                        }

                        HoverHandler {
                            id: hover
                            cursorShape: Qt.PointingHandCursor
                        }
                        MouseArea {
                            anchors.fill: parent
                            acceptedButtons: tile.modelData.kind === "recent" ? Qt.LeftButton | Qt.RightButton : Qt.LeftButton
                            onClicked: mouse => {
                                const at = mapToItem(null, mouse.x, mouse.y)
                                if (mouse.button === Qt.LeftButton && root.secondClick(at))
                                    return // the second click of a double-click, on what came under it
                                root.currentTile = tile.index
                                if (mouse.button === Qt.RightButton) {
                                    root.openMenu(tile.modelData, at.x, at.y, false)
                                } else {
                                    root.pauseClicks(at)
                                    root.pickTile(tile.modelData, false)
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // The date picker: Back, then the months (or days) as pictures in one row, with the timeline under them.
    Item {
        id: picker
        objectName: "searchDates"
        anchors.fill: parent
        visible: root.picking

        function open() { // bin/qa shot opens it so
            root.openDates(0, 0, false)
        }

        T.Button {
            id: backButton
            objectName: "searchDatesBack"
            anchors.left: parent.left
            anchors.leftMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            focusPolicy: Qt.TabFocus
            implicitWidth: backRow.implicitWidth + 16
            implicitHeight: Math.round(30 * (1 + (root.surfaceScale - 1) * 0.4))
            text: {
                const _lang = root.languageKey
                return qsTr("Back")
            }
            Accessible.role: Accessible.Button
            Accessible.name: text
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            onClicked: root.back()
            background: Rectangle {
                radius: Math.min(6, root.themeObj ? root.themeObj.radius : 6)
                color: backButton.hovered ? root.surface : "transparent"
                border.width: backButton.activeFocus ? 2 : 1
                border.color: backButton.activeFocus ? root.accent : root.line
            }
            contentItem: Item {
                Row {
                    id: backRow
                    anchors.centerIn: parent
                    spacing: 4
                    Text {
                        text: root.glyphBack
                        font.family: root.glyphFamily
                        font.pixelSize: 12
                        color: root.fg
                        anchors.verticalCenter: parent.verticalCenter
                        Accessible.ignored: true
                    }
                    Text {
                        text: backButton.text
                        font.pixelSize: 12
                        color: root.fg
                        anchors.verticalCenter: parent.verticalCenter
                        Accessible.ignored: true
                    }
                }
            }
        }

        Item {
            id: pictureKeys
            objectName: "searchDatesKeys"
            anchors.fill: pictures
            focus: root.picking
            property int anchorIndex: -1 // where Shift and the arrows began
            Accessible.role: Accessible.List
            Accessible.name: {
                const _lang = root.languageKey
                return qsTr("Dates")
            }

            Keys.onPressed: event => {
                const forward = (event.key === Qt.Key_Right) !== root.mirrored
                if (event.key === Qt.Key_Left || event.key === Qt.Key_Right) {
                    const next = Math.max(0, Math.min(pictures.count - 1, pictures.currentIndex + (forward ? 1 : -1)))
                    if (event.modifiers & Qt.ShiftModifier) {
                        if (anchorIndex < 0)
                            anchorIndex = pictures.currentIndex
                        const from = root.pictureModel[anchorIndex], to = root.pictureModel[next]
                        if (from && to)
                            root.pickStretch(Math.min(from.firstDay, to.firstDay), Math.max(from.lastDay, to.lastDay))
                    } else {
                        anchorIndex = -1
                    }
                    pictures.currentIndex = next
                    pictures.positionViewAtIndex(next, ListView.Contain)
                } else if (event.key === Qt.Key_Home || event.key === Qt.Key_End) {
                    anchorIndex = -1
                    pictures.currentIndex = event.key === Qt.Key_Home ? 0 : pictures.count - 1
                    pictures.positionViewAtIndex(pictures.currentIndex, ListView.Contain)
                } else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter || event.key === Qt.Key_Space) {
                    anchorIndex = -1
                    root.choose(pictures.currentIndex)
                } else if (!root.moveOut(event) && !(root.field && root.field.takeKey(event))) {
                    return
                }
                event.accepted = true
            }
        }

        ListView {
            id: pictures
            objectName: "searchDatesPictures"
            anchors.left: backButton.right
            anchors.leftMargin: 12
            anchors.right: parent.right
            anchors.rightMargin: root.sideMargin
            y: Math.round(8 * root.surfaceScale)
            height: Math.round(72 * root.surfaceScale)
            orientation: ListView.Horizontal
            interactive: false // a drag chooses; the wheel scrolls
            spacing: Math.round(6 * root.surfaceScale)
            clip: true
            cacheBuffer: 320
            model: root.pictureModel
            highlightFollowsCurrentItem: false

            delegate: Item {
                id: cell
                required property var modelData
                required property int index
                readonly property bool chosen: root.chosenFirst > 0 && modelData.lastDay >= root.chosenFirst && modelData.firstDay <= root.chosenLast
                readonly property bool current: ListView.isCurrentItem && pictureKeys.activeFocus
                // Where a year (or among days, a month) begins.
                readonly property bool turn: {
                    const before = root.pictureModel[index - 1]
                    return Boolean(before) && (root.mode === "days" ? Math.floor(before.firstDay / 100) !== Math.floor(modelData.firstDay / 100)
                                                                     : before.year !== modelData.year)
                }
                readonly property string label: root.mode === "days" ? modelData.name : modelData.label
                objectName: "searchDatesPicture_" + modelData.firstDay
                width: Math.max(Math.round(72 * root.surfaceScale), cellLabel.implicitWidth + 4) // a label with its year in whole
                height: pictures.height
                Accessible.role: Accessible.ListItem
                Accessible.name: {
                    const _lang = root.languageKey
                    return cell.modelData.photos < 0 ? cell.label : qsTr("%1, %Ln photos", "", cell.modelData.photos).arg(cell.label)
                }
                Accessible.selectable: true
                Accessible.selected: chosen
                Accessible.focusable: true
                Accessible.focused: current
                Accessible.onPressAction: root.choose(cell.index)

                Rectangle {
                    objectName: "yearTurn"
                    visible: cell.turn
                    anchors.right: parent.left
                    anchors.rightMargin: 2
                    y: Math.round(4 * root.surfaceScale)
                    width: 1
                    height: Math.round(48 * root.surfaceScale)
                    color: root.line
                }
                Rectangle {
                    id: cover
                    width: parent.width
                    height: Math.round(54 * root.surfaceScale)
                    radius: Math.min(5, root.themeObj ? root.themeObj.radius : 5)
                    color: root.surface
                    clip: true
                    CoverImage {
                        objectName: "cover"
                        anchors.fill: parent
                        anchors.margins: cell.chosen && cell.current ? 4 : cell.chosen || cell.current ? 2 : 0
                        source: cell.modelData.cover
                        focusX: cell.modelData.focusX
                        focusY: cell.modelData.focusY
                        clip: cell.chosen || cell.current // else the box clips
                        asynchronous: true
                        sourceSize: Qt.size(root.maxDateCoverDecodeW, root.maxDateCoverDecodeH)
                    }
                    // The keyboard's ring outside, the chosen stretch's inside it: both show where they meet.
                    Rectangle {
                        objectName: "focusRing"
                        anchors.fill: parent
                        radius: parent.radius
                        color: "transparent"
                        visible: cell.current
                        border.width: 2
                        border.color: root.fg
                    }
                    Rectangle {
                        anchors.fill: parent
                        anchors.margins: cell.current ? 2 : 0
                        radius: Math.max(0, parent.radius - anchors.margins)
                        color: "transparent"
                        visible: cell.chosen
                        border.width: 2
                        border.color: root.accent
                    }
                }
                Row {
                    id: cellLabel
                    // Of a picture mostly out of sight at an end of the row, only a few letters would show.
                    readonly property real middle: cell.x + cell.width / 2 - pictures.contentX
                    opacity: middle < 0 || middle > pictures.width ? 0 : 1
                    anchors.top: cover.bottom
                    anchors.topMargin: 4
                    anchors.horizontalCenter: parent.horizontalCenter
                    spacing: 3
                    Text {
                        textFormat: Text.PlainText
                        text: cell.label
                        font.pixelSize: root.countFontSize
                        color: cell.chosen ? root.accent : root.fg
                        Accessible.ignored: true
                    }
                    Text {
                        id: photosText
                        visible: cell.modelData.photos >= 0
                        textFormat: Text.PlainText
                        text: root.count(cell.modelData.photos)
                        font.pixelSize: root.countFontSize
                        color: root.muted
                        Accessible.ignored: true
                    }
                }
            }
        }

        // Press, drag across and let go: the stretch from the first to the last; Shift: from the one chosen.
        MouseArea {
            id: picturesMouse
            objectName: "searchDatesPicturesMouse"
            anchors.fill: pictures
            property int from: -1
            property int to: -1
            property var base: null // with Shift: the stretch chosen, which it goes on from
            cursorShape: Qt.PointingHandCursor

            function pend() {
                const a = root.pictureModel[Math.min(from, to)], b = root.pictureModel[Math.max(from, to)]
                if (!a || !b)
                    return
                if (base) {
                    root.pendingFirst = Math.min(base.firstDay, a.firstDay)
                    root.pendingLast = Math.max(base.lastDay, b.lastDay)
                } else {
                    root.pendingFirst = a.firstDay
                    root.pendingLast = b.lastDay
                }
            }
            onPressed: mouse => {
                from = to = root.pictureAt(mouse.x)
                base = (mouse.modifiers & Qt.ShiftModifier) ? root.pickedDates() : null
                if (from >= 0) {
                    pictures.currentIndex = from
                    pictureKeys.anchorIndex = -1
                }
            }
            onPositionChanged: mouse => {
                if (from < 0)
                    return
                if (mouse.x < 24) // at the ends the row moves on
                    root.scrollPictures(-16)
                else if (mouse.x > width - 24)
                    root.scrollPictures(16)
                const at = root.pictureAt(Math.max(0, Math.min(width - 1, mouse.x)))
                if (at >= 0 && at !== to)
                    to = at
                if (to !== from || base)
                    pend()
            }
            onReleased: mouse => {
                const first = from, last = to
                const extended = base
                from = to = -1
                base = null
                root.pendingFirst = root.pendingLast = 0
                if (first < 0)
                    return
                const a = root.pictureModel[Math.min(first, last)], b = root.pictureModel[Math.max(first, last)]
                if (!a || !b)
                    return
                if (extended) // all it went over, with the stretch chosen: as it showed
                    root.pickStretch(Math.min(extended.firstDay, a.firstDay), Math.max(extended.lastDay, b.lastDay))
                else if (first === last) {
                    // A month opens its days under the pointer: the second click of a double-click isn't one of them.
                    const at = mapToItem(null, mouse.x, mouse.y)
                    if (root.secondClick(at))
                        return
                    if (root.mode === "months")
                        root.pauseClicks(at)
                    root.choose(first)
                } else
                    root.pickStretch(a.firstDay, b.lastDay)
            }
            onCanceled: cancel()
            function cancel() {
                if (from < 0)
                    return
                from = to = -1
                base = null
                root.pendingFirst = root.pendingLast = 0
            }
        }

        // The wheel over the row and the timeline, as everywhere in the app: a third of the row a notch, further as
        // the wheel spins faster; a touchpad follows the fingers.
        WheelScroller {
            id: picturesWheel
            objectName: "searchDatesWheelScroller"
            flickable: pictures
            scrollOrientation: Qt.Horizontal
            pixelsPerNotch: Math.min(480, pictures.width / 3)
        }
        WheelHandler {
            orientation: Qt.Horizontal
            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
            enabled: picturesWheel.enabled
            onWheel: event => picturesWheel.scroll(event)
        }

        // Photos per month of the whole library, the part the row shows, and the chosen stretch.
        Item {
            id: timeline
            objectName: "searchDatesTimeline"
            anchors.left: pictures.left
            anchors.right: pictures.right
            anchors.top: pictures.bottom
            anchors.topMargin: Math.round(10 * root.surfaceScale)
            height: Math.round(34 * root.surfaceScale)
            Accessible.role: Accessible.Chart
            Accessible.name: {
                const _lang = root.languageKey
                return qsTr("Photos by month")
            }
            readonly property var bars: root.barsModel
            readonly property real step: bars.length > 0 ? width / bars.length : 0
            readonly property int most: bars.reduce((most, bar) => Math.max(most, bar.photos), 1)
            readonly property int barHeight: Math.round(16 * root.surfaceScale)
            function xOf(index) {
                return root.mirrored ? width - (index + 1) * step : index * step
            }
            function indexAt(x) {
                const index = Math.floor((root.mirrored ? width - x : x) / Math.max(step, 0.0001))
                return Math.max(0, Math.min(bars.length - 1, index))
            }
            // The bars from one to another, as x and width.
            function span(a, b) {
                const left = Math.min(xOf(a), xOf(b))
                return { x: left, width: Math.max(xOf(a), xOf(b)) + step - left }
            }
            // The pictures in sight.
            readonly property var shown: {
                const _x = pictures.contentX, _w = pictures.width, _n = pictures.count, _m = root.pictureModel
                const first = root.pictureAt(2), last = root.pictureAt(pictures.width - 2)
                const a = root.pictureModel[first < 0 ? 0 : first], b = root.pictureModel[last < 0 ? root.pictureModel.length - 1 : last]
                return a && b ? span(root.barOf(Math.min(a.firstDay, b.firstDay)), root.barOf(Math.max(a.lastDay, b.lastDay))) : null
            }
            readonly property var chosen: root.chosenFirst > 0 && bars.length > 0 ? span(root.barOf(root.chosenFirst), root.barOf(root.chosenLast)) : null
            // A year label every so many years, so that they don't run into each other.
            readonly property int labelRoom: Math.round(36 * (1 + (root.surfaceScale - 1) * 0.45))
            readonly property int yearsApart: Math.max(1, Math.ceil(labelRoom / Math.max(1, step * 12)))
            // Where each year begins: [{"bar", "year", "label"}], "label" if its number is drawn. A bar of years without
            // photos (suggestions.bars) has none, the year after it has, with room since the last.
            readonly property var ticks: {
                const gap = bar => bar.photos === 0 && Math.floor(bar.lastDay / 100) !== Math.floor(bar.firstDay / 100)
                const out = []
                for (let i = 0; i < bars.length; ++i) {
                    const year = Math.floor(bars[i].firstDay / 10000)
                    if (i > 0 && Math.floor(bars[i - 1].firstDay / 10000) === year)
                        continue
                    const after = i > 0 && gap(bars[i - 1])
                    out.push({ bar: i, year: year, label: !gap(bars[i]) && (after || year % yearsApart === 0 || yearsApart === 1) })
                }
                // The first year, when it began late in the year, has no room before the next one's.
                if (out.length > 1 && (out[1].bar - out[0].bar) * step < labelRoom)
                    out[0].label = false
                let last = -Infinity // the bar of the last label
                for (const tick of out) {
                    tick.label = tick.label && (tick.bar - last) * step >= labelRoom
                    if (tick.label)
                        last = tick.bar
                }
                return out
            }

            readonly property int plotHeight: barHeight + 2
            function inChosen(x) {
                return chosen !== null && x + step / 2 > chosen.x && x + step / 2 < chosen.x + chosen.width
            }

            Rectangle {
                objectName: "searchDatesInSight"
                visible: timeline.shown !== null
                x: timeline.shown ? timeline.shown.x : 0
                width: timeline.shown ? timeline.shown.width : 0
                height: timeline.plotHeight
                color: root.line
                opacity: 0.45
            }
            Rectangle {
                objectName: "searchDatesChosen"
                visible: timeline.chosen !== null
                x: timeline.chosen ? timeline.chosen.x : 0
                width: timeline.chosen ? Math.max(2, timeline.chosen.width) : 0
                height: timeline.plotHeight
                color: Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.2)
            }
            // Where each year begins, among the bars; its number is below them, now and then.
            Repeater {
                model: timeline.ticks
                delegate: Item {
                    id: yearMark
                    required property var modelData
                    readonly property int year: modelData.year
                    x: root.mirrored ? timeline.xOf(modelData.bar) + timeline.step : timeline.xOf(modelData.bar)
                    Rectangle {
                        objectName: "yearLine"
                        visible: yearMark.modelData.bar > 0 && (yearMark.modelData.label || timeline.step * 12 >= 12)
                        width: 1
                        height: timeline.plotHeight
                        color: root.line
                    }
                    Text {
                        visible: yearMark.modelData.label
                        x: root.mirrored ? -implicitWidth : 0
                        y: timeline.plotHeight + 4
                        text: {
                            const _lang = root.languageKey
                            return new Date(yearMark.year, 0, 1).toLocaleDateString(Qt.locale(), "yyyy") // in the language's digits
                        }
                        font.pixelSize: Math.round(10 * (1 + (root.surfaceScale - 1) * 0.45))
                        color: root.muted
                        Accessible.ignored: true
                    }
                }
            }
            Repeater {
                model: timeline.bars
                delegate: Rectangle {
                    required property var modelData
                    required property int index
                    x: timeline.xOf(index) + (timeline.step > 3 ? 1 : 0)
                    width: Math.max(1, timeline.step - (timeline.step > 3 ? 1 : 0))
                    height: modelData.photos > 0 ? Math.max(2, Math.round(timeline.barHeight * modelData.photos / timeline.most)) : 0
                    y: timeline.plotHeight - height
                    color: timeline.inChosen(timeline.xOf(index)) ? root.accent : root.muted
                    opacity: 0.75
                }
            }
            Rectangle { // what the bars stand on
                width: parent.width
                y: timeline.plotHeight
                height: 1
                color: root.line
            }
            // The ends of the chosen stretch, to take hold of.
            Repeater {
                model: timeline.chosen !== null ? 2 : 0
                delegate: Rectangle {
                    required property int index
                    x: timeline.chosen ? timeline.chosen.x + (index === 0 ? 0 : timeline.chosen.width) - 1.5 : 0
                    y: -2
                    width: 3
                    height: timeline.plotHeight + 4
                    radius: 1.5
                    color: root.accent
                }
            }

            // Press and drag along it: whole months; an edge of the chosen stretch moves that edge, to the start or end of
            // a month, and the other keeps its day.
            MouseArea {
                id: timelineMouse
                objectName: "searchDatesTimelineMouse"
                anchors.fill: parent
                anchors.topMargin: -4
                property int anchorBar: -1
                property int endBar: -1
                // An edge moving: the day the other one keeps (at anchorBar), and the bar and day the edge began on.
                property int keptDay: 0
                property int edgeBar: -1
                property int edgeDay: 0
                cursorShape: Qt.SizeHorCursor
                function pend() {
                    if (keptDay > 0) {
                        const bar = timeline.bars[endBar]
                        // Where it began it stays; elsewhere, the end of a month after the day kept, the start before it.
                        const after = endBar > anchorBar || (endBar === anchorBar && keptDay < edgeDay)
                        const moved = endBar === edgeBar ? edgeDay : after ? bar.lastDay : bar.firstDay
                        root.pendingFirst = Math.min(keptDay, moved)
                        root.pendingLast = Math.max(keptDay, moved)
                        return
                    }
                    const a = timeline.bars[Math.min(anchorBar, endBar)], b = timeline.bars[Math.max(anchorBar, endBar)]
                    root.pendingFirst = a.firstDay
                    root.pendingLast = b.lastDay
                }
                onPressed: mouse => {
                    if (timeline.bars.length === 0)
                        return
                    const at = timeline.indexAt(mouse.x)
                    anchorBar = endBar = at
                    keptDay = 0
                    if (root.dateChip) {
                        const chip = root.dateChip
                        const first = root.barOf(chip.firstDay), last = root.barOf(chip.lastDay)
                        const startX = root.mirrored ? timeline.xOf(first) + timeline.step : timeline.xOf(first)
                        const endX = root.mirrored ? timeline.xOf(last) : timeline.xOf(last) + timeline.step
                        // The nearer, where months are so narrow that both are in reach.
                        const toStart = Math.abs(mouse.x - startX), toEnd = Math.abs(mouse.x - endX)
                        const edge = Math.min(toStart, toEnd) > 6 ? 0 : toStart < toEnd ? -1 : 1
                        if (edge !== 0) {
                            anchorBar = edge < 0 ? last : first
                            keptDay = edge < 0 ? chip.lastDay : chip.firstDay
                            edgeBar = edge < 0 ? first : last
                            edgeDay = edge < 0 ? chip.firstDay : chip.lastDay
                            endBar = edgeBar // nothing moves before the pointer does
                        }
                    }
                    pend()
                }
                onPositionChanged: mouse => {
                    if (anchorBar < 0)
                        return
                    endBar = timeline.indexAt(mouse.x)
                    pend()
                }
                onReleased: {
                    if (anchorBar < 0)
                        return
                    const first = root.pendingFirst, last = root.pendingLast
                    anchorBar = endBar = edgeBar = -1
                    keptDay = 0
                    root.pendingFirst = root.pendingLast = 0
                    root.pickStretch(first, last)
                    root.showStretch(first, last)
                }
                onCanceled: cancel()
                function cancel() {
                    if (anchorBar < 0)
                        return
                    anchorBar = endBar = edgeBar = -1
                    keptDay = 0
                    root.pendingFirst = root.pendingLast = 0
                }
            }
        }
    }

    PhotoContextMenu {
        id: recentMenu
        objectName: "searchRecentMenu"
        parent: Overlay.overlay
        themeObj: root.themeObj
        rightToLeft: root.mirrored
        property int recent: -1
        property Item focusAfter: null
        items: {
            const _lang = root.languageKey
            return [{ id: "forget", text: qsTr("Remove from Recent Searches") }]
        }
        onTriggered: actionId => {
            if (actionId === "forget")
                root.forgetRecent(recent, focusAfter)
        }
    }

    // A calendar, drawn: a page with two rings and a few days.
    component CalendarIcon: Item {
        width: 30
        height: 28
        scale: root.surfaceScale
        Rectangle {
            y: 3
            width: parent.width
            height: parent.height - 3
            radius: 4
            color: "transparent"
            border.width: 1.5
            border.color: root.fg
        }
        Rectangle {
            y: 3
            width: parent.width
            height: 7
            radius: 4
            color: root.fg
        }
        Repeater {
            model: 2
            delegate: Rectangle {
                required property int index
                x: index === 0 ? 7 : 21
                width: 2
                height: 6
                radius: 1
                color: root.fg
            }
        }
        Grid {
            x: 5
            y: 13
            columns: 4
            spacing: 3
            Repeater {
                model: 8
                delegate: Rectangle {
                    width: 3
                    height: 3
                    radius: 1
                    color: root.muted
                }
            }
        }
    }
}

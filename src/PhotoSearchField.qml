// The search field's contents (#465), loaded by Main.qml when it is first used: what is searched
// for as chips, then what is typed. Enter searches; backend.search does the rest.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Templates as T

FocusScope {
    id: root

    property var backendRef: null
    property var themeObj: null
    property string languageKey: "en"
    property string placeholder: ""

    readonly property var search: backendRef ? backendRef.search : null
    readonly property color fg: themeObj ? themeObj.foreground : "white"
    readonly property color muted: themeObj ? (themeObj.colors.muted || themeObj.foreground) : "gray"
    readonly property color accent: themeObj ? themeObj.accent : "#4DA3FF"
    readonly property color selectedFg: themeObj ? themeObj.accentForeground : "black"
    // Typed in since the last search: not to be replaced by what that one was for.
    property bool edited: false
    property bool arriving: false // the grid is about to show a search's photos

    // Chips and text are selected alike (#916), as in a browser's address bar: what is typed is another search. A pick
    // adds to them.
    property bool allSelected: false

    property bool clearing: false
    // What is typed is not searched for yet: the bar shows how it is read (SearchReading).
    readonly property bool showsReading: edited && search !== null && search.reading.length > 0
    property var reading: null // SearchReading, while it is there
    property var shelf: null // SearchShelf, once the field has been used
    // The keyboard is here, on how it is read or in the shelf (win.searchFocused): what is typed goes to the field.
    property bool inUse: false
    // A search runs, and for so long that the window says so (win.searchWait).
    property bool waiting: false
    onWaitingChanged: {
        if (waiting && search && search.running)
            input.Accessible.announce(qsTr("Searching…"), Accessible.Polite)
    }
    // Enter asked for what runs: when it finds nothing, the keyboard comes back for other words.
    property bool entered: false
    // What is about to close the shelf, for the usage recording: "" until something is.
    property string shelfClosedBy: ""
    readonly property string text: input.text

    // All the room there is, but for the clear button and some room to type in, or for the text there is.
    readonly property bool hasText: input.text !== "" || input.activeFocus
    readonly property int typingRoom: 100
    // (In a narrow bar the chips keep most of it: one whole chip says more than room to type.)
    readonly property real chipRoom: Math.max(0, hasText ? Math.max(width - typingRoom - 30, Math.min(width * 0.65, width - 80))
                                                         : width - 30) // and the spacing, the clear button
    // The longest a chip's name is shown: a date and what Chitra says itself in whole, anything else shorter.
    function chipLabelMax(kind) {
        return kind === "date" || kind === "similar" ? 240 : 150
    }
    // What the picture in front of the name takes, of a photo to be like.
    function chipPictureWidth(chip) {
        return chip.kind === "similar" ? 23 : 0
    }
    function chipText(chip) {
        return chip.kind === "words" ? "“" + chip.label + "”" : chip.label
    }
    // How wide the chips would be with all the room they want, for the bar to make room for them.
    readonly property real chipsWidth: {
        const _lang = languageKey
        const chips = search ? search.chips : []
        let total = 0
        for (let i = 0; i < chips.length; ++i)
            total += (i > 0 ? chipList.spacing : 0) + joinWidth(i) + Math.min(Math.ceil(chipMetrics.advanceWidth(chipText(chips[i]))), chipLabelMax(chips[i].kind))
                     + chipPictureWidth(chips[i]) + 29
        return total
    }
    function joinWidth(index) {
        const joined = connector(index)
        return joined === "" ? 0 : Math.ceil(joinMetrics.advanceWidth(joinWord(joined))) + 4
    }
    function joinWord(joined) {
        const _lang = root.languageKey
        return joined === "and" ? qsTr("and", "between person chips: all of them are in the photos")
                                : qsTr("or", "between place chips: photos from either")
    }
    FontMetrics {
        id: chipMetrics
        font.pixelSize: 12
    }
    FontMetrics {
        id: joinMetrics
        font.pixelSize: 11
    }

    signal answered(byEnter: bool) // they are there, or why there are none
    signal departed() // the user went elsewhere: the keyboard is for what is there
    signal finished() // Enter, or Down past the shelf: the keyboard is for the photos
    signal passed() // Tab past the shelf: it is for what comes next in the window
    signal typed()

    function focusText() {
        input.forceActiveFocus(Qt.ShortcutFocusReason)
        input.selectAll()
        allSelected = false
    }

    function focusInput() {
        input.forceActiveFocus(Qt.OtherFocusReason)
    }

    // Tab goes from how it is read over the chips and the text to the shelf, and on to the photos; Shift+Tab goes back.
    // The clear button is no stop on the way: Esc, or Backspace, does by keyboard what it does.
    function focusStart() {
        const first = chipList.count > 0 ? chipList.itemAtIndex(0) : null
        const stop = first ? first.nextItemInFocusChain(true) : input
        stop.forceActiveFocus(Qt.TabFocusReason)
    }
    function focusReading() {
        return showsReading && reading !== null && reading.focusEnd(false)
    }

    // Down or Tab from the text: into the shelf, or past one that has nothing to offer. While its lists are still being
    // counted, Down waits for them, and Tab goes on as it always does.
    function focusShelf(byTab) {
        if (shelf !== null && shelf.shown)
            shelf.focusTiles()
        else if (byTab || (shelf !== null && shelf.empty))
            leave(byTab)
    }
    function leave(byTab) {
        shelfClosedBy = "focus"
        if (byTab)
            passed()
        else
            finished()
    }

    // Wherever the keyboard is in the search, a key that types is the text's, and so is one that edits it (Ctrl+V,
    // Ctrl+Z, Ctrl+Backspace…): the keyboard goes there.
    function edits(event) {
        return [StandardKey.Paste, StandardKey.Cut, StandardKey.Copy, StandardKey.SelectAll, StandardKey.Undo, StandardKey.Redo,
                StandardKey.DeleteStartOfWord, StandardKey.DeleteEndOfWord].some(key => event.matches(key))
    }
    function types(event) {
        if (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier))
            return false
        const text = event.text
        return event.key === Qt.Key_Backspace || (text.length > 0 && text.charCodeAt(0) >= 32 && text !== "\u007f")
    }
    // Before the window's shortcuts: "?" is typed, not the shortcuts. An editing shortcut's key comes next to where the
    // keyboard is then: the text.
    function overrideShortcut(event) {
        if (edits(event)) {
            focusInput()
            event.accepted = true
        } else {
            event.accepted = types(event)
        }
    }
    // Pressed on a chip or on how it is read, or in the shelf, and not for that. Down is the shelf's, as from the text.
    function takeKey(event) {
        if (event.key === Qt.Key_Down) {
            focusShelf(false)
            return true
        }
        if (!types(event))
            return false
        typeFromElsewhere(event.key === Qt.Key_Backspace ? "" : event.text)
        return true
    }
    Keys.onShortcutOverride: event => {
        if (!input.activeFocus)
            overrideShortcut(event)
        else
            event.accepted = false
    }
    Keys.onPressed: event => event.accepted = !input.activeFocus && takeKey(event)

    // What a pick from the shelf searches for in place of the description: what is typed, but for the words it took
    // from this place in the text (-1: none). Undefined when nothing was typed since the search: the description stays.
    function typedBefore(at) {
        return edited ? (at >= 0 ? input.text.slice(0, at) : input.text) : undefined
    }
    // The pick searches for that: the field shows it, and then what is searched for.
    function pickedFrom(at) {
        allSelected = false
        if (!edited)
            return
        const rest = typedBefore(at).replace(/\s+$/, "")
        dropReading()
        input.text = rest
    }

    // A date chip's name, clicked or pressed: the date picker, on its days, with the keyboard if it was pressed.
    function openDates(chip, byKeyboard) {
        if (!byKeyboard)
            input.forceActiveFocus(Qt.MouseFocusReason)
        if (shelf)
            shelf.openDates(chip.firstDay, chip.lastDay, byKeyboard)
    }

    // The next reading of a part of what is typed; -1: of the last one with others.
    function turn(part) {
        if (!search.turn(part))
            return false
        if (reading)
            input.Accessible.announce(reading.spoken, Accessible.Polite)
        return true
    }

    function submit() {
        // Nothing to search for anew: the photos are those of what the field says.
        const found = !edited && !search.running && backendRef.activeView === "search" && backendRef.totalCount > 0
                      && search.problem === "" && !search.outdated
        if (!found && !ended(0)) {
            edited = false
            search.run(input.text)
            entered = true
        }
        shelfClosedBy = "search"
        finished() // now, not when the answer comes: that can take a while
    }

    // Esc: what was typed since the last search goes, and the field says again what the photos are of. A search that
    // still runs was asked for before that and goes on (chips taken back to words, or typed over, have stopped it already).
    function revert() {
        if (!edited)
            return
        dropReading()
        if (!search.running)
            backendRef.revertSearch()
        input.text = search.text
    }

    // Esc over the photos: the search that runs stops, and the field says again what they are of.
    function cancelRun() {
        entered = false
        if (backendRef.activeView === "search")
            dropReading()
        backendRef.revertSearch()
    }

    function removeChip(index) {
        allSelected = false
        // The keyboard stays in the field when it was in the search (the chip's button is about to go), and with the
        // photos when it was there: a click on a chip's × opens no shelf.
        if (inUse)
            focusInput()
        if (!ended(1)) {
            edited = false
            search.removeChip(index, input.text)
        }
    }

    // A key typed while the keyboard was elsewhere in the search: the field takes both. Backspace is "".
    function typeFromElsewhere(text) {
        input.forceActiveFocus(Qt.OtherFocusReason)
        if (input.selectedText !== "") {
            input.remove(input.selectionStart, input.selectionEnd)
        } else if (text === "") {
            const at = input.cursorPosition
            if (at > 0) {
                // A character outside the first plane (an emoji) is two units: both go.
                const pair = at > 1 && /[\uDC00-\uDFFF]/.test(input.text[at - 1]) && /[\uD800-\uDBFF]/.test(input.text[at - 2])
                input.remove(at - (pair ? 2 : 1), at)
            } else {
                if (chipList.count > 0)
                    unchip()
                return
            }
        }
        if (text !== "")
            input.insert(input.cursorPosition, text)
        textEdited()
    }

    function textEdited() {
        edited = true
        if (allSelected) {
            allSelected = false
            search.startOver()
        }
        search.read(input.text)
        typed()
    }

    // Nothing left to search for but `going` chips: back to the photos. A pick not in the field yet counts.
    function ended(going) {
        if (input.text.trim() !== "" || search.pickedChips() > going)
            return false
        clear()
        answered(false)
        return true
    }

    // The words a chip came from, back in front of the text.
    function unchip() {
        edited = true
        const rest = input.text
        const words = search.takeLastChipAsText()
        input.text = words + (words.length > 0 && rest.length > 0 ? " " : "") + rest // "No location" leaves no words
        input.cursorPosition = words.length
        search.read(input.text)
    }

    function showQuery() {
        if (edited)
            return
        input.text = search.text
        if (allSelected) // the answer to the last search came: it is all still to be replaced
            input.selectAll()
    }

    // What is typed isn't being edited any more, and how it is read goes. The keyboard first: it would be left nowhere.
    function dropReading() {
        if (reading !== null && reading.activeFocus)
            focusInput()
        edited = false
        search.stopReading()
    }

    function clear() {
        dropReading()
        allSelected = false
        input.text = ""
        entered = false
        clearing = true // whoever clears it says where the keyboard goes
        backendRef.endSearch()
        clearing = false
    }

    // How a chip combines with the one before it: people must all be there ("and"), places are either ("or").
    function connector(index) {
        const chips = search ? search.chips : []
        const chip = chips[index], before = chips[index - 1]
        if (!before || before.kind !== chip.kind)
            return ""
        return chip.kind === "person" ? "and" : chip.kind === "place" ? "or" : ""
    }

    // Read out with the word before it, as the bar shows it.
    function spokenChip(index) {
        const _lang = root.languageKey
        const chip = search.chips[index]
        const joined = connector(index)
        return joined === "and" ? qsTr("and %1", "a person chip after another: all of them are in the photos").arg(chipName(chip))
             : joined === "or" ? qsTr("or %1", "a place chip after another: photos from either").arg(chipName(chip))
             : chipName(chip)
    }

    function chipName(chip) {
        const _lang = root.languageKey
        const forms = {
            person: qsTr("Person: %1"), date: qsTr("Date: %1"), words: qsTr("Text in photos: %1"), place: qsTr("Place: %1"),
            album: qsTr("Album: %1"), kind: qsTr("Kind: %1"), camera: qsTr("Camera: %1"), similar: "%1"
        }
        return forms[chip.kind].arg(chip.label)
    }

    Component.onCompleted: showQuery()

    Connections {
        target: root.search
        function onQueryChanged() { root.showQuery() }
    }
    Connections {
        target: root.backendRef
        function onViewChanged() {
            root.arriving = root.backendRef.activeView === "search"
            if (root.arriving)
                return
            root.entered = false
            root.dropReading()
            root.showQuery()
            if (!root.clearing)
                root.departed()
        }
        function onSearchLeft() {
            root.entered = false
            if (!root.clearing)
                root.departed()
        }
        function onCatalogUpdated() {
            if (!root.arriving)
                return
            root.arriving = false
            const byEnter = root.entered
            root.entered = false
            root.answered(byEnter)
        }
    }

    RowLayout {
        anchors.fill: parent
        spacing: 6

        ListView {
            id: chipList
            objectName: "searchChips"
            visible: count > 0
            // Whole chips: when not all fit, the newest that do, from the start of one (not its "and" or "×").
            Layout.preferredWidth: Math.min(contentWidth, root.chipRoom, fitted > 0 ? fitted : root.chipRoom)
            Layout.preferredHeight: 22
            orientation: ListView.Horizontal
            boundsBehavior: Flickable.StopAtBounds
            clip: true
            spacing: 4
            model: root.search ? root.search.chips : []
            // The chip with the keyboard stays in sight, or else the last one, also when the room changes.
            property int focused: -1
            property real fitted: 0
            cacheBuffer: 4000 // every chip is there to be measured
            readonly property real room: root.chipRoom // the length of the names depends on it
            onCountChanged: keepLater.restart()
            onWidthChanged: keepLater.restart()
            onRoomChanged: keepLater.restart()
            // Not Qt.callLater(): a timer goes with the field, where that would call into a field already gone.
            Timer {
                id: keepLater
                interval: 0
                onTriggered: chipList.keepInSight()
            }
            onFocusedChanged: if (focused >= 0) keepInSight()
            function keepInSight() {
                fitted = fit()
                if (width <= 0) // laid out now, it would drop its chips; it is called again with the width
                    return
                forceLayout() // the names may have changed since the last one
                if (focused >= 0)
                    positionViewAtIndex(focused, ListView.Contain)
                else
                    positionViewAtEnd()
            }
            // The width of the last chips that fit whole in the room, from the start of the first of them; 0 when not
            // even the last one does.
            function fit() {
                let fits = 0, tail = 0
                for (let i = count - 1; i >= 0; --i) {
                    const item = itemAtIndex(i)
                    if (!item)
                        return 0
                    const shown = (i < count - 1 ? tail + spacing : 0) + item.width - root.joinWidth(i)
                    if (shown > root.chipRoom)
                        return fits
                    fits = shown
                    tail = (i < count - 1 ? tail + spacing : 0) + item.width
                }
                return fits
            }
            Accessible.role: Accessible.List
            Accessible.name: qsTr("Search")

            PointHandler { // a press on a chip or beside one, as on the text (a chip's buttons take theirs)
                onActiveChanged: {
                    if (active)
                        root.allSelected = false
                }
            }

            delegate: Row {
                id: chipCell
                required property var modelData
                required property int index
                readonly property string joined: root.connector(index)
                spacing: 4

                // "and" between people, "or" between places; nothing between chips of different kinds.
                Text {
                    id: joinText
                    objectName: "searchChipJoin" + chipCell.index
                    visible: chipCell.joined !== ""
                    width: Math.max(0, root.joinWidth(chipCell.index) - chipCell.spacing) // as fit() counts it
                    anchors.verticalCenter: parent.verticalCenter
                    text: root.joinWord(chipCell.joined)
                    font.pixelSize: 11
                    color: root.muted
                    Accessible.ignored: true
                }

                Rectangle {
                    id: chip
                    readonly property var modelData: chipCell.modelData
                    readonly property int index: chipCell.index
                    objectName: "searchChip" + index
                    width: chipRow.implicitWidth + 12
                    height: 22
                    radius: Math.min(5, root.themeObj ? root.themeObj.radius : 5)
                    color: root.allSelected ? root.accent : root.themeObj ? root.themeObj.colors.selection : "#333"
                    border.width: chipRemove.activeFocus || chipOpen.activeFocus ? 1 : 0
                    border.color: root.accent
                    Accessible.role: Accessible.ListItem
                    Accessible.selectable: true
                    Accessible.selected: root.allSelected
                    Accessible.name: root.spokenChip(index)

                    Row {
                        id: chipRow
                        anchors.centerIn: parent
                        spacing: 5

                        Loader {
                            active: chip.modelData.kind === "similar"
                            visible: active
                            anchors.verticalCenter: parent.verticalCenter
                            sourceComponent: CoverImage {
                                objectName: "searchChipPicture"
                                width: root.chipPictureWidth(chip.modelData) - chipRow.spacing
                                height: width
                                source: "image://chitra/thumb/" + encodeURIComponent(chip.modelData.photo)
                                sourceSize: Qt.size(64, 64)
                                asynchronous: true
                                Accessible.ignored: true
                            }
                        }

                        // A date's name opens the date picker on its days, by keyboard too.
                        T.Button {
                            id: chipOpen
                            readonly property bool date: chip.modelData.kind === "date"
                            objectName: "searchChipOpen" + chip.index
                            // The "×" after it fits too.
                            implicitWidth: Math.min(chipLabel.implicitWidth, root.chipLabelMax(chip.modelData.kind), Math.max(0, root.chipRoom - 29 - root.chipPictureWidth(chip.modelData)))
                            implicitHeight: chipLabel.implicitHeight
                            padding: 0
                            focusPolicy: date ? Qt.TabFocus : Qt.NoFocus
                            Accessible.ignored: !date
                            Accessible.role: Accessible.Button
                            Accessible.name: root.chipName(chip.modelData)
                            onActiveFocusChanged: chipList.focused = activeFocus ? chip.index : -1
                            Keys.onReturnPressed: clicked()
                            Keys.onEnterPressed: clicked()
                            Keys.onBacktabPressed: event => event.accepted = chip.index === 0 && root.focusReading()
                            onPressed: root.allSelected = false
                            onClicked: {
                                if (date)
                                    root.openDates(chip.modelData, activeFocus)
                            }
                            background: null
                            contentItem: Text {
                                id: chipLabel
                                objectName: "searchChipLabel"
                                textFormat: Text.PlainText
                                // Quoted as typed: that is what tells words in a photo from a name.
                                text: root.chipText(chip.modelData)
                                elide: Text.ElideRight
                                font.pixelSize: 12
                                font.underline: chipOpen.activeFocus
                                color: root.allSelected ? root.selectedFg : root.fg
                                Accessible.ignored: true

                                PlainToolTip {
                                    objectName: "searchChipTip"
                                    themeObj: root.themeObj
                                    text: chipLabel.text
                                    visible: chipHover.hovered && chipLabel.truncated
                                    delay: 500
                                }
                                // A name cut short is there in a tooltip.
                                HoverHandler {
                                    id: chipHover
                                    cursorShape: chipOpen.date ? Qt.PointingHandCursor : Qt.ArrowCursor
                                }
                            }
                        }
                        T.Button {
                            id: chipRemove
                            objectName: "searchChipRemove" + chip.index
                            width: 12
                            height: 16
                            focusPolicy: Qt.TabFocus
                            Accessible.role: Accessible.Button
                            Accessible.name: qsTr("Remove %1").arg(root.chipName(chip.modelData))
                            onActiveFocusChanged: chipList.focused = activeFocus ? chip.index : -1
                            Keys.onReturnPressed: clicked()
                            Keys.onEnterPressed: clicked()
                            Keys.onDeletePressed: clicked()
                            Keys.onBacktabPressed: event => event.accepted = chip.index === 0 && !chipOpen.date && root.focusReading()
                            Keys.onPressed: event => {
                                event.accepted = event.key === Qt.Key_Backspace
                                if (event.accepted)
                                    clicked()
                            }
                            onClicked: root.removeChip(chip.index)
                            contentItem: Text {
                                text: "×"
                                font.pixelSize: 13
                                color: root.allSelected ? root.selectedFg : chipRemove.hovered || chipRemove.activeFocus ? root.fg : root.muted
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                                Accessible.ignored: true
                            }
                        }
                    }
                }
            }
        }

        T.TextField {
            id: input
            objectName: "searchInput"
            focus: true
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            selectByMouse: true
            horizontalAlignment: TextInput.AlignLeft
            verticalAlignment: TextInput.AlignVCenter
            font.pixelSize: 13
            color: root.fg
            selectionColor: root.accent
            selectedTextColor: root.selectedFg
            Accessible.role: Accessible.EditableText
            Accessible.name: qsTr("Search photos")
            Accessible.description: {
                // Read out with the field: the chips before it are part of what is searched for.
                const _lang = root.languageKey
                return (root.search ? root.search.chips : []).map(chip => root.chipName(chip)).join(", ")
            }

            maximumLength: 500 // read anew on every keystroke
            onTextEdited: root.textEdited()
            onActiveFocusChanged: {
                if (activeFocus)
                    root.search.prepare()
                else if (focusReason !== Qt.ActiveWindowFocusReason && focusReason !== Qt.PopupFocusReason) // as the text's selection
                    root.allSelected = false
            }
            onPressed: root.allSelected = false
            onAccepted: root.submit()
            Keys.onPressed: event => {
                if (root.allSelected) {
                    if ([Qt.Key_Left, Qt.Key_Right, Qt.Key_Home, Qt.Key_End].includes(event.key)) {
                        root.allSelected = false
                    } else if (event.key === Qt.Key_Up || event.key === Qt.Key_Down) {
                        root.allSelected = false
                        deselect() // which these don't do themselves
                    } else if (length === 0 && ([Qt.Key_Backspace, Qt.Key_Delete].includes(event.key) || event.matches(StandardKey.Cut))) {
                        event.accepted = true // there are only chips to erase, which the text knows nothing of
                        root.textEdited()
                        return
                    }
                }
                if (event.key === Qt.Key_Backspace && cursorPosition === 0 && selectedText === "" && chipList.count > 0) {
                    event.accepted = true
                    root.unchip()
                } else if (event.key === Qt.Key_Down || event.key === Qt.Key_Tab) {
                    event.accepted = true
                    root.focusShelf(event.key === Qt.Key_Tab)
                } else if (event.key === Qt.Key_Backtab && chipList.count === 0) {
                    event.accepted = root.focusReading() // with chips, those come first
                }
            }

            Text {
                objectName: "searchPlaceholder"
                anchors.fill: parent
                verticalAlignment: Text.AlignVCenter
                horizontalAlignment: Text.AlignLeft
                text: root.placeholder
                font: input.font
                color: root.muted
                elide: Text.ElideRight
                visible: !input.length && !input.preeditText && chipList.count === 0
                Accessible.ignored: true
            }
        }

        T.Button {
            id: clearButton
            objectName: "searchClearButton"
            visible: input.text.length > 0 || chipList.count > 0
            Layout.preferredWidth: 18
            Layout.preferredHeight: 18
            focusPolicy: Qt.NoFocus
            Accessible.role: Accessible.Button
            Accessible.name: qsTr("Clear search")
            onClicked: {
                input.forceActiveFocus(Qt.OtherFocusReason)
                root.clear()
            }
            contentItem: Text {
                text: "×"
                font.pixelSize: 15
                color: clearButton.hovered ? root.fg : root.muted
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                Accessible.ignored: true
            }
        }
    }
}

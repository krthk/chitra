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
    // Typed in since the last search: not to be replaced by what that one was for.
    property bool edited: false
    property bool arriving: false // the grid is about to show a search's photos

    property bool clearing: false
    // What is typed is not searched for yet: the bar shows how it is read (SearchReading).
    readonly property bool showsReading: edited && search !== null && search.reading.length > 0
    property var reading: null // SearchReading, while it is there
    property var shelf: null // SearchShelf, once the field has been used
    // Esc or Enter closed the shelf: it opens again with a keystroke, a click or Down, or the next time the field is used.
    property bool shelfDismissed: false
    // What is about to close the shelf, for the usage recording: "" until something is.
    property string shelfClosedBy: ""
    // The search running is a pick from the shelf, or what is left after a chip's ×: its answer leaves the keyboard
    // where it is, even if the shelf has closed since. Enter's answer takes it to the photos.
    property bool keepsKeyboard: false
    readonly property string text: input.text

    // All the room there is, but for the clear button and some room to type in, or for the text there is.
    readonly property bool hasText: input.text !== "" || input.activeFocus
    readonly property int typingRoom: 100
    // (In a narrow bar the chips keep most of it: one whole chip says more than room to type.)
    readonly property real chipRoom: Math.max(0, hasText ? Math.max(width - typingRoom - 30, Math.min(width * 0.65, width - 80))
                                                         : width - 30) // and the spacing, the clear button
    // The longest a chip's name is shown: a date in whole, anything else shorter.
    function chipLabelMax(kind) {
        return kind === "date" ? 240 : 150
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
            total += (i > 0 ? chipList.spacing : 0) + joinWidth(i) + Math.min(Math.ceil(chipMetrics.advanceWidth(chipText(chips[i]))), chipLabelMax(chips[i].kind)) + 29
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

    signal answered() // they are there, or why there are none
    signal departed() // the user went elsewhere: the keyboard is for what is there
    signal typed()

    function focusText() {
        shelfDismissed = false
        input.forceActiveFocus(Qt.ShortcutFocusReason)
        input.selectAll()
    }

    function focusInput() {
        input.forceActiveFocus(Qt.OtherFocusReason)
    }

    function focusClear() {
        if (clearButton.visible)
            clearButton.forceActiveFocus(Qt.TabFocusReason)
        else
            input.forceActiveFocus(Qt.TabFocusReason)
    }

    // Down or Tab into the shelf, also one that Esc closed.
    function focusShelf() {
        shelfDismissed = false
        return shelf !== null && shelf.shown && shelf.focusTiles()
    }

    // Tab from the shelf: on to what follows the field in the window.
    function focusPastField() {
        const next = (clearButton.visible ? clearButton : input).nextItemInFocusChain(true)
        if (next)
            next.forceActiveFocus(Qt.TabFocusReason)
    }

    // What a pick from the shelf searches for in place of the description: what is typed, but for the words it took
    // from this place in the text (-1: none). Undefined when nothing was typed since the search: the description stays.
    function typedBefore(at) {
        return edited ? (at >= 0 ? input.text.slice(0, at) : input.text) : undefined
    }
    // The pick searches for that: the field shows it, and then what is searched for.
    function pickedFrom(at) {
        if (!edited)
            return
        const rest = typedBefore(at).replace(/\s+$/, "")
        edited = false
        search.stopReading()
        input.text = rest
    }

    // A date chip's name, clicked or pressed: the date picker, on its days, with the keyboard if it was pressed.
    function openDates(chip, byKeyboard) {
        shelfDismissed = false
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
        shelfClosedBy = "search"
        shelfDismissed = true
        shelfClosedBy = "" // already closed: nothing to say
        keepsKeyboard = false
        if (!ended(0)) {
            edited = false
            search.run(input.text)
        }
    }

    function removeChip(index) {
        // What the rest finds, or the photos when nothing is left, is for the user to go on with in the field: the
        // next Backspace or Delete is the field's too.
        keepsKeyboard = true
        input.forceActiveFocus(Qt.OtherFocusReason) // the chip's button is about to go
        if (!ended(1)) {
            edited = false
            search.removeChip(index, input.text)
        }
    }

    // A key typed while the keyboard was in the shelf: the field takes it, and the keyboard. Backspace is "".
    function typeFromShelf(text) {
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
        shelfDismissed = false
        search.read(input.text)
        typed()
    }

    // Nothing left to search for but `going` chips: back to the photos. A pick not in the field yet counts.
    function ended(going) {
        if (input.text.trim() !== "" || search.pickedChips() > going)
            return false
        clear()
        answered()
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
        if (!edited)
            input.text = search.text
    }

    function clear() {
        edited = false
        search.stopReading()
        input.text = ""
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
            album: qsTr("Album: %1"), kind: qsTr("Kind: %1"), camera: qsTr("Camera: %1")
        }
        return forms[chip.kind].arg(chip.label)
    }

    Component.onCompleted: showQuery()

    Connections {
        target: root.search
        function onQueryChanged() { root.showQuery() }
        function onRunningChanged() {
            if (root.search.running)
                input.Accessible.announce(qsTr("Searching…"), Accessible.Polite)
        }
    }
    Connections {
        target: root.backendRef
        function onViewChanged() {
            root.arriving = root.backendRef.activeView === "search"
            if (root.arriving)
                return
            root.edited = false
            root.search.stopReading()
            root.showQuery()
            if (!root.clearing)
                root.departed()
        }
        function onSearchLeft() {
            if (!root.clearing)
                root.departed()
        }
        function onCatalogUpdated() {
            if (!root.arriving)
                return
            root.arriving = false
            root.answered()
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
                    color: root.themeObj ? root.themeObj.colors.selection : "#333"
                    border.width: chipRemove.activeFocus || chipOpen.activeFocus ? 1 : 0
                    border.color: root.accent
                    Accessible.role: Accessible.ListItem
                    Accessible.name: root.spokenChip(index)

                    Row {
                        id: chipRow
                        anchors.centerIn: parent
                        spacing: 5

                        // A date's name opens the date picker on its days, by keyboard too.
                        T.Button {
                            id: chipOpen
                            readonly property bool date: chip.modelData.kind === "date"
                            objectName: "searchChipOpen" + chip.index
                            // The "×" after it fits too.
                            implicitWidth: Math.min(chipLabel.implicitWidth, root.chipLabelMax(chip.modelData.kind), Math.max(0, root.chipRoom - 29))
                            implicitHeight: chipLabel.implicitHeight
                            padding: 0
                            focusPolicy: date ? Qt.TabFocus : Qt.NoFocus
                            Accessible.ignored: !date
                            Accessible.role: Accessible.Button
                            Accessible.name: root.chipName(chip.modelData)
                            onActiveFocusChanged: chipList.focused = activeFocus ? chip.index : -1
                            Keys.onReturnPressed: clicked()
                            Keys.onEnterPressed: clicked()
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
                                color: root.fg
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
                            onClicked: root.removeChip(chip.index)
                            contentItem: Text {
                                text: "×"
                                font.pixelSize: 13
                                color: chipRemove.hovered || chipRemove.activeFocus ? root.fg : root.muted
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
            selectedTextColor: root.themeObj ? root.themeObj.accentForeground : "black"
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
                else if (root.Window.window && root.Window.window.active) // not for another window: it comes back as it was
                    // The next time it is used. Later: the window hasn't heard that the keyboard left, and would
                    // open the shelf for a moment.
                    Qt.callLater(() => { if (!input.activeFocus) root.shelfDismissed = false })
            }
            onPressed: root.shelfDismissed = false
            onAccepted: root.submit()
            Keys.onPressed: event => {
                if (event.key === Qt.Key_Backspace && cursorPosition === 0 && selectedText === "" && chipList.count > 0) {
                    event.accepted = true
                    root.unchip()
                } else if (event.key === Qt.Key_Down) {
                    // Readings first (#566), then the shelf.
                    event.accepted = (root.showsReading && root.turn(-1)) || root.focusShelf()
                } else if (event.key === Qt.Key_Tab && root.showsReading && root.reading) {
                    event.accepted = root.reading.focusEnd(true)
                } else if (event.key === Qt.Key_Tab && !clearButton.visible) {
                    event.accepted = root.focusShelf()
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
            focusPolicy: Qt.TabFocus
            Accessible.role: Accessible.Button
            Accessible.name: qsTr("Clear search")
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            Keys.onBacktabPressed: event => event.accepted = root.showsReading && root.reading && root.reading.focusEnd(false)
            Keys.onTabPressed: event => event.accepted = root.focusShelf()
            onClicked: {
                input.forceActiveFocus(Qt.OtherFocusReason)
                root.clear()
            }
            contentItem: Text {
                text: "×"
                font.pixelSize: 15
                color: clearButton.hovered || clearButton.activeFocus ? root.fg : root.muted
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                Accessible.ignored: true
            }
        }
    }
}

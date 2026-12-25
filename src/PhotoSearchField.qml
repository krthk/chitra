// The search field's contents (#465), loaded by Main.qml when it is first used: what is searched
// for as chips, then what is typed. Enter searches; backend.search does the rest.

pragma ComponentBehavior: Bound

import QtQuick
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

    // All the room there is, but for the text being typed or already there: some of that stays readable.
    readonly property bool hasText: input.text !== "" || input.activeFocus
    readonly property real chipRoom: Math.max(0, hasText ? Math.min(width * 0.65, width - 80) : Math.min(width * 0.88, width - 30))

    signal answered() // they are there, or why there are none
    signal departed() // the user went elsewhere: the keyboard is for what is there

    function focusText() {
        input.forceActiveFocus(Qt.ShortcutFocusReason)
        input.selectAll()
    }

    function focusInput() {
        input.forceActiveFocus(Qt.OtherFocusReason)
    }

    function focusClear() {
        clearButton.forceActiveFocus(Qt.TabFocusReason)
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
        if (!ended(0)) {
            edited = false
            search.run(input.text)
        }
    }

    function removeChip(index) {
        if (!ended(1)) {
            edited = false
            input.forceActiveFocus(Qt.OtherFocusReason) // the chip's button is about to go
            search.removeChip(index, input.text)
        }
    }

    // Nothing left to search for but `going` chips: back to the photos.
    function ended(going) {
        if (input.text.trim() !== "" || chipList.count > going)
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
        input.text = words + (rest.length > 0 ? " " + rest : "")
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
            Layout.preferredWidth: Math.min(contentWidth, root.chipRoom)
            Layout.preferredHeight: 22
            orientation: ListView.Horizontal
            boundsBehavior: Flickable.StopAtBounds
            clip: true
            spacing: 4
            model: root.search ? root.search.chips : []
            // The chip with the keyboard stays in sight, or else the last one, also when the room changes.
            property int focused: -1
            readonly property real room: root.chipRoom // the length of the names depends on it
            onCountChanged: Qt.callLater(keepInSight)
            onWidthChanged: Qt.callLater(keepInSight)
            onRoomChanged: Qt.callLater(keepInSight)
            onFocusedChanged: if (focused >= 0) keepInSight()
            function keepInSight() {
                if (width <= 0) // laid out now, it would drop its chips; it is called again with the width
                    return
                forceLayout() // the names may have changed since the last one
                if (focused >= 0)
                    positionViewAtIndex(focused, ListView.Contain)
                else
                    positionViewAtEnd()
            }
            Accessible.role: Accessible.List
            Accessible.name: qsTr("Search")

            delegate: Rectangle {
                id: chip
                required property var modelData
                required property int index
                objectName: "searchChip" + index
                width: chipRow.implicitWidth + 12
                height: 22
                radius: Math.min(5, root.themeObj ? root.themeObj.radius : 5)
                color: root.themeObj ? root.themeObj.colors.selection : "#333"
                border.width: chipRemove.activeFocus ? 1 : 0
                border.color: root.accent
                Accessible.role: Accessible.ListItem
                Accessible.name: root.chipName(modelData)

                Row {
                    id: chipRow
                    anchors.centerIn: parent
                    spacing: 5

                    Text {
                        width: Math.min(implicitWidth, 130, Math.max(0, root.chipRoom - 29)) // the "×" after it fits too
                        textFormat: Text.PlainText
                        // Quoted as typed: that is what tells words in a photo from a name.
                        text: chip.modelData.kind === "words" ? "“" + chip.modelData.label + "”" : chip.modelData.label
                        elide: Text.ElideRight
                        font.pixelSize: 12
                        color: root.fg
                        Accessible.ignored: true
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
                return (root.search ? root.search.chips : []).map(chip => root.chipName(chip)).join(", ") || root.placeholder
            }

            maximumLength: 500 // read anew on every keystroke
            onTextEdited: {
                root.edited = true
                root.search.read(text)
            }
            onActiveFocusChanged: if (activeFocus) root.search.prepare()
            onAccepted: root.submit()
            Keys.onPressed: event => {
                if (event.key === Qt.Key_Backspace && cursorPosition === 0 && selectedText === "" && chipList.count > 0) {
                    event.accepted = true
                    root.unchip()
                } else if (event.key === Qt.Key_Down && root.showsReading) {
                    event.accepted = root.turn(-1)
                } else if (event.key === Qt.Key_Tab && root.showsReading && root.reading) {
                    event.accepted = root.reading.focusEnd(true)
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

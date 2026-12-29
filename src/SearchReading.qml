// How what is typed in the search field is read, before it is searched for (#566): "Will search:" and a
// piece for each part, in the place of the count in the bar. A piece with other readings is a button.
// The keyboard comes here from the field (PhotoSearchField) and goes back to it.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Templates as T

FocusScope { // the window asks it whether the keyboard is here
    id: root
    objectName: "searchReading"

    property var field: null // PhotoSearchField
    property var themeObj: null
    property string languageKey: "en"

    readonly property var reading: field ? field.search.reading : []
    property var pieces: []

    // The pieces are made anew for each reading, also when the catalog changed: the keyboard waits
    // in the field meanwhile, and goes back to the part it was on.
    function show() {
        let at = -1
        for (let i = 0; i < repeater.count; ++i) {
            if (repeater.itemAt(i).activeFocus)
                at = i
        }
        const part = at >= 0 ? pieces[at].part : -1
        const words = at >= 0 ? pieceText(pieces[at]) : ""
        if (at >= 0)
            field.focusInput()
        pieces = reading
        if (at >= 0) {
            const same = pieces.findIndex(piece => piece.part >= 0 && root.pieceText(piece) === words)
            focusPart(same >= 0 ? pieces[same].part : part)
        }
    }

    onReadingChanged: show()
    Component.onCompleted: show()
    readonly property color fg: themeObj ? themeObj.foreground : "white"
    readonly property color muted: themeObj ? (themeObj.colors.muted || themeObj.foreground) : "gray"
    readonly property color accent: themeObj ? themeObj.accent : "#4DA3FF"

    // Where it doesn't fit the lead goes first, then the beginning: what is being typed stays in sight.
    readonly property bool showsLead: lead.implicitWidth + 8 + row.implicitWidth <= width
    readonly property bool cut: row.implicitWidth > width
    property Item focusedPiece: null
    readonly property real pulled: { // how far a focused piece from the beginning is brought into sight
        if (!cut || !focusedPiece)
            return 0
        const start = row.LayoutMirroring.enabled ? row.width - focusedPiece.x - focusedPiece.width : focusedPiece.x
        return Math.max(0, row.width - start - view.width)
    }

    readonly property string spoken: {
        const _lang = root.languageKey
        return qsTr("Will search:") + " " + pieces.map(piece => root.pieceText(piece)).join(", ")
    }

    readonly property real windowWidth: Window.width

    implicitHeight: 24

    function pieceText(piece) {
        const _lang = root.languageKey
        return piece.kind === "text" ? qsTr("photos of “%1”").arg(piece.label) : field.chipName(piece)
    }

    function buttonAt(index, step) {
        for (let i = index; i >= 0 && i < repeater.count; i += step) {
            if (pieces[i].part >= 0)
                return repeater.itemAt(i)
        }
        return null
    }

    // By Shift+Tab from the field. False when nothing here can be turned.
    function focusEnd(first) {
        const piece = first ? buttonAt(0, 1) : buttonAt(repeater.count - 1, -1)
        if (piece)
            piece.forceActiveFocus(first ? Qt.TabFocusReason : Qt.BacktabFocusReason)
        return Boolean(piece)
    }

    // The words that were turned, whatever piece they are in now.
    function focusPart(part) {
        for (let i = 0; i < repeater.count; ++i) {
            if (pieces[i].part >= part) {
                repeater.itemAt(i).forceActiveFocus(Qt.OtherFocusReason)
                return
            }
        }
    }

    function turn(part, byKeyboard) {
        if (byKeyboard)
            field.focusInput()
        field.turn(part)
        if (byKeyboard)
            focusPart(part)
    }

    // Typing goes on in the field from here too, and Down goes to the shelf.
    Keys.onShortcutOverride: event => field.overrideShortcut(event)
    Keys.onPressed: event => event.accepted = field.takeKey(event)

    clip: true
    Accessible.role: Accessible.Grouping
    Accessible.name: spoken

    HoverHandler { id: hover }
    PlainToolTip { // the attached one shows names as HTML
        id: tip
        objectName: "searchReadingTip"
        themeObj: root.themeObj
        visible: hover.hovered && !root.showsLead
        delay: 500
        text: root.spoken
        // Below the line and from where it begins, in as many lines as it takes. The margins keep it in the window.
        x: root.LayoutMirroring.enabled ? root.width - width : 0
        y: root.height + 8
        maxWidth: Math.min(400, root.windowWidth - 2 * tip.margins - tip.leftPadding - tip.rightPadding)
    }

    Text {
        id: lead
        objectName: "searchReadingLead"
        visible: root.showsLead
        x: root.LayoutMirroring.enabled ? (view.x + row.width + 8) : (view.x + row.x - implicitWidth - 8)
        anchors.verticalCenter: parent.verticalCenter
        text: {
            const _lang = root.languageKey
            return qsTr("Will search:")
        }
        font.pixelSize: 12
        color: root.muted
        Accessible.ignored: true
    }

    Item {
        id: view
        anchors.fill: parent
        anchors.leftMargin: root.showsLead ? lead.implicitWidth + 8 : root.cut ? ellipsis.implicitWidth + 4 : 0
        clip: true

        Row {
            id: row
            objectName: "searchReadingRow"
            anchors.verticalCenter: parent.verticalCenter
            // Trailing-edge aligned beside the search box in both directions so "Will search:" stays
            // adjacent to what is typed on wide monitors, and the end stays pinned when cut (#624).
            x: root.LayoutMirroring.enabled ? -root.pulled : view.width - width + root.pulled
            spacing: 6

            Repeater {
                id: repeater
                model: root.pieces

                delegate: T.Button {
                    id: piece
                    required property var modelData
                    required property int index
                    readonly property bool turns: modelData.part >= 0
                    objectName: "searchReadingPiece" + index
                    // Longer than there is room for: its end stays, as the row's does.
                    width: Math.min(implicitWidth, Math.max(60, root.width - ellipsis.implicitWidth - 4))
                    implicitWidth: contentItem.implicitWidth + leftPadding + rightPadding
                    height: 22
                    leftPadding: turns ? 7 : 0
                    rightPadding: turns ? 7 : 0
                    enabled: turns
                    // Not in the window's chain: Tab comes here from the field, wherever this is in the bar.
                    focusPolicy: Qt.NoFocus
                    text: root.pieceText(modelData)
                    Accessible.role: turns ? Accessible.Button : Accessible.StaticText
                    Accessible.name: text
                    Accessible.description: {
                        const _lang = root.languageKey
                        return turns ? qsTr("Change how this is understood") : ""
                    }
                    onClicked: root.turn(modelData.part, activeFocus)
                    onActiveFocusChanged: {
                        if (activeFocus)
                            root.focusedPiece = piece
                        else if (root.focusedPiece === piece)
                            root.focusedPiece = null
                    }
                    Keys.onReturnPressed: clicked()
                    Keys.onEnterPressed: clicked()
                    Keys.onTabPressed: {
                        const next = root.buttonAt(index + 1, 1)
                        if (next)
                            next.forceActiveFocus(Qt.TabFocusReason)
                        else
                            root.field.focusStart()
                    }
                    Keys.onBacktabPressed: event => {
                        const before = root.buttonAt(index - 1, -1)
                        if (before)
                            before.forceActiveFocus(Qt.BacktabFocusReason)
                        event.accepted = Boolean(before)
                    }
                    background: Rectangle {
                        visible: piece.turns
                        radius: Math.min(5, root.themeObj ? root.themeObj.radius : 5)
                        color: root.themeObj ? root.themeObj.colors.selection : "#333"
                        border.width: piece.activeFocus || piece.hovered ? 1 : 0
                        border.color: piece.activeFocus ? root.accent : root.muted
                    }
                    contentItem: Item {
                        implicitWidth: label.implicitWidth + (piece.turns ? 11 : 0)
                        Text {
                            id: label
                            anchors.left: parent.left
                            anchors.verticalCenter: parent.verticalCenter
                            width: Math.min(implicitWidth, parent.width - (piece.turns ? 11 : 0))
                            textFormat: Text.PlainText
                            text: piece.text
                            elide: Text.ElideLeft
                            font.pixelSize: 12
                            color: root.fg
                            Accessible.ignored: true
                        }
                        Text {
                            visible: piece.turns
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            text: "▾"
                            font.pixelSize: 10
                            color: root.muted
                            Accessible.ignored: true
                        }
                    }
                }
            }
        }
    }

    Text {
        id: ellipsis
        objectName: "searchReadingCut"
        visible: root.cut
        anchors.left: parent.left
        anchors.verticalCenter: parent.verticalCenter
        text: "…"
        font.pixelSize: 12
        color: root.muted
        Accessible.ignored: true
    }
}

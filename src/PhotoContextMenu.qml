// Shared themed action popup for photo tiles, albums, and the application menu.
// Built on Popup (already loaded by Main.qml) so it adds zero startup modules,
// follows the live Omarchy theme and RTL layout, and supports full keyboard navigation.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Popup {
    id: root
    objectName: "contextMenu"

    property bool rightToLeft: false
    // Array of { id, text, glyph?, shortcut?, trailing?, enabled?, visible?, destructive?,
    // separator? }. A shortcut is drawn as key caps; trailing is plain text in its place.
    property var items: []
    property string menuName: qsTr("Context menu")

    signal triggered(string actionId)

    property real anchorX: 0
    property real anchorY: 0
    property bool openedByKeyboard: false
    property bool actionTriggered: false
    property string focusedActionId: ""
    property Item returnFocusTarget: null
    // The button that toggles the menu, when one opened it. It is then the menu's parent, so
    // that a press on it is left to the button, and the menu ends where the button does.
    property Item opener: null

    readonly property int cornerRadius: Math.min(8, theme.radius)

    readonly property var normalizedItems: {
        const out = []
        let separator = false // one goes before the next item
        for (const entry of root.items.filter(entry => entry.visible !== false)) {
            if (!entry.separator) {
                if (separator)
                    out.push({ separator: true })
                out.push(entry)
            }
            separator = Boolean(entry.separator) && out.length > 0
        }
        return out
    }

    // With an icon on any item, every row keeps the column, so that the texts line up.
    readonly property bool hasGlyphs: normalizedItems.some(entry => Boolean(entry.glyph))
    // On short windows (720x480), tighten vertical padding of tall menus so every row stays on screen.
    readonly property bool compact: Boolean(area && area.height > 0 && normalizedItems.length > 10 && area.height < 560)
    // What the menu has to fit in: the window. Shorter still (a tiled window), the menu scrolls.
    readonly property Item area: root.parent ? root.parent.Window.contentItem : null
    readonly property int margin: 8

    modal: false
    focus: true
    padding: 6
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    enter: null
    exit: null

    width: Math.min(Math.max(210, Math.min(400, Math.ceil(contentColumn.implicitWidth) + leftPadding + rightPadding)),
                    area && area.width > 0 ? area.width - 2 * margin : 400)
    height: area && area.height > 0 ? Math.min(implicitHeight, area.height - 2 * margin) : implicitHeight

    function clampPosition() {
        const p = root.parent
        if (!p || p.width <= 0 || p.height <= 0)
            return
        const w = root.width
        const h = root.height
        // Anchors are in window coordinates; x and y are the parent's.
        const origin = root.opener ? p.mapToItem(null, 0, 0) : Qt.point(0, 0)
        const desiredX = root.rightToLeft !== Boolean(root.opener) ? (root.anchorX - w) : root.anchorX
        root.x = Math.round(Math.max(margin, Math.min(desiredX, Math.max(margin, area.width - w - margin))) - origin.x)
        root.y = Math.round(Math.max(margin, Math.min(root.anchorY, Math.max(margin, area.height - h - margin))) - origin.y)
    }

    function openAt(sceneX, sceneY, fromKeyboard, focusTarget, opener) {
        root.anchorX = sceneX
        root.anchorY = sceneY
        root.openedByKeyboard = Boolean(fromKeyboard)
        root.returnFocusTarget = focusTarget || null
        root.actionTriggered = false
        root.focusedActionId = ""
        if (root.opened)
            root.close()
        root.opener = opener || null
        root.clampPosition()
        root.open()
    }

    function focusButton(button) {
        button.forceActiveFocus(Qt.TabFocusReason)
        const top = button.mapToItem(contentColumn, 0, 0).y
        menuWheel.stop()
        menuScroll.contentY = Math.max(top + button.height - menuScroll.height, Math.min(menuScroll.contentY, top))
    }

    function restoreFocusedAction() {
        if (!root.opened)
            return
        const buttons = actionButtons()
        if (buttons.length === 0) {
            contentColumn.forceActiveFocus(Qt.PopupFocusReason)
            return
        }
        // The first item, when the one that had the focus disappeared.
        if (root.focusedActionId !== "" || root.openedByKeyboard)
            root.focusButton(buttons.find(b => b.objectName === "contextMenuItem_" + root.focusedActionId) ?? buttons[0])
    }

    onNormalizedItemsChanged: {
        if (root.opened)
            Qt.callLater(root.restoreFocusedAction)
    }

    function actionButtons() {
        const buttons = []
        for (let i = 0; i < itemRepeater.count; ++i) {
            const row = itemRepeater.itemAt(i) as MenuEntry
            if (row && row.actionButton && row.actionButton.enabled)
                buttons.push(row.actionButton)
        }
        return buttons
    }

    function focusAction(index) {
        const buttons = actionButtons()
        if (buttons.length === 0)
            return
        root.focusButton(buttons[(index + buttons.length) % buttons.length])
    }

    function moveFocus(step) {
        const current = actionButtons().findIndex(b => b.activeFocus)
        focusAction(current < 0 && step < 0 ? -1 : current + step)
    }

    function trigger(actionId) {
        root.actionTriggered = true
        root.close()
        root.triggered(actionId)
    }

    onAboutToShow: {
        menuWheel.stop()
        menuScroll.contentY = 0
    }

    onOpened: {
        clampPosition()
        if (root.openedByKeyboard)
            focusAction(0)
        else
            contentColumn.forceActiveFocus(Qt.PopupFocusReason)
    }

    onClosed: {
        if (!root.actionTriggered && root.returnFocusTarget && root.returnFocusTarget.visible)
            root.returnFocusTarget.forceActiveFocus(Qt.PopupFocusReason)
        root.actionTriggered = false
        root.focusedActionId = ""
    }

    onWidthChanged: if (opened) clampPosition()
    onHeightChanged: if (opened) clampPosition()

    component MenuEntry: Item {
        id: entryItem
        required property var modelData
        required property int index

        readonly property bool isSeparator: Boolean(modelData.separator)
        readonly property AbstractButton actionButton: isSeparator ? null : menuButton

        Layout.fillWidth: true
        implicitWidth: isSeparator ? 0 : Math.ceil(menuButton.implicitWidth)
        implicitHeight: isSeparator ? (root.compact ? 5 : 9)
                                    : Math.max(root.compact ? 24 : 32, Math.ceil(menuButton.implicitHeight))

        Rectangle {
            visible: entryItem.isSeparator
            anchors.verticalCenter: parent.verticalCenter
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.leftMargin: 6
            anchors.rightMargin: 6
            height: 1
            color: theme.colors.selection
            Accessible.ignored: true
        }

        AbstractButton {
            id: menuButton
            objectName: entryItem.isSeparator ? "" : "contextMenuItem_" + entryItem.modelData.id
            visible: !entryItem.isSeparator
            enabled: !entryItem.isSeparator && entryItem.modelData.enabled !== false
            anchors.fill: parent
            leftPadding: 10
            rightPadding: 10
            topPadding: root.compact ? 2 : 6
            bottomPadding: root.compact ? 2 : 6
            focusPolicy: Qt.StrongFocus
            hoverEnabled: true

            readonly property bool destructive: Boolean(entryItem.modelData.destructive)
            readonly property string shortcutText: entryItem.modelData.shortcut || ""
            readonly property string trailingText: entryItem.modelData.trailing || ""

            text: entryItem.modelData.text || ""
            Accessible.role: Accessible.MenuItem
            Accessible.name: text
            Accessible.description: shortcutText || trailingText

            // The column has the other keys. These the button would take itself.
            Keys.onTabPressed: root.moveFocus(1)
            Keys.onBacktabPressed: root.moveFocus(-1)
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            Keys.onSpacePressed: clicked()
            onActiveFocusChanged: if (activeFocus) root.focusedActionId = entryItem.modelData.id
            onClicked: root.trigger(entryItem.modelData.id)

            background: Rectangle {
                radius: Math.min(5, root.cornerRadius)
                color: (menuButton.down || menuButton.hovered || menuButton.activeFocus)
                       ? (menuButton.destructive
                          ? Qt.rgba(theme.colors.red.r, theme.colors.red.g, theme.colors.red.b, 0.16)
                          : theme.colors.selection)
                       : "transparent"
                border.width: menuButton.activeFocus ? 1 : 0
                border.color: menuButton.destructive ? theme.colors.red : theme.accent
            }

            contentItem: RowLayout {
                spacing: 16
                opacity: menuButton.enabled ? 1.0 : 0.45

                Text {
                    objectName: menuButton.objectName + "Glyph"
                    visible: root.hasGlyphs
                    Layout.preferredWidth: 16
                    Layout.rightMargin: -6 // closer to its text than the shortcut is
                    horizontalAlignment: Text.AlignHCenter
                    textFormat: Text.PlainText
                    text: entryItem.modelData.glyph || ""
                    font.family: "Chitra Media"
                    font.pixelSize: 14
                    color: menuButton.destructive ? theme.colors.red : theme.colors.muted
                    Accessible.ignored: true
                }

                Label {
                    objectName: menuButton.objectName + "Label"
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    text: menuButton.text
                    color: menuButton.destructive ? theme.colors.red : theme.foreground
                    font.pixelSize: 13
                    elide: Text.ElideRight
                }

                Row {
                    objectName: menuButton.objectName + "Shortcut"
                    visible: menuButton.shortcutText !== ""
                    spacing: 3
                    // Ctrl+S reads left to right in every language.
                    LayoutMirroring.enabled: false

                    Repeater {
                        // Split a chord at each "+" but a final one, which is the key itself.
                        model: menuButton.shortcutText !== "" ? menuButton.shortcutText.split(/\+(?=.)/) : []
                        delegate: KeyCap {
                            bg: theme.background
                            fg: menuButton.destructive ? theme.colors.red : theme.foreground
                            cornerRadius: root.cornerRadius
                        }
                    }
                }

                Label {
                    objectName: menuButton.objectName + "Trailing"
                    visible: text !== ""
                    textFormat: Text.PlainText
                    text: menuButton.trailingText
                    color: theme.colors.muted
                    font.pixelSize: 12
                }
            }
        }
    }

    background: Rectangle {
        color: theme.background
        border.width: 1
        border.color: theme.colors.selection
        radius: root.cornerRadius
    }

    contentItem: Flickable {
        id: menuScroll
        objectName: "contextMenuScroll"
        implicitWidth: contentColumn.implicitWidth
        implicitHeight: contentColumn.implicitHeight
        contentHeight: contentColumn.implicitHeight
        clip: scrolls
        interactive: scrolls
        boundsBehavior: Flickable.StopAtBounds
        readonly property bool scrolls: contentHeight > height
        // Return must not press an item out of sight: a shorter window follows the focused one,
        // and scrolling by hand lets go of it.
        onHeightChanged: root.restoreFocusedAction()
        onMovementStarted: letGo()
        function letGo() {
            root.focusedActionId = ""
            root.openedByKeyboard = false // or its first item would be focused again
            contentColumn.forceActiveFocus(Qt.PopupFocusReason)
        }

        WheelScroller {
            id: menuWheel
            flickable: menuScroll
            enabled: menuScroll.scrolls
            onUserScroll: menuScroll.letGo()
        }

        ColumnLayout {
            id: contentColumn
            objectName: "contextMenuColumn"
            width: menuScroll.width
            focus: true
            spacing: root.compact ? 0 : 2
            LayoutMirroring.enabled: root.rightToLeft
            LayoutMirroring.childrenInherit: true
            Accessible.role: Accessible.PopupMenu
            Accessible.name: root.menuName

            Keys.onShortcutOverride: function(event) {
                event.accepted = [Qt.Key_Up, Qt.Key_Down, Qt.Key_Home, Qt.Key_End, Qt.Key_Tab, Qt.Key_Backtab,
                                  Qt.Key_Return, Qt.Key_Enter, Qt.Key_Space].includes(event.key)
            }
            Keys.onUpPressed: root.moveFocus(-1)
            Keys.onDownPressed: root.moveFocus(1)
            Keys.onTabPressed: root.moveFocus(1)
            Keys.onBacktabPressed: root.moveFocus(-1)
            Keys.onPressed: event => {
                event.accepted = event.key === Qt.Key_Home || event.key === Qt.Key_End
                if (event.accepted)
                    root.focusAction(event.key === Qt.Key_Home ? 0 : -1)
            }

            Repeater {
                id: itemRepeater
                model: root.normalizedItems
                delegate: MenuEntry {}
                // Restore keyboard focus synchronously as delegates rebuild (e.g. when viewer info
                // arrives while the menu is open), so a Return/Space press never falls in the gap
                // before Qt.callLater(restoreFocusedAction) (#713).
                onItemAdded: function(index, item) {
                    const entry = item as MenuEntry
                    if (root.opened && entry && entry.actionButton && entry.actionButton.enabled
                            && entry.actionButton.objectName === "contextMenuItem_" + root.focusedActionId)
                        entry.actionButton.forceActiveFocus(Qt.TabFocusReason)
                }
            }
        }
    }
}

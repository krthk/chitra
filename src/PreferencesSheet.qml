// Preferences (F0.4, owner decision Q31): the content of an in-window sheet, loaded by
// Main.qml on first open, so it costs nothing until then. One control per setting in
// config::schema() (backend.settings), all on one scrolling page under a heading per
// section, with a list that jumps to them and follows the scrolling (Q51). Each change
// saves to config.toml at once. A setting away from its default offers a reset, which
// removes its line from config.toml (#279). Labels live here because qsTr needs literal
// strings.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: root
    objectName: "preferencesSheet"

    property var backendRef: null
    property var themeObj: null
    property string languageKey: "en"
    property bool rightToLeft: false
    property string glyphFont: ""
    property string glyphReset: ""

    signal closeRequested()

    readonly property color fg: themeObj ? themeObj.foreground : "white"
    readonly property color muted: themeObj ? (themeObj.colors.muted || themeObj.foreground) : "gray"
    readonly property color line: themeObj ? themeObj.colors.selection : "#333"
    readonly property color accent: themeObj ? themeObj.accent : "#4DA3FF"
    readonly property int cornerRadius: themeObj ? themeObj.radius : 8

    // How each setting is shown, in page order. A setting the schema gains needs an entry
    // here; a test checks every one has its control.
    readonly property var presentation: {
        const _lang = root.languageKey
        return {
            "cache.limit_gb": {
                section: "library",
                title: qsTr("Cache limit"),
                help: qsTr("Photos kept here so they open fast. iCloud keeps every original."),
                autoHint: qsTr("Auto keeps it to a tenth of the disk, less when the disk is nearly full."),
                unit: qsTr("GB"),
                from: 1,
                to: 1000,
                // Turning Auto off starts from the limit in force, so the click evicts nothing.
                startValue: () => Math.max(1, Math.round(root.backendRef ? root.backendRef.cacheLimitInForceGb : 1))
            },
            "cache.prepare_previews": {
                section: "library",
                title: qsTr("Prepare previews in the background"),
                help: qsTr("Small previews download ahead, so photos show sooner.")
            },
            "icloud.writes": {
                section: "library",
                title: qsTr("Allow changes to iCloud"),
                help: qsTr("Favorite, delete and add photos from Chitra.")
            },
            "icloud.work_after_close": {
                section: "library",
                title: qsTr("Keep working after closing"),
                help: qsTr("Finish a running sync, uploads and getting search ready after the window closes.")
            },
            "icloud.catch_up": {
                section: "library",
                title: qsTr("Catch up while closed"),
                help: qsTr("Look for new photos in iCloud on a schedule. Nothing runs in between."),
                choiceLabels: {
                    "off": qsTr("Off"),
                    "hourly": qsTr("Every hour"),
                    "daily": qsTr("Every day")
                },
                unavailable: root.backendRef && !root.backendRef.canCatchUp ? qsTr("Scheduling needs systemd.") : ""
            },
            "grid.default_view": {
                section: "viewing",
                title: qsTr("Open in"),
                help: qsTr("The view Chitra starts in."),
                choiceLabels: {
                    "years": qsTr("Years"),
                    "months": qsTr("Months"),
                    "days": qsTr("Days"),
                    "all": qsTr("All Photos")
                }
            },
            "viewer.videos_start_muted": {
                section: "viewing",
                title: qsTr("Start videos muted"),
                help: qsTr("Videos and Live Photos open without sound.")
            },
            "slideshow.interval_s": {
                section: "viewing",
                title: qsTr("Slideshow"),
                help: qsTr("How long each photo stays on screen."),
                unit: qsTr("seconds")
            },
            "drag.format": {
                section: "viewing",
                title: qsTr("Dragging a photo out hands over"),
                help: qsTr("Automatic picks what the other app accepts."),
                choiceLabels: {
                    "auto": qsTr("Automatic"),
                    "jpeg": qsTr("JPEG"),
                    "original": qsTr("Original")
                }
            },
            "search.index": {
                section: "search",
                title: qsTr("Get search ready"),
                help: qsTr("Chitra looks at each photo once, on this computer. Nothing leaves it."),
                choiceLabels: {
                    "auto": qsTr("Automatic"),
                    "local": qsTr("Automatic, without downloading photos"),
                    "manual": qsTr("Only when I start it")
                }
            }
        }
    }
    // The list's entries and the page's headings.
    readonly property var sections: {
        const _lang = root.languageKey
        return [
            { id: "library", title: qsTr("Library"), heading: qsTr("Library on this computer") },
            { id: "viewing", title: qsTr("Viewing"), heading: qsTr("Viewing") },
            { id: "search", title: qsTr("Search"), heading: qsTr("Search") }
        ]
    }
    readonly property var sectionIds: ["library", "viewing", "search"]
    // The list's marked entry.
    property int sectionIndex: 0
    // The entry chosen in the list, whose heading stays at the top through layout changes
    // until the user scrolls or moves to a setting; -1 then.
    property int jumpTarget: -1
    // Whether the marked entry follows the page: from the user's scroll until a jump.
    property bool following: false

    // The schema's ids never change while the app runs, so the rows are made once and keep
    // their focus when a value changes; values come from `current`.
    property var schemaIds: []
    readonly property var current: {
        const map = {}
        for (const setting of (backendRef ? backendRef.settings : []))
            map[setting.id] = setting
        return map
    }
    property var rowIds: ({}) // section id -> its settings, in page order
    onBackendRefChanged: {
        const known = (backendRef ? backendRef.settings : []).map(setting => setting.id)
        const rows = {}
        for (const section of sectionIds)
            rows[section] = Object.keys(presentation).filter(id => presentation[id].section === section && known.includes(id))
        rowIds = rows
        if (visible && backendRef)
            backendRef.checkCatchUp()
    }

    // Whether a setting is at its default. Without a default (Auto), unset or not a positive
    // number is Auto.
    function atDefault(setting: var): bool {
        if (setting.defaultValue === undefined)
            return !(setting.value > 0)
        return setting.value === setting.defaultValue
    }

    // Where a section starts on the page: its heading, under the hairline above it.
    function headingY(index: int): real {
        const section = sectionRepeater.itemAt(index) as SectionColumn
        return section ? section.y + section.headingOffset : 0
    }
    function maximumY(): real {
        return Math.max(0, settingsScroll.contentHeight - settingsScroll.height)
    }
    function scrollPage(y: real) {
        pageWheel.stop()
        settingsScroll.cancelFlick()
        settingsScroll.contentY = Math.max(0, Math.min(maximumY(), y))
    }
    function chooseSection(index: int) {
        following = false
        jumpTarget = index
        sectionIndex = index
        scrollPage(headingY(index))
    }
    function jumpTo(id: string) {
        chooseSection(sectionIds.indexOf(id))
    }
    function userScrolled() {
        jumpTarget = -1
        following = true
        follow() // now, too: at the page's end a wheel turn moves nothing
    }
    // Marks the section at the top of the viewport, and the last one at the page's end.
    function follow() {
        const max = maximumY()
        if (max <= 0)
            return
        let index = 0
        for (let i = 1; i < sections.length; ++i) {
            if (settingsScroll.contentY >= max - 1 || headingY(i) <= settingsScroll.contentY + settingsCol.spacing)
                index = i
        }
        sectionIndex = index
    }
    function relayout() {
        if (jumpTarget >= 0)
            scrollPage(headingY(jumpTarget))
        else if (following)
            follow()
    }

    // Focus that moves into a setting marks its section and brings it into view. Not for a
    // click: the page must not move under a pressed mouse button.
    readonly property var focusedItem: Window.activeFocusItem
    onFocusedItemChanged: {
        let control = null
        for (let item = focusedItem; item; item = item.parent) {
            if (!control && item.focusReason !== undefined)
                control = item
            if (item.isSettingRow === true) {
                revealRow(item, !!control && control.focusReason === Qt.MouseFocusReason)
                return
            }
        }
    }
    function revealRow(row: var, byMouse: bool) {
        jumpTarget = -1
        if (byMouse)
            return
        following = false
        sectionIndex = sectionIds.indexOf(row.sectionId)
        // A section's first setting brings its heading along.
        const top = row.first ? headingY(sectionIndex) : row.mapToItem(settingsCol, 0, 0).y
        const bottom = row.mapToItem(settingsCol, 0, row.height).y
        if (top < settingsScroll.contentY)
            scrollPage(top)
        else if (bottom > settingsScroll.contentY + settingsScroll.height)
            scrollPage(bottom - settingsScroll.height)
    }

    // What went wrong with config.toml, shown in the footer until the sheet closes,
    // "Open config file" is tried again, or a setting that couldn't be saved has been.
    property string problem: ""
    onVisibleChanged: {
        if (!visible)
            problem = ""
        else if (backendRef)
            backendRef.checkCatchUp()
    }
    Connections {
        target: root.backendRef
        // One that comes while the sheet is closed isn't kept for the next time it opens.
        function onConfigProblem(message: string) { if (root.visible) root.problem = message }
    }

    function focusSections() {
        sectionList.forceActiveFocus()
    }

    implicitWidth: 680
    implicitHeight: 420
    LayoutMirroring.enabled: rightToLeft
    LayoutMirroring.childrenInherit: true

    // Only while shown: armed when hidden, it clashes with Main.qml's opener (same sequence)
    // and neither fires, so Ctrl+, could not reopen the sheet.
    Shortcut {
        sequence: "Ctrl+,"
        enabled: root.visible
        onActivated: root.closeRequested()
    }

    // An on/off switch drawn from rectangles: Material's Switch and CheckBox load image
    // plugins for their indicators.
    component Toggle: AbstractButton {
        id: toggle
        property bool on: false
        focusPolicy: Qt.StrongFocus
        implicitWidth: 44
        implicitHeight: 24
        Accessible.role: Accessible.CheckBox
        Accessible.checkable: true
        Accessible.checked: on
        Keys.onReturnPressed: clicked()
        Keys.onEnterPressed: clicked()
        background: Rectangle {
            radius: height / 2
            color: toggle.on ? root.accent : "transparent"
            opacity: toggle.enabled ? 1 : 0.5
            border.width: toggle.activeFocus ? 2 : 1
            border.color: toggle.activeFocus ? root.fg : (toggle.on ? root.accent : root.muted)

            Rectangle {
                width: 16
                height: 16
                radius: 8
                anchors.verticalCenter: parent.verticalCenter
                // Mirrored in RTL like the rest of the layout.
                x: (toggle.on !== root.rightToLeft) ? parent.width - width - 4 : 4
                color: toggle.on ? (root.themeObj ? root.themeObj.accentForeground : "black") : root.muted
                Behavior on x { NumberAnimation { duration: 90 } }
            }
        }
    }

    // One option of a Choice setting, drawn like SheetButton but marked when it is the value.
    component ChoiceOption: AbstractButton {
        id: option
        property bool chosen: false
        focusPolicy: Qt.StrongFocus
        implicitHeight: 30
        implicitWidth: optionLabel.implicitWidth + 24
        Accessible.role: Accessible.RadioButton
        Accessible.name: text
        Accessible.checkable: true
        Accessible.checked: chosen
        Keys.onReturnPressed: clicked()
        Keys.onEnterPressed: clicked()
        background: Rectangle {
            radius: Math.min(6, root.cornerRadius)
            color: option.chosen ? root.accent : (option.down ? root.line : "transparent")
            opacity: option.enabled ? 1 : 0.5
            border.width: option.activeFocus ? 2 : 1
            border.color: option.activeFocus ? root.fg : (option.chosen ? root.accent : root.line)
        }
        contentItem: Label {
            id: optionLabel
            text: option.text
            color: option.chosen && root.themeObj ? root.themeObj.accentForeground : root.fg
            font: option.font
            textFormat: Text.PlainText
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
    }

    // Drawn like Main.qml's SecondaryButton (Diagnostics' Close).
    component SheetButton: AbstractButton {
        id: sheetButton
        focusPolicy: Qt.StrongFocus
        implicitHeight: 34
        implicitWidth: buttonLabel.implicitWidth + 24
        Accessible.role: Accessible.Button
        Accessible.name: text
        Keys.onReturnPressed: clicked()
        Keys.onEnterPressed: clicked()
        background: Rectangle {
            radius: Math.min(6, root.cornerRadius)
            color: sheetButton.down ? root.line : "transparent"
            border.width: 1
            border.color: sheetButton.activeFocus ? root.accent : sheetButton.hovered ? root.muted : root.line
        }
        contentItem: Label {
            id: buttonLabel
            text: sheetButton.text
            color: root.fg
            font: sheetButton.font
            textFormat: Text.PlainText
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
    }

    // Puts a changed setting back to its default.
    component ResetArrow: AbstractButton {
        id: arrow
        focusPolicy: Qt.StrongFocus
        hoverEnabled: true
        implicitWidth: 22
        implicitHeight: 22
        Accessible.role: Accessible.Button
        Keys.onReturnPressed: clicked()
        Keys.onEnterPressed: clicked()
        ToolTip.visible: hovered
        ToolTip.delay: 400
        ToolTip.text: qsTr("Reset")
        background: Rectangle {
            radius: Math.min(6, root.cornerRadius)
            color: arrow.down || arrow.hovered ? root.line : "transparent"
            border.width: arrow.activeFocus ? 1 : 0
            border.color: root.accent
        }
        contentItem: Text {
            text: root.glyphReset
            font.family: root.glyphFont
            font.pixelSize: 13
            color: arrow.hovered || arrow.activeFocus ? root.fg : root.muted
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            Accessible.ignored: true
        }
    }

    // One section of the page, as the jumps and focusFirstSetting() see it.
    component SectionColumn: ColumnLayout {
        property real headingOffset: 0
        property Repeater rows: null
    }

    component Hint: Label {
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 12
        color: root.muted
        textFormat: Text.PlainText
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 12

        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 16

            ListView {
                id: sectionList
                objectName: "preferencesSections"
                Layout.preferredWidth: 160
                Layout.fillHeight: true
                model: root.sections
                currentIndex: root.sectionIndex
                keyNavigationEnabled: false
                interactive: false
                spacing: 2
                focus: true
                activeFocusOnTab: true
                Accessible.role: Accessible.List
                Accessible.name: qsTr("Sections")
                Keys.onUpPressed: root.chooseSection(Math.max(0, root.sectionIndex - 1))
                Keys.onDownPressed: root.chooseSection(Math.min(count - 1, root.sectionIndex + 1))
                Keys.onTabPressed: event => event.accepted = root.focusFirstSetting(Qt.TabFocusReason)
                Keys.onRightPressed: event => { if (root.rightToLeft) event.accepted = false; else root.focusFirstSetting(Qt.TabFocusReason) }
                Keys.onLeftPressed: event => { if (!root.rightToLeft) event.accepted = false; else root.focusFirstSetting(Qt.TabFocusReason) }

                delegate: Rectangle {
                    id: sectionRow
                    required property var modelData
                    required property int index
                    readonly property bool isCurrent: index === root.sectionIndex
                    objectName: "preferencesSection_" + modelData.id
                    width: ListView.view.width
                    height: 32
                    radius: Math.min(4, root.cornerRadius)
                    color: isCurrent ? root.line : "transparent"
                    border.width: isCurrent && sectionList.activeFocus ? 1 : 0
                    border.color: root.accent
                    Accessible.role: Accessible.ListItem
                    Accessible.name: modelData.title
                    Accessible.selectable: true
                    Accessible.selected: isCurrent
                    Accessible.onPressAction: select()

                    function select() {
                        sectionList.forceActiveFocus()
                        root.chooseSection(sectionRow.index)
                    }

                    Label {
                        anchors.fill: parent
                        anchors.leftMargin: 10
                        anchors.rightMargin: 10
                        verticalAlignment: Text.AlignVCenter
                        horizontalAlignment: Text.AlignLeft
                        text: sectionRow.modelData.title
                        color: root.fg
                        font.bold: sectionRow.isCurrent
                        elide: Text.ElideRight
                    }
                    MouseArea {
                        anchors.fill: parent
                        onClicked: sectionRow.select()
                    }
                }
            }

            Rectangle {
                Layout.preferredWidth: 1
                Layout.fillHeight: true
                color: root.line
            }

            Flickable {
                id: settingsScroll
                objectName: "preferencesSettings"
                // Room for the scroll bar beside the controls.
                readonly property int gutter: 24
                Layout.fillWidth: true
                Layout.fillHeight: true
                contentWidth: width
                contentHeight: settingsCol.implicitHeight
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                onContentHeightChanged: root.relayout()
                onHeightChanged: root.relayout()
                onContentYChanged: if (root.following) root.follow()
                onDragStarted: root.userScrolled()
                ScrollBar.vertical: ScrollBar {
                    objectName: "preferencesScrollBar"
                    policy: settingsScroll.contentHeight > settingsScroll.height ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff
                    onPressedChanged: if (pressed) root.userScrolled()
                }

                WheelScroller {
                    id: pageWheel
                    objectName: "preferencesWheelScroller"
                    flickable: settingsScroll
                    onUserScroll: root.userScrolled()
                }

                ColumnLayout {
                    id: settingsCol
                    x: root.rightToLeft ? settingsScroll.gutter : 0
                    width: settingsScroll.width - settingsScroll.gutter
                    spacing: 18

                    Repeater {
                        id: sectionRepeater
                        model: root.sectionIds

                        delegate: SectionColumn {
                            id: section
                            required property string modelData
                            required property int index
                            headingOffset: heading.y
                            rows: settingRows
                            Layout.fillWidth: true
                            spacing: 18
                            onYChanged: root.relayout()

                            Rectangle {
                                visible: section.index > 0
                                Layout.fillWidth: true
                                Layout.preferredHeight: 1
                                color: root.line
                            }
                            Label {
                                id: heading
                                objectName: "preferencesHeading_" + section.modelData
                                Layout.fillWidth: true
                                text: root.sections[section.index].heading
                                font.pixelSize: 11
                                font.bold: true
                                font.capitalization: Font.AllUppercase
                                color: root.muted
                                wrapMode: Text.Wrap
                                textFormat: Text.PlainText
                                Accessible.role: Accessible.Heading
                                Accessible.name: text
                            }

                            Repeater {
                                id: settingRows
                                model: root.rowIds[section.modelData] || []

                                delegate: ColumnLayout {
                                    id: row
                                    required property string modelData
                                    required property int index
                                    readonly property bool isSettingRow: true
                                    readonly property string sectionId: section.modelData
                                    readonly property bool first: index === 0
                                    readonly property var shown: root.presentation[modelData] || ({ section: "", title: modelData, help: "" })
                                    readonly property var setting: root.current[modelData] || ({})
                                    readonly property bool locked: !!setting.lockedBy
                                    // Unset, or not a positive number (limit_gb = 0), means Auto.
                                    readonly property bool isAuto: setting.type === "number" && setting.defaultValue === undefined
                                                                   && !(setting.value > 0)
                                    objectName: "setting_" + modelData
                                    Layout.fillWidth: true
                                    spacing: 6

                                    function focusControl(reason: int) {
                                        if (row.setting.type === "bool")
                                            boolToggle.forceActiveFocus(reason)
                                        else if (row.setting.type === "choice")
                                            choiceRow.focusValue(row.setting.value, reason)
                                        else if (autoToggle.visible)
                                            autoToggle.forceActiveFocus(reason)
                                        else
                                            numberBox.forceActiveFocus(reason)
                                    }

                                    GridLayout {
                                        Layout.fillWidth: true
                                        // A choice sits beside its title when that leaves the text room.
                                        columns: row.setting.type === "choice" && !choiceRow.beside ? 1 : 2
                                        columnSpacing: 16
                                        rowSpacing: 8

                                        ColumnLayout {
                                            Layout.fillWidth: true
                                            Layout.preferredWidth: 0
                                            spacing: 3

                                            RowLayout {
                                                Layout.fillWidth: true
                                                Layout.minimumHeight: 22 // the arrow's: it comes and goes
                                                spacing: 4

                                                Label {
                                                    Layout.fillWidth: true
                                                    Layout.maximumWidth: Math.ceil(implicitWidth)
                                                    text: row.shown.title
                                                    color: root.fg
                                                    font.pixelSize: 13
                                                    wrapMode: Text.Wrap
                                                    textFormat: Text.PlainText
                                                }
                                                ResetArrow {
                                                    objectName: "settingReset_" + row.modelData
                                                    visible: !row.locked && row.setting.id !== undefined && !root.atDefault(row.setting)
                                                    Accessible.name: qsTr("Reset %1 to its default").arg(row.shown.title)
                                                    onClicked: {
                                                        // This button goes with the reset: the focus moves to the control, which
                                                        // for a choice is the option the reset will choose.
                                                        if (row.setting.type === "choice")
                                                            choiceRow.focusValue(row.setting.defaultValue, Qt.OtherFocusReason)
                                                        else
                                                            row.focusControl(Qt.OtherFocusReason)
                                                        root.backendRef.setSetting(row.modelData, null)
                                                    }
                                                }
                                                Item { Layout.fillWidth: true }
                                            }
                                            Hint {
                                                text: row.shown.help
                                                visible: text !== ""
                                            }
                                            Hint {
                                                objectName: "settingAutoHint_" + row.modelData
                                                visible: autoToggle.visible && row.isAuto && !!row.shown.autoHint
                                                text: row.shown.autoHint || ""
                                            }
                                            Hint {
                                                objectName: "settingRestartNote_" + row.modelData
                                                visible: row.setting.live === false
                                                text: qsTr("Takes effect the next time Chitra starts.")
                                            }
                                            Hint {
                                                objectName: "settingUnavailableNote_" + row.modelData
                                                visible: text !== ""
                                                text: row.shown.unavailable || ""
                                            }
                                            Hint {
                                                objectName: "settingLockedNote_" + row.modelData
                                                visible: row.locked
                                                text: qsTr("Set by %1 in the environment, so it can't be changed here.").arg(row.setting.lockedBy || "")
                                            }
                                        }

                                        RowLayout {
                                            visible: row.setting.type !== "choice"
                                            spacing: 10

                                            Toggle {
                                                id: boolToggle
                                                objectName: "settingToggle_" + row.modelData
                                                visible: row.setting.type === "bool"
                                                enabled: !row.locked
                                                on: row.setting.value === true
                                                Accessible.name: row.shown.title
                                                Accessible.description: row.shown.help
                                                onClicked: root.backendRef.setSetting(row.modelData, !on)
                                            }

                                            // A number whose default is unset (Auto) gets an Auto switch.
                                            Label {
                                                visible: autoToggle.visible
                                                text: qsTr("Auto")
                                                color: root.fg
                                                font.pixelSize: 13
                                            }
                                            Toggle {
                                                id: autoToggle
                                                objectName: "settingAuto_" + row.modelData
                                                visible: row.setting.type === "number" && row.setting.defaultValue === undefined
                                                enabled: !row.locked
                                                on: row.isAuto
                                                Accessible.name: qsTr("Set %1 automatically").arg(row.shown.title)
                                                onClicked: root.backendRef.setSetting(row.modelData, on ? row.shown.startValue() : null)
                                            }

                                            SpinBox {
                                                id: numberBox
                                                objectName: "settingNumber_" + row.modelData
                                                visible: row.setting.type === "number"
                                                enabled: !row.locked && !row.isAuto
                                                editable: true
                                                from: row.shown.from !== undefined ? row.shown.from : Math.max(0, Math.ceil(row.setting.min || 0))
                                                to: row.shown.to !== undefined ? row.shown.to : (row.setting.max || 100000)
                                                Accessible.name: row.shown.unit ? qsTr("%1 in %2").arg(row.shown.title).arg(row.shown.unit) : row.shown.title
                                                onValueModified: root.backendRef.setSetting(row.modelData, value)
                                                // Follows the setting (an edit in config.toml, or Auto's own
                                                // limit while Auto is on) without breaking under the user's edits.
                                                function follow() {
                                                    const v = row.setting.value
                                                    const shownValue = (row.isAuto || v === undefined || v === null)
                                                                       ? (row.shown.startValue ? row.shown.startValue() : from) : Math.round(v)
                                                    if (value !== shownValue)
                                                        value = shownValue
                                                }
                                                Component.onCompleted: follow()
                                                Connections {
                                                    target: root
                                                    function onCurrentChanged() { numberBox.follow() }
                                                }
                                                // Auto's limit in force is worked out after the setting
                                                // changes, and arrives with cacheChanged.
                                                Connections {
                                                    target: root.backendRef
                                                    enabled: row.isAuto
                                                    function onCacheChanged() { numberBox.follow() }
                                                }
                                            }
                                            Label {
                                                visible: numberBox.visible && !!row.shown.unit
                                                text: row.shown.unit || ""
                                                color: root.muted
                                                font.pixelSize: 13
                                            }
                                        }

                                        // A choice's options in their own line, so long labels wrap, not clip.
                                        // Left and Right move through them in reading order (mirrored in RTL),
                                        // choosing as they go, like a radio group.
                                        Flow {
                                            id: choiceRow
                                            objectName: "settingChoice_" + row.modelData
                                            visible: row.setting.type === "choice"
                                            readonly property real naturalWidth: {
                                                let total = 0
                                                for (let i = 0; i < choiceOptions.count; ++i) {
                                                    const option = choiceOptions.itemAt(i)
                                                    total += option ? Math.ceil(option.implicitWidth) + spacing : 0
                                                }
                                                return Math.max(0, total - spacing)
                                            }
                                            readonly property bool beside: row.width - naturalWidth >= 240
                                            Layout.fillWidth: !beside
                                            Layout.preferredWidth: naturalWidth
                                            spacing: 8
                                            Accessible.role: Accessible.Grouping
                                            Accessible.name: row.shown.title

                                            // The option holding value, or the first.
                                            function focusValue(value: var, reason: int) {
                                                for (let i = 0; i < choiceOptions.count; ++i) {
                                                    if ((row.setting.choices || [])[i] === value) {
                                                        choiceOptions.itemAt(i).forceActiveFocus(reason)
                                                        return
                                                    }
                                                }
                                                choiceOptions.itemAt(0).forceActiveFocus(reason)
                                            }
                                            function step(from: int, delta: int) {
                                                const next = from + delta
                                                if (next < 0 || next >= choiceOptions.count)
                                                    return
                                                const item = choiceOptions.itemAt(next) as ChoiceOption
                                                item.forceActiveFocus()
                                                item.clicked()
                                            }

                                            Repeater {
                                                id: choiceOptions
                                                model: row.setting.choices || []
                                                delegate: ChoiceOption {
                                                    required property string modelData
                                                    required property int index
                                                    objectName: "settingChoice_" + row.modelData + "_" + modelData
                                                    text: (row.shown.choiceLabels || {})[modelData] || modelData
                                                    chosen: row.setting.value === modelData
                                                    enabled: !row.locked && !row.shown.unavailable
                                                    onClicked: root.backendRef.setSetting(row.modelData, modelData)
                                                    Keys.onLeftPressed: choiceRow.step(index, root.rightToLeft ? 1 : -1)
                                                    Keys.onRightPressed: choiceRow.step(index, root.rightToLeft ? -1 : 1)
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true

            Hint {
                objectName: "preferencesFooterNote"
                text: root.problem !== "" ? root.problem : qsTr("Saved to config.toml as you change them.")
                color: root.problem !== "" && root.themeObj ? (root.themeObj.colors.red || root.fg) : root.muted
            }

            // Creates the file with every setting commented out when there is none (Q34).
            SheetButton {
                objectName: "preferencesOpenConfig"
                text: qsTr("Open config file")
                Accessible.description: qsTr("Opens config.toml in your text editor")
                onClicked: {
                    root.problem = ""
                    root.backendRef.openConfigFile()
                }
            }

            SheetButton {
                objectName: "preferencesCloseButton"
                text: qsTr("Close")
                onClicked: root.closeRequested()
            }
        }
    }

    function settingRow(rows: Repeater, i: int): var {
        return rows.itemAt(i)
    }

    // The marked section's first setting that can be changed.
    function focusFirstSetting(reason: int): bool {
        const section = sectionRepeater.itemAt(sectionIndex) as SectionColumn
        for (let i = 0; section && i < section.rows.count; ++i) {
            const row = root.settingRow(section.rows, i)
            if (row && !row.locked) {
                row.focusControl(reason)
                return true
            }
        }
        return false
    }
}

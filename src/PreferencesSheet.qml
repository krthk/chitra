// Preferences (F0.4, owner decision Q31): the content of an in-window sheet, loaded by
// Main.qml on first open, so it costs nothing until then. One control per setting in
// config::schema() (backend.settings), grouped into sections; each change saves to
// config.toml at once. A setting away from its default, and a section with one, offer a
// reset, which removes the lines from config.toml (#279). Labels live here because qsTr
// needs literal strings.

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

    signal closeRequested()

    readonly property color fg: themeObj ? themeObj.foreground : "white"
    readonly property color muted: themeObj ? (themeObj.colors.muted || themeObj.foreground) : "gray"
    readonly property color line: themeObj ? themeObj.colors.selection : "#333"
    readonly property color accent: themeObj ? themeObj.accent : "#4DA3FF"
    readonly property int cornerRadius: themeObj ? themeObj.radius : 8

    // How each setting is shown. A setting the schema gains needs an entry here; a test
    // checks every one has its control.
    readonly property var presentation: {
        const _lang = root.languageKey
        return {
            "cache.limit_gb": {
                section: "storage",
                title: qsTr("Cache limit"),
                help: qsTr("Photos, videos and thumbnails kept on this computer. When the cache is full, the ones unused for longest are removed; iCloud keeps every original."),
                autoHint: qsTr("Auto keeps it to a tenth of the disk, less when the disk is nearly full."),
                unit: qsTr("GB"),
                from: 1,
                to: 1000,
                // Turning Auto off starts from the limit in force, so the click evicts nothing.
                startValue: () => Math.max(1, Math.round(root.backendRef ? root.backendRef.cacheLimitInForceGb : 1))
            },
            "cache.prepare_previews": {
                section: "storage",
                title: qsTr("Prepare previews in the background"),
                help: qsTr("Downloads small previews of photos not on this computer yet, so they show sooner.")
            },
            "icloud.writes": {
                section: "icloud",
                title: qsTr("Allow changes to iCloud"),
                help: qsTr("Favorite photos, move them to Recently Deleted and add new ones.")
            },
            "viewer.videos_start_muted": {
                section: "viewer",
                title: qsTr("Start videos muted"),
                help: qsTr("Videos and Live Photos open without sound. If you mute or unmute in the viewer, that choice lasts until you quit.")
            },
            "grid.default_view": {
                section: "view",
                title: qsTr("Grid view at startup"),
                help: qsTr("The view Chitra opens in. Keys 1-4 switch views afterwards without changing this."),
                choiceLabels: {
                    "years": qsTr("Years"),
                    "months": qsTr("Months"),
                    "days": qsTr("Days"),
                    "all": qsTr("All Photos")
                }
            },
            "search.index": {
                section: "search",
                title: qsTr("Getting search ready"),
                help: qsTr("So that you can find photos by what is in them, Chitra looks at each one once, on this computer. Nothing leaves it. Automatic does that by itself while Chitra is open. First it downloads the software, about %1, and with an NVIDIA graphics card up to %2 more. Then it downloads photos from iCloud that aren’t here: small copies to find faces in, about %3 each, and larger ones to read text in, a few MB each.")
                    .arg(sized(1.2e9)).arg(sized(2.4e9)).arg(sized(1e5)), // indexworker.h has the sizes
                choiceLabels: {
                    "auto": qsTr("Automatic"),
                    "local": qsTr("Automatic, without downloading photos"),
                    "manual": qsTr("Only when I start it")
                }
            },
            "slideshow.interval_s": {
                section: "slideshow",
                title: qsTr("Time per photo"),
                help: qsTr("How long each photo stays on screen in a slideshow (Shift+S)."),
                unit: qsTr("seconds")
            },
            "drag.format": {
                section: "sharing",
                title: qsTr("File handed over when dragging a photo out"),
                help: qsTr("Automatic gives other apps the original when browsers and chat apps accept it (JPEG, PNG, GIF, WebP), else iCloud's JPEG version. JPEG always hands over iCloud's JPEG version, with your edits; on rare occasions iCloud supplies a HEIC instead, which keeps its own name. Original always hands over the original file, without edits. Videos are always handed over as they are."),
                choiceLabels: {
                    "auto": qsTr("Automatic"),
                    "jpeg": qsTr("JPEG"),
                    "original": qsTr("Original")
                }
            }
        }
    }
    function sized(bytes: real): string {
        return Qt.locale().formattedDataSize(bytes, bytes < 1e9 ? 0 : 1, Locale.DataSizeSIFormat)
    }
    readonly property var sections: {
        const _lang = root.languageKey
        return [
            { id: "storage", title: qsTr("Storage") },
            { id: "icloud", title: qsTr("iCloud") },
            { id: "sharing", title: qsTr("Sharing") },
            { id: "viewer", title: qsTr("Viewer") },
            { id: "view", title: qsTr("View") },
            { id: "search", title: qsTr("Search") },
            { id: "slideshow", title: qsTr("Slideshow") }
        ]
    }
    property int sectionIndex: 0
    readonly property string currentSection: sections[sectionIndex].id

    // The schema's ids never change while the app runs, so the rows are made once and keep
    // their focus when a value changes; values come from `current`.
    property var schemaIds: []
    readonly property var current: {
        const map = {}
        for (const setting of (backendRef ? backendRef.settings : []))
            map[setting.id] = setting
        return map
    }
    onBackendRefChanged: schemaIds = (backendRef ? backendRef.settings : []).map(setting => setting.id)

    // Whether a setting is at its default. Without a default (Auto), unset or not a positive
    // number is Auto.
    function atDefault(setting: var): bool {
        if (setting.defaultValue === undefined)
            return !(setting.value > 0)
        return setting.value === setting.defaultValue
    }
    // Settings of the shown section that a reset can change: not set by the environment.
    readonly property var sectionResettable: schemaIds.filter(id => {
        const setting = current[id]
        return (presentation[id] || {}).section === currentSection && !!setting && !setting.lockedBy
    })
    readonly property bool sectionAtDefault: sectionResettable.every(id => atDefault(current[id]))

    function resetSection() {
        const ids = root.sectionResettable
        root.focusFirstSetting() // the button goes once nothing is left to reset
        for (const id of ids)
            root.backendRef.setSetting(id, null) // also removes lines that hold the default
    }

    // Why "Open config file" failed, until it is tried again or the sheet closes.
    property string openError: ""
    onVisibleChanged: if (!visible) openError = ""
    Connections {
        target: root.backendRef
        // One that comes back after the sheet closed belongs to no attempt shown any more.
        function onConfigFileOpenFailed(message: string) { if (root.visible) root.openError = message }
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
                keyNavigationEnabled: true
                interactive: false
                spacing: 2
                focus: true
                activeFocusOnTab: true
                Accessible.role: Accessible.PageTabList
                Accessible.name: qsTr("Sections")
                onCurrentIndexChanged: root.sectionIndex = currentIndex
                Keys.onRightPressed: event => { if (root.rightToLeft) event.accepted = false; else root.focusFirstSetting() }
                Keys.onLeftPressed: event => { if (!root.rightToLeft) event.accepted = false; else root.focusFirstSetting() }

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
                    Accessible.role: Accessible.PageTab
                    Accessible.name: modelData.title
                    Accessible.selected: isCurrent
                    Accessible.onPressAction: select()

                    function select() {
                        root.sectionIndex = sectionRow.index
                        sectionList.forceActiveFocus()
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
                Layout.fillWidth: true
                Layout.fillHeight: true
                contentWidth: width
                contentHeight: settingsCol.implicitHeight
                clip: true
                boundsBehavior: Flickable.StopAtBounds

                WheelScroller {
                    objectName: "preferencesWheelScroller"
                    flickable: settingsScroll
                }

                ColumnLayout {
                    id: settingsCol
                    width: settingsScroll.width
                    spacing: 18

                    RowLayout {
                        Layout.fillWidth: true
                        Layout.minimumHeight: 26 // the button's: it comes and goes
                        spacing: 10

                        Label {
                            Layout.fillWidth: true
                            text: root.sections[root.sectionIndex].title
                            font.pixelSize: 16
                            font.bold: true
                            color: root.fg
                        }
                        SheetButton {
                            objectName: "preferencesResetSection"
                            visible: !root.sectionAtDefault
                            implicitHeight: 26
                            font.pixelSize: 12
                            text: qsTr("Reset all")
                            Accessible.name: qsTr("Reset all %1 settings to their defaults").arg(root.sections[root.sectionIndex].title)
                            onClicked: root.resetSection()
                        }
                    }

                    Repeater {
                        id: settingRows
                        model: root.schemaIds

                        delegate: ColumnLayout {
                            id: row
                            required property string modelData
                            readonly property var shown: root.presentation[modelData] || ({ section: "", title: modelData, help: "" })
                            readonly property var setting: root.current[modelData] || ({})
                            readonly property bool locked: !!setting.lockedBy
                            // Unset, or not a positive number (limit_gb = 0), means Auto.
                            readonly property bool isAuto: setting.type === "number" && setting.defaultValue === undefined
                                                           && !(setting.value > 0)
                            objectName: "setting_" + modelData
                            visible: shown.section === root.currentSection
                            Layout.fillWidth: true
                            spacing: 6

                            function focusControl() {
                                if (row.setting.type === "bool")
                                    boolToggle.forceActiveFocus()
                                else if (row.setting.type === "choice")
                                    choiceRow.focusCurrent()
                                else if (autoToggle.visible)
                                    autoToggle.forceActiveFocus()
                                else
                                    numberBox.forceActiveFocus()
                            }

                            RowLayout {
                                Layout.fillWidth: true
                                Layout.minimumHeight: 26 // as above
                                spacing: 10

                                Label {
                                    Layout.fillWidth: true
                                    text: row.shown.title
                                    color: root.fg
                                    font.pixelSize: 13
                                    wrapMode: Text.Wrap
                                    textFormat: Text.PlainText
                                }

                                // Between the title and the control, so the control never moves.
                                SheetButton {
                                    objectName: "settingReset_" + row.modelData
                                    visible: !row.locked && row.setting.id !== undefined && !root.atDefault(row.setting)
                                    implicitHeight: 26
                                    font.pixelSize: 12
                                    text: qsTr("Reset")
                                    Accessible.name: qsTr("Reset %1 to its default").arg(row.shown.title)
                                    onClicked: {
                                        // This button goes with the reset: the focus moves to the control, which
                                        // for a choice is the option the reset will choose.
                                        if (row.setting.type === "choice")
                                            choiceRow.focusValue(row.setting.defaultValue)
                                        else
                                            row.focusControl()
                                        root.backendRef.setSetting(row.modelData, null)
                                    }
                                }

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
                                Layout.fillWidth: true
                                spacing: 8
                                Accessible.role: Accessible.Grouping
                                Accessible.name: row.shown.title

                                // The option holding value, or the first.
                                function focusValue(value: var) {
                                    for (let i = 0; i < choiceOptions.count; ++i) {
                                        if ((row.setting.choices || [])[i] === value) {
                                            choiceOptions.itemAt(i).forceActiveFocus()
                                            return
                                        }
                                    }
                                    choiceOptions.itemAt(0).forceActiveFocus()
                                }
                                function focusCurrent() { focusValue(row.setting.value) }
                                function step(from: int, delta: int) {
                                    const next = from + delta
                                    if (next < 0 || next >= choiceOptions.count)
                                        return
                                    const item = choiceOptions.itemAt(next)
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
                                        enabled: !row.locked
                                        onClicked: root.backendRef.setSetting(row.modelData, modelData)
                                        Keys.onLeftPressed: choiceRow.step(index, root.rightToLeft ? 1 : -1)
                                        Keys.onRightPressed: choiceRow.step(index, root.rightToLeft ? -1 : 1)
                                    }
                                }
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
                                objectName: "settingLockedNote_" + row.modelData
                                visible: row.locked
                                text: qsTr("Set by %1 in the environment, so it can't be changed here.").arg(row.setting.lockedBy || "")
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
                text: root.openError !== "" ? root.openError : qsTr("Saved to config.toml as you change them.")
                color: root.openError !== "" && root.themeObj ? (root.themeObj.colors.red || root.fg) : root.muted
            }

            // Creates the file with every setting commented out when there is none (Q34).
            SheetButton {
                objectName: "preferencesOpenConfig"
                text: qsTr("Open config file")
                Accessible.description: qsTr("Opens config.toml in your text editor")
                onClicked: {
                    root.openError = ""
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

    function settingRow(i: int): var {
        return settingRows.itemAt(i)
    }

    function focusFirstSetting() {
        for (let i = 0; i < settingRows.count; ++i) {
            const item = root.settingRow(i)
            if (item && item.visible) {
                item.focusControl()
                return
            }
        }
    }
}

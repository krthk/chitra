// Preferences (F0.4, owner decision Q31): the content of an in-window sheet, loaded by
// Main.qml on first open, so it costs nothing until then. One control per setting in
// config::schema() (backend.settings), grouped into sections; each change saves to
// config.toml at once. Labels live here because qsTr needs literal strings.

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
                help: qsTr("Favorite photos, move them to Recently Deleted and add new ones. Off by default.")
            }
        }
    }
    readonly property var sections: {
        const _lang = root.languageKey
        return [
            { id: "storage", title: qsTr("Storage") },
            { id: "icloud", title: qsTr("iCloud") }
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

                    Label {
                        text: root.sections[root.sectionIndex].title
                        font.pixelSize: 16
                        font.bold: true
                        color: root.fg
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
                                else if (autoToggle.visible)
                                    autoToggle.forceActiveFocus()
                                else
                                    numberBox.forceActiveFocus()
                            }

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 10

                                Label {
                                    Layout.fillWidth: true
                                    text: row.shown.title
                                    color: root.fg
                                    font.pixelSize: 13
                                    wrapMode: Text.Wrap
                                    textFormat: Text.PlainText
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
                                    to: row.shown.to !== undefined ? row.shown.to : 100000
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
                text: qsTr("Saved to config.toml as you change them.")
            }

            // Drawn like Main.qml's SecondaryButton (Diagnostics' Close).
            AbstractButton {
                id: closeButton
                objectName: "preferencesCloseButton"
                text: qsTr("Close")
                focusPolicy: Qt.StrongFocus
                implicitHeight: 34
                implicitWidth: closeLabel.implicitWidth + 24
                Accessible.role: Accessible.Button
                Accessible.name: text
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                onClicked: root.closeRequested()
                background: Rectangle {
                    radius: Math.min(6, root.cornerRadius)
                    color: closeButton.down ? root.line : "transparent"
                    border.width: 1
                    border.color: closeButton.activeFocus ? root.accent : closeButton.hovered ? root.muted : root.line
                }
                contentItem: Label {
                    id: closeLabel
                    text: closeButton.text
                    color: root.fg
                    textFormat: Text.PlainText
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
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

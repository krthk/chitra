// Add to Album (#573): the content of a small in-window dialog, loaded by Main.qml while it is
// open. It first asks for an album. Choosing one of the user's own adds the photos. The other steps
// name a new album, which is only made with Create, and confirm a Shared Album, which only Post
// sends the photos to as other people see them. No album is
// highlighted until the user types or presses an arrow key, so Return right after A adds to none.
// A held Return, or the second click of a double click, chooses nothing here: it belongs to
// what opened the sheet or the step.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: root
    objectName: "albumPickerSheet"

    property var picker: null
    property var backendRef: null
    property string languageKey: "en"
    property bool rightToLeft: false
    property string glyphFont: ""
    property string glyphPlus: ""
    // The second step.
    property bool naming: false
    // The Shared Album that the step to confirm is about; null in the other steps.
    property var postAlbum: null
    readonly property string postTitle: postAlbum ? postAlbum.title : ""
    signal cancelled()

    readonly property color muted: theme.colors.muted || theme.foreground
    property int visibleRows: 8 // of the albums, before the list scrolls
    readonly property int rowHeight: 38
    readonly property int headingHeight: 28

    readonly property var albums: picker ? picker.albums : []
    readonly property string typed: filter.text.trim()
    readonly property var matches: {
        const wanted = typed.toLocaleLowerCase()
        return wanted === "" ? albums : albums.filter(a => a.title.toLocaleLowerCase().includes(wanted))
    }
    readonly property int firstShared: matches.findIndex(a => a.shared) // they come last
    // What Return chooses: a row of the list, or after the last one New Album; -1 is nothing yet.
    property int highlight: -1
    readonly property bool newHighlighted: matches.length === 0 || highlight >= matches.length
    readonly property string blocked: {
        const _lang = root.languageKey
        return picker ? picker.blocked : ""
    }

    readonly property string postBlocked: {
        const _lang = root.languageKey
        return picker ? picker.postBlocked : ""
    }

    // Once the dialog is open. Photos dropped on a Shared Album start at the step to confirm.
    function start() {
        const dropped = picker.dropPost === "" ? -1 : albums.findIndex(a => a.shared && a.albumId === picker.dropPost)
        if (dropped >= 0)
            confirmPost(albums[dropped])
        else if (picker.count > 0)
            filter.forceActiveFocus(Qt.TabFocusReason)
        else
            nameAlbum("")
    }
    function confirmPost(album: var) {
        postAlbum = album
        const button = postButton.enabled ? postButton : postCancelButton
        button.forceActiveFocus(Qt.TabFocusReason)
    }
    function nameAlbum(suggested: string) {
        naming = true
        nameField.text = suggested
        nameField.selectAll()
        nameField.forceActiveFocus(Qt.TabFocusReason)
    }
    function choose(index: int) {
        if (index < 0 || index >= matches.length) {
            if (newHighlighted)
                nameAlbum(typed)
        } else if (!matches[index].shared) {
            picker.addTo(matches[index].albumId)
        } else if (blocked === "") {
            confirmPost(matches[index])
        }
    }
    function post() {
        if (postAlbum && postButton.enabled)
            picker.postTo(postAlbum.albumId)
    }
    function moveHighlight(by: int) {
        highlight = Math.max(0, Math.min(matches.length, highlight + by))
        if (!newHighlighted)
            list.positionViewAtIndex(highlight, ListView.Contain)
        filter.Accessible.announce(newHighlighted ? newRow.label : matches[highlight].title, Accessible.Polite)
    }
    function create() {
        if (createButton.enabled)
            picker.create(nameField.text)
    }
    function isReturn(event: var): bool {
        return event.key === Qt.Key_Return || event.key === Qt.Key_Enter
    }

    implicitHeight: postAlbum ? postStep.implicitHeight : naming ? nameStep.implicitHeight : pickStep.implicitHeight
    LayoutMirroring.enabled: rightToLeft
    LayoutMirroring.childrenInherit: true

    component Line: Label {
        Layout.fillWidth: true
        Layout.minimumHeight: implicitHeight // the albums give way, not the text
        wrapMode: Text.Wrap
        font.pixelSize: 13
        color: root.muted
        textFormat: Text.PlainText
    }
    component CancelButton: SecondaryButton {
        text: qsTr("Cancel")
        focusPolicy: Qt.StrongFocus
        Keys.onReturnPressed: event => { if (!event.isAutoRepeat) clicked() }
        Keys.onEnterPressed: event => { if (!event.isAutoRepeat) clicked() }
        onClicked: root.cancelled()
    }
    component RowBackground: Rectangle {
        property bool lit: false
        property bool hovered: false
        anchors.fill: parent
        radius: Math.min(4, theme.radius)
        color: lit ? theme.colors.selection : "transparent"
        border.width: hovered ? 1 : 0
        border.color: theme.colors.selection
    }

    ColumnLayout {
        id: pickStep
        anchors.fill: parent
        visible: !root.naming && !root.postAlbum
        spacing: 10

        TextField {
            id: filter
            objectName: "albumPickerFilter"
            Layout.fillWidth: true
            placeholderText: qsTr("Search albums")
            maximumLength: 255
            selectByMouse: true
            Accessible.name: qsTr("Search albums")
            onTextChanged: {
                root.highlight = text.trim() === "" ? -1 : 0
                list.positionViewAtBeginning()
            }
            Keys.onPressed: event => {
                if (event.key === Qt.Key_Down || event.key === Qt.Key_Up) {
                    root.moveHighlight(event.key === Qt.Key_Down ? 1 : -1)
                    event.accepted = true
                } else if (root.isReturn(event)) {
                    if (!event.isAutoRepeat)
                        root.choose(root.highlight)
                    event.accepted = true
                }
            }
        }

        ListView {
            id: list
            objectName: "albumPickerList"
            visible: root.albums.length > 0
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: Math.min(root.rowHeight, Layout.preferredHeight)
            // As high as every album needs, so that filtering doesn't move the dialog.
            // Half a row more shows that there are albums below the heading of the Shared Albums.
            readonly property bool grouped: root.albums.some(a => a.shared)
            Layout.preferredHeight: root.rowHeight * Math.min(root.albums.length, root.visibleRows + (grouped ? 0.5 : 0))
                                    + (grouped ? root.headingHeight : 0)
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            model: root.matches
            enabled: root.blocked === ""
            opacity: enabled ? 1 : 0.5
            Accessible.role: Accessible.List
            Accessible.name: qsTr("Albums")
            WheelScroller { flickable: list }
            ScrollBar.vertical: ScrollBar { policy: list.contentHeight > list.height ? ScrollBar.AsNeeded : ScrollBar.AlwaysOff }

            delegate: Item {
                id: entry
                required property var modelData
                required property int index
                readonly property bool headed: index === root.firstShared
                width: list.width
                height: root.rowHeight + (headed ? root.headingHeight : 0)

                Label {
                    objectName: "albumPickerSharedHeading"
                    visible: entry.headed
                    anchors { top: parent.top; left: parent.left; right: parent.right; leftMargin: 8; rightMargin: 14 }
                    height: root.headingHeight
                    verticalAlignment: Text.AlignVCenter
                    textFormat: Text.PlainText
                    text: qsTr("Shared Albums")
                    font.pixelSize: 12
                    font.bold: true
                    color: root.muted
                    elide: Text.ElideRight
                }
                Item {
                    id: row
                    property int coverRetry: 0
                    objectName: "albumPickerRow_" + entry.index
                    anchors.bottom: parent.bottom
                    width: parent.width
                    height: root.rowHeight
                    Accessible.role: Accessible.ListItem
                    Accessible.name: entry.modelData.title
                    Accessible.description: entry.modelData.shared ? qsTr("Shared Albums") : ""
                    Accessible.selected: root.highlight === entry.index
                    Accessible.onPressAction: root.choose(entry.index)

                    RowBackground {
                        lit: root.highlight === entry.index
                        hovered: rowMouse.containsMouse
                    }
                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 8
                        anchors.rightMargin: 14 // clear of the scroll bar
                        spacing: 10
                        Rectangle {
                            Layout.preferredWidth: 28
                            Layout.preferredHeight: 28
                            color: theme.colors.lighter_background || theme.colors.selection
                            Image {
                                id: cover
                                objectName: "albumPickerCover"
                                anchors.fill: parent
                                asynchronous: true
                                cache: false
                                fillMode: Image.PreserveAspectCrop
                                source: entry.modelData.coverUrl
                                        ? entry.modelData.coverUrl + (row.coverRetry > 0 ? "?v=" + row.coverRetry : "") : ""
                                sourceSize: Qt.size(Math.ceil(28 * Screen.devicePixelRatio), Math.ceil(28 * Screen.devicePixelRatio))
                            }
                        }
                        Label {
                            objectName: "albumPickerRowTitle"
                            Layout.fillWidth: true
                            textFormat: Text.PlainText
                            text: entry.modelData.title
                            font.pixelSize: 13
                            color: theme.foreground
                            maximumLineCount: 1
                            elide: Text.ElideRight
                        }
                        Label {
                            text: {
                                const _lang = root.languageKey
                                return Number(entry.modelData.itemCount).toLocaleString(Qt.locale(), 'f', 0)
                            }
                            font.pixelSize: 11
                            color: root.muted
                        }
                    }
                    MouseArea {
                        id: rowMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        onClicked: root.choose(entry.index)
                        // The sheet can come up under the second click of a double click on what
                        // opened it (a menu's Add to album…): that click chooses no album.
                        onDoubleClicked: {}
                    }
                    // A cover that wasn't cached is downloaded on its own: draw it when it comes.
                    Connections {
                        target: root.backendRef
                        enabled: Boolean(entry.modelData.coverKey)
                        function onAssetThumbReady(key) {
                            if (key === entry.modelData.coverKey)
                                row.coverRetry += 1
                        }
                    }
                }
            }
        }

        Item {
            id: newRow
            objectName: "albumPickerNewRow"
            readonly property string label: {
                const _lang = root.languageKey
                return root.typed === "" ? qsTr("New Album…") : qsTr("New Album “%1”…").arg(root.typed)
            }
            Layout.fillWidth: true
            Layout.minimumHeight: root.rowHeight
            Layout.preferredHeight: root.rowHeight
            activeFocusOnTab: true
            Accessible.role: Accessible.Button
            Accessible.name: label
            Accessible.onPressAction: root.nameAlbum(root.typed)
            Keys.onPressed: event => {
                if (root.isReturn(event) || event.key === Qt.Key_Space) {
                    if (!event.isAutoRepeat)
                        root.nameAlbum(root.typed)
                    event.accepted = true
                }
            }

            RowBackground {
                lit: root.newHighlighted
                hovered: newMouse.containsMouse || newRow.activeFocus
                border.color: newRow.activeFocus ? theme.accent : theme.colors.selection
            }
            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 8
                anchors.rightMargin: 14
                spacing: 10
                Text {
                    Layout.preferredWidth: 28
                    text: root.glyphPlus
                    font.family: root.glyphFont
                    font.pixelSize: 14
                    color: theme.accent
                    horizontalAlignment: Text.AlignHCenter
                    Accessible.ignored: true
                }
                Label {
                    objectName: "albumPickerNewLabel"
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    text: newRow.label
                    font.pixelSize: 13
                    color: theme.foreground
                    maximumLineCount: 1
                    elide: Text.ElideRight
                }
            }
            MouseArea {
                id: newMouse
                anchors.fill: parent
                hoverEnabled: true
                onClicked: root.nameAlbum(root.typed)
            }
        }

        Line {
            objectName: "albumPickerLeftOut"
            visible: root.picker !== null && root.picker.leftOut > 0
            text: qsTr("%Ln photos can’t be added to albums and are left out.", "", root.picker ? root.picker.leftOut : 0)
        }
        Line {
            objectName: "albumPickerBlocked"
            visible: text !== ""
            text: root.blocked
        }
        RowLayout {
            Layout.fillWidth: true
            Item { Layout.fillWidth: true }
            CancelButton { objectName: "albumPickerCancelButton" }
        }
    }

    ColumnLayout {
        id: nameStep
        anchors.fill: parent
        visible: root.naming
        spacing: 10

        TextField {
            id: nameField
            objectName: "albumPickerName"
            Layout.fillWidth: true
            placeholderText: qsTr("Album name")
            maximumLength: 255
            selectByMouse: true
            Accessible.name: qsTr("Album name")
            Keys.onPressed: event => {
                if (root.isReturn(event)) {
                    if (!event.isAutoRepeat)
                        root.create()
                    event.accepted = true
                }
            }
        }
        Line {
            objectName: "albumPickerCount"
            visible: root.picker !== null && root.picker.count > 0
            text: qsTr("%Ln photos will be added to it.", "", root.picker ? root.picker.count : 0)
        }
        Line {
            visible: root.picker !== null && root.picker.leftOut > 0
            text: qsTr("%Ln photos can’t be added to albums and are left out.", "", root.picker ? root.picker.leftOut : 0)
        }
        Line {
            visible: text !== ""
            text: root.blocked
        }
        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: 4
            spacing: 10
            Item { Layout.fillWidth: true }
            CancelButton { objectName: "albumPickerNameCancelButton" }
            PrimaryButton {
                id: createButton
                objectName: "albumPickerCreateButton"
                text: qsTr("Create")
                enabled: root.blocked === "" && root.picker !== null && root.picker.titleOk(nameField.text)
                opacity: enabled ? 1 : 0.5
                focusPolicy: Qt.StrongFocus
                Keys.onReturnPressed: event => { if (!event.isAutoRepeat) root.create() }
                Keys.onEnterPressed: event => { if (!event.isAutoRepeat) root.create() }
                onClicked: root.create()
                onDoubleClicked: {} // it can come up under a click on New Album
            }
        }
    }

    // Posting to a Shared Album.
    ColumnLayout {
        id: postStep
        anchors.fill: parent
        visible: root.postAlbum !== null
        spacing: 10

        Line {
            id: audience
            objectName: "albumPickerPostAudience"
            color: theme.foreground
            text: qsTr("Everyone in this album will see them.")
        }
        Line {
            id: location
            objectName: "albumPickerPostLocation"
            color: theme.foreground
            text: qsTr("The location saved in a photo is shared with it.")
        }
        Line {
            objectName: "albumPickerPostLeftOut"
            visible: root.picker !== null && root.picker.leftOut > 0
            text: qsTr("%Ln photos can’t be added to albums and are left out.", "", root.picker ? root.picker.leftOut : 0)
        }
        Line {
            objectName: "albumPickerPostBlocked"
            visible: text !== ""
            text: root.postBlocked
        }
        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: 4
            spacing: 10
            Item { Layout.fillWidth: true }
            CancelButton {
                id: postCancelButton
                objectName: "albumPickerPostCancelButton"
            }
            PrimaryButton {
                id: postButton
                objectName: "albumPickerPostButton"
                text: qsTr("Post")
                enabled: root.postBlocked === ""
                opacity: enabled ? 1 : 0.5
                focusPolicy: Qt.StrongFocus
                Accessible.description: audience.text + "\n" + location.text
                Keys.onReturnPressed: event => { if (!event.isAutoRepeat) root.post() }
                Keys.onEnterPressed: event => { if (!event.isAutoRepeat) root.post() }
                onClicked: root.post()
                onDoubleClicked: {} // it can come up under a click on an album
            }
        }
    }
}

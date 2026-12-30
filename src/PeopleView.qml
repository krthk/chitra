// People (#466): everyone named in iCloud Photos with the picture iCloud keeps of their face.
// Loaded by Main.qml while People, or a person opened from it, is on screen.

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: root
    objectName: "peopleView"

    property var people: null // PeopleController
    property var themeObj: null
    property string languageKey: "en"
    property var backendRef: null
    property real surfaceScale: 1.0
    property bool inert: false // a search runs: the faces take no clicks and no keys, but scroll
    signal indexRequested()
    signal personOpened(string personId, string name)

    readonly property color fg: themeObj ? themeObj.foreground : "white"
    readonly property color muted: themeObj ? (themeObj.colors.muted || themeObj.foreground) : "gray"
    readonly property int faceSize: Math.round(104 + (surfaceScale - 1.0) * 137)
    readonly property int minCellWidth: Math.round(150 + (surfaceScale - 1.0) * 155)
    readonly property int maxFaceDecodePx: Math.ceil(152 * Math.max(1.0, Screen.devicePixelRatio || 1.0))
    readonly property string problem: people ? people.problem : ""
    // Why there are no numbers, or that they aren't about all photos yet.
    readonly property bool needsIndex: ["no-index", "other-version", "no-faces", "no-runtime"].includes(problem)
    // As in SearchState.
    readonly property string autoState: !backendRef || backendRef.autoIndex.state === "off" ? "" : backendRef.autoIndex.state
    readonly property bool counted: Boolean(people) && problem === "" && people.lookedAt >= people.lookedAtOf
    // The run's own count says it all: this view's is of photos without videos, and beside it the two don't add up.
    readonly property bool showsProgress: action.running && (needsIndex || (problem === "" && !counted))
    readonly property string note: {
        const _lang = root.languageKey
        if (root.showsProgress)
            return ""
        if (root.needsIndex && action.why !== "")
            return action.why
        switch (root.problem) {
        case "": break
        case "no-index":
        case "no-faces": return qsTr("Your photos haven’t been indexed for faces yet")
        case "other-version": return qsTr("Your photos need indexing again after an update")
        case "no-uv": return qsTr("Install uv to search photos")
        case "no-runtime": return qsTr("Search needs to be set up again")
        case "sample-library": return ""
        default: return qsTr("Couldn’t count each person’s photos")
        }
        if (!root.people || root.counted)
            return ""
        if (action.why !== "") // it doesn't go on
            return qsTr("Indexed %1 of %2 photos for faces.").arg(root.number(root.people.lookedAt)).arg(root.number(root.people.lookedAtOf)) + " " + action.why
        return qsTr("Indexed %1 of %2 photos for faces so far").arg(root.number(root.people.lookedAt))
                                                             .arg(root.number(root.people.lookedAtOf))
    }

    function number(n) {
        return n.toLocaleString(Qt.locale(), 'f', 0)
    }
    function takeFocus() {
        grid.forceActiveFocus(Qt.OtherFocusReason)
    }
    function open(index) {
        if (inert || index < 0 || index >= grid.count)
            return
        moveTo(index)
        const person = grid.model[index]
        root.personOpened(person.id, person.name)
    }
    function moveTo(index) {
        if (inert || grid.count === 0)
            return
        grid.currentIndex = Math.max(0, Math.min(grid.count - 1, index))
        wheel.stop()
        grid.positionViewAtIndex(grid.currentIndex, GridView.Contain)
        people.focused = grid.model[grid.currentIndex].id
    }
    // Shows the list as it is now, at the place and the person the user was at.
    function showPeople() {
        const list = people ? people.people : []
        grid.placing = true
        grid.model = list
        grid.currentIndex = list.length > 0 ? Math.max(0, list.findIndex(p => p.id === people.focused)) : -1
        grid.forceLayout()
        restoreScroll()
    }
    function restoreScroll() {
        grid.placing = true
        grid.contentY = Math.max(0, Math.min(people ? people.scroll : 0, grid.contentHeight - grid.height))
        grid.placing = false
    }

    onPeopleChanged: showPeople()
    Connections {
        target: root.people
        function onPeopleChanged() { root.showPeople() }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        GridLayout {
            id: noteBanner
            readonly property bool stacked: root.width < 580 && command.visible && action.visible
            visible: (root.note !== "" || root.showsProgress) && grid.count > 0
            columns: stacked ? 3 : 4
            columnSpacing: 12
            rowSpacing: 6
            Layout.fillWidth: true
            Layout.leftMargin: 16
            Layout.rightMargin: 16
            Layout.topMargin: 4
            Layout.bottomMargin: 4

            Label {
                objectName: "peopleNote"
                visible: root.note !== ""
                Layout.columnSpan: noteBanner.stacked ? 3 : 1
                Layout.fillWidth: true
                Layout.maximumWidth: noteBanner.stacked ? Number.POSITIVE_INFINITY : implicitWidth + 1
                Layout.minimumWidth: 60
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
                text: root.note
                font.pixelSize: 13
                color: root.muted
            }
            CommandBox {
                id: command
                visible: root.needsIndex && root.autoState === "" && !action.running
                namePrefix: "people"
                themeObj: root.themeObj
            }
            IndexAction {
                id: action
                visible: possible && (root.needsIndex || root.problem === "")
                namePrefix: "people"
                backendRef: root.backendRef
                themeObj: root.themeObj
                languageKey: root.languageKey
                setup: root.problem !== "" && root.problem !== "no-faces"
                needed: root.needsIndex
                onRequested: root.indexRequested()
            }
            Item { Layout.fillWidth: true }
        }

        GridView {
            id: grid
            objectName: "peopleGrid"
            property bool placing: false
            readonly property int columns: Math.max(1, Math.floor(width / root.minCellWidth))
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.leftMargin: 12
            Layout.rightMargin: 12
            activeFocusOnTab: true
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            cellWidth: Math.floor(width / columns)
            cellHeight: Math.round(root.faceSize + 72 + (root.surfaceScale - 1.0) * 24)
            // moveTo() scrolls; a list that changes must not.
            highlightFollowsCurrentItem: false
            keyNavigationEnabled: false
            ScrollBar.vertical: ScrollBar {}

            Accessible.role: Accessible.List
            Accessible.name: qsTr("People")

            // The line above the grid takes its height from it, after the list was placed.
            onHeightChanged: if (root.visible) root.restoreScroll()
            onContentYChanged: if (!placing && root.visible && root.people) root.people.scroll = contentY
            // A narrower window has more rows: the person stays in view.
            onColumnsChanged: if (currentIndex >= 0) Qt.callLater(() => positionViewAtIndex(currentIndex, GridView.Contain))

            Keys.onPressed: event => {
                if (event.modifiers & ~(Qt.KeypadModifier | Qt.ShiftModifier))
                    return
                const forward = effectiveLayoutDirection === Qt.RightToLeft ? -1 : 1
                const page = Math.max(1, Math.floor(height / cellHeight)) * columns
                const last = count - 1
                let to = currentIndex
                switch (event.key) {
                case Qt.Key_Left: to -= forward; break
                case Qt.Key_Right: to += forward; break
                case Qt.Key_Up: to = to >= columns ? to - columns : to; break
                // From above a gap in the last row, to its last person.
                case Qt.Key_Down: to = Math.floor(to / columns) < Math.floor(last / columns) ? Math.min(last, to + columns) : to; break
                case Qt.Key_PageUp: to = to >= page ? to - page : to % columns; break
                case Qt.Key_PageDown: to = Math.min(last, to + page); break
                case Qt.Key_Home: to = 0; break
                case Qt.Key_End: to = last; break
                case Qt.Key_Return:
                case Qt.Key_Enter:
                    if (!event.isAutoRepeat)
                        root.open(currentIndex)
                    event.accepted = true
                    return
                default: return
                }
                root.moveTo(to)
                event.accepted = true
            }

            WheelScroller {
                id: wheel
                flickable: grid
            }

            delegate: Item {
                id: cell
                required property var modelData
                required property int index
                readonly property bool isCurrent: GridView.isCurrentItem && grid.activeFocus
                readonly property string countText: {
                    const _lang = root.languageKey
                    return modelData.photos < 0 ? "" : qsTr("%Ln photos", "", modelData.photos)
                }
                objectName: "person_" + modelData.id
                width: grid.cellWidth
                height: grid.cellHeight

                Accessible.role: Accessible.ListItem
                Accessible.name: modelData.name
                Accessible.description: countText
                Accessible.focusable: true
                Accessible.focused: isCurrent
                Accessible.onPressAction: root.open(index)
                onIsCurrentChanged: if (isCurrent) Accessible.announce(modelData.name + " " + countText, Accessible.Polite)

                Rectangle {
                    anchors.fill: parent
                    anchors.margins: 4
                    radius: Math.min(8, root.themeObj ? root.themeObj.radius : 8)
                    color: cell.isCurrent && root.themeObj ? root.themeObj.colors.selection : "transparent"
                    border.width: cell.isCurrent ? 2 : 0
                    border.color: root.themeObj ? root.themeObj.accent : "white"
                }

                Rectangle {
                    id: face
                    objectName: "face"
                    anchors.horizontalCenter: parent.horizontalCenter
                    y: Math.round(14 * root.surfaceScale)
                    width: root.faceSize
                    height: width
                    radius: width / 2
                    color: picture.status === Image.Ready ? "transparent"
                         : root.themeObj ? (root.themeObj.colors.lighter_background || root.themeObj.colors.selection) : "#333"

                    // No picture here: the initial. Not while one is on its way.
                    Text {
                        objectName: "initial"
                        visible: picture.status === Image.Null || picture.status === Image.Error
                        anchors.centerIn: parent
                        textFormat: Text.PlainText
                        text: Array.from(cell.modelData.name)[0].toLocaleUpperCase()
                        font.pixelSize: Math.round(40 * root.surfaceScale)
                        color: root.muted
                    }
                    Image {
                        id: picture
                        objectName: "picture"
                        anchors.fill: parent
                        fillMode: Image.PreserveAspectCrop
                        asynchronous: true
                        source: cell.modelData.face
                        sourceSize: Qt.size(root.maxFaceDecodePx, root.maxFaceDecodePx)
                        opacity: hover.hovered && !cell.isCurrent ? 0.88 : 1
                    }
                }
                Label {
                    id: nameLabel
                    objectName: "name"
                    anchors.top: face.bottom
                    anchors.topMargin: 8
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: parent.width - 20
                    horizontalAlignment: Text.AlignHCenter
                    elide: Text.ElideRight
                    textFormat: Text.PlainText
                    text: cell.modelData.name
                    font.pixelSize: Math.round(14 + (root.surfaceScale - 1.0) * 4)
                    color: root.fg
                }
                Label {
                    objectName: "count"
                    anchors.top: nameLabel.bottom
                    anchors.topMargin: 2
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: parent.width - 20
                    horizontalAlignment: Text.AlignHCenter
                    elide: Text.ElideRight
                    text: cell.countText
                    font.pixelSize: Math.round(12 + (root.surfaceScale - 1.0) * 3)
                    color: cell.isCurrent ? root.fg : root.muted
                }
                HoverHandler { id: hover }
                TapHandler {
                    gesturePolicy: TapHandler.ReleaseWithinBounds
                    onTapped: {
                        root.takeFocus()
                        root.open(cell.index)
                    }
                }
            }
        }
    }

    // The last one named was renamed away, or deleted, while this was open.
    ColumnLayout {
        objectName: "peopleEmpty"
        visible: grid.count === 0
        anchors.centerIn: parent
        width: Math.min(400, parent.width - 48)
        spacing: 14
        Label {
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            text: qsTr("No named people yet")
            font.pixelSize: 20
            font.bold: true
            color: root.fg
        }
        Label {
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            text: qsTr("Name people in Photos on your iPhone or Mac, and they’ll appear here.")
            color: root.muted
        }
    }
}

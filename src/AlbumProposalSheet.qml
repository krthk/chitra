// An album another program proposes (`chitra propose album`, #436): the content of a small
// in-window dialog, loaded by Main.qml when a proposal arrives and dropped when it is answered.
// Every photo that would be added can be seen here; nothing is written before Create. It opens
// with the focus on the photos, not on a button: it can appear while the user is typing.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: root
    objectName: "albumProposalSheet"

    property var proposal: null
    property var backendRef: null
    property var themeObj: null
    property string languageKey: "en"
    property bool rightToLeft: false

    readonly property color fg: themeObj ? themeObj.foreground : "white"
    readonly property color muted: themeObj ? (themeObj.colors.muted || themeObj.foreground) : "gray"
    readonly property color line: themeObj ? themeObj.colors.selection : "#333"
    readonly property color accent: themeObj ? themeObj.accent : "#4DA3FF"
    readonly property int cornerRadius: themeObj ? themeObj.radius : 8

    readonly property var photos: proposal ? proposal.photos : []
    readonly property string blocked: {
        const _lang = root.languageKey
        return proposal ? proposal.blocked : ""
    }

    function focusPhotos() {
        grid.forceActiveFocus(Qt.OtherFocusReason)
    }

    implicitHeight: column.implicitHeight
    LayoutMirroring.enabled: rightToLeft
    LayoutMirroring.childrenInherit: true

    component Line: Label {
        Layout.fillWidth: true
        Layout.minimumHeight: implicitHeight // the photos give way, not the text
        wrapMode: Text.Wrap
        font.pixelSize: 13
        color: root.fg
        textFormat: Text.PlainText
    }

    // Drawn like Main.qml's SecondaryButton and PrimaryButton.
    component SheetButton: AbstractButton {
        id: sheetButton
        property bool primary: false
        focusPolicy: Qt.StrongFocus
        implicitHeight: 34
        implicitWidth: buttonLabel.implicitWidth + 28
        Accessible.role: Accessible.Button
        Accessible.name: text
        Keys.onReturnPressed: clicked()
        Keys.onEnterPressed: clicked()
        background: Rectangle {
            radius: Math.min(6, root.cornerRadius)
            color: sheetButton.primary ? root.accent : (sheetButton.down ? root.line : "transparent")
            opacity: sheetButton.enabled ? (sheetButton.down ? 0.85 : 1) : 0.5
            border.width: sheetButton.primary ? (sheetButton.activeFocus ? 2 : 0) : 1
            border.color: sheetButton.primary ? root.fg
                          : sheetButton.activeFocus ? root.accent : sheetButton.hovered ? root.muted : root.line
        }
        contentItem: Label {
            id: buttonLabel
            text: sheetButton.text
            color: sheetButton.primary ? (root.themeObj ? root.themeObj.accentForeground : "black") : root.fg
            textFormat: Text.PlainText
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
    }

    ColumnLayout {
        id: column
        anchors.fill: parent
        spacing: 10

        Line {
            objectName: "albumProposalTitle"
            text: root.proposal ? root.proposal.title : ""
            font.pixelSize: 15
            font.bold: true
            // No title may push the photos or the buttons out of the dialog.
            maximumLineCount: 4
            elide: Text.ElideRight
        }
        Line {
            id: question
            objectName: "albumProposalText"
            text: qsTr("Another program asks to create this album in iCloud with %Ln items.", "", root.photos.length)
        }

        GridView {
            id: grid
            objectName: "albumProposalPhotos"
            readonly property int columns: Math.max(1, Math.floor(width / 100))
            readonly property int rows: Math.ceil(count / columns)
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: Math.min(cellHeight, 60)
            // Up to three rows, and part of a fourth to show that there is more.
            Layout.preferredHeight: cellHeight * Math.min(rows, 3.4)
            cellWidth: width / columns
            cellHeight: cellWidth
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            activeFocusOnTab: true
            keyNavigationEnabled: true
            model: root.photos
            Accessible.role: Accessible.List
            Accessible.name: question.text
            WheelScroller { flickable: grid }
            ScrollBar.vertical: ScrollBar { policy: grid.contentHeight > grid.height ? ScrollBar.AsNeeded : ScrollBar.AlwaysOff }

            delegate: Item {
                id: tile
                required property var modelData
                required property int index
                property int retry: 0
                objectName: "albumProposalPhoto_" + index
                width: grid.cellWidth
                height: grid.cellHeight
                Accessible.role: Accessible.ListItem
                Accessible.name: modelData.filename || qsTr("Photo")

                Rectangle {
                    anchors.fill: parent
                    anchors.margins: 2
                    color: root.line
                    Image {
                        id: thumb
                        objectName: "albumProposalThumbnail"
                        anchors.fill: parent
                        asynchronous: true
                        cache: false
                        fillMode: Image.PreserveAspectCrop
                        source: "image://chitra/thumb/" + encodeURIComponent(tile.modelData.key)
                                + (tile.retry > 0 ? "?v=" + tile.retry : "")
                        // Qt 6.8+; naming it as a property would keep older Qt from loading the sheet.
                        Component.onCompleted: {
                            if ("retainWhileLoading" in thumb)
                                thumb["retainWhileLoading"] = true
                        }
                        sourceSize: Qt.size(Math.ceil(width * Screen.devicePixelRatio), Math.ceil(height * Screen.devicePixelRatio))
                    }
                }
                Rectangle {
                    anchors.fill: parent
                    visible: grid.activeFocus && tile.GridView.isCurrentItem
                    color: "transparent"
                    border.width: 2
                    border.color: root.accent
                }
                // A thumbnail that wasn't cached is downloaded on its own: draw it when it comes.
                Connections {
                    target: root.backendRef
                    enabled: thumb.status !== Image.Ready
                    function onAssetThumbReady(key) {
                        if (key === tile.modelData.key)
                            tile.retry += 1
                    }
                }
            }
        }

        Line {
            objectName: "albumProposalLeftOut"
            visible: root.proposal !== null && root.proposal.leftOut > 0
            color: root.muted
            text: qsTr("%Ln proposed items can’t be added and are left out.", "", root.proposal ? root.proposal.leftOut : 0)
        }
        Line {
            objectName: "albumProposalBlocked"
            visible: text !== ""
            text: root.blocked
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: 4
            spacing: 10
            Item { Layout.fillWidth: true }
            SheetButton {
                objectName: "albumProposalCancelButton"
                text: qsTr("Cancel")
                onClicked: root.proposal.cancel()
            }
            SheetButton {
                objectName: "albumProposalCreateButton"
                primary: true
                text: qsTr("Create Album")
                enabled: root.blocked === ""
                onClicked: root.proposal.create()
            }
        }
    }
}

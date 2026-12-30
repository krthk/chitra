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

    readonly property var proposal: backend.albumProposal

    readonly property var photos: proposal.photos
    readonly property string blocked: {
        const _lang = translator.language
        return proposal.blocked
    }

    function focusPhotos() {
        grid.forceActiveFocus(Qt.OtherFocusReason)
    }

    implicitHeight: column.implicitHeight

    ColumnLayout {
        id: column
        anchors.fill: parent
        spacing: 10

        SheetText {
            objectName: "albumProposalTitle"
            text: root.proposal.title
            font.pixelSize: 15
            font.bold: true
            // No title may push the photos or the buttons out of the dialog.
            maximumLineCount: 4
            elide: Text.ElideRight
        }
        SheetText {
            id: question
            objectName: "albumProposalText"
            text: qsTr("Another app wants to create this album in iCloud with %Ln items.", "", root.photos.length)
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
                    color: theme.colors.selection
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
                    border.color: theme.accent
                }
                // A thumbnail that wasn't cached is downloaded on its own: draw it when it comes.
                Connections {
                    target: backend
                    enabled: thumb.status !== Image.Ready
                    function onAssetThumbReady(key) {
                        if (key === tile.modelData.key)
                            tile.retry += 1
                    }
                }
            }
        }

        SheetText {
            objectName: "albumProposalLeftOut"
            visible: root.proposal.leftOut > 0
            color: theme.colors.muted
            text: qsTr("%Ln proposed items can’t be added and are left out.", "", root.proposal.leftOut)
        }
        SheetText {
            objectName: "albumProposalBlocked"
            visible: text !== ""
            text: root.blocked
        }

        SheetButtonRow {
            SecondaryButton {
                objectName: "albumProposalCancelButton"
                tall: true
                text: qsTr("Cancel")
                onClicked: root.proposal.cancel()
            }
            PrimaryButton {
                objectName: "albumProposalCreateButton"
                tall: true
                text: qsTr("Create Album")
                enabled: root.blocked === ""
                opacity: enabled ? 1 : 0.5
                onClicked: root.proposal.create()
            }
        }
    }
}

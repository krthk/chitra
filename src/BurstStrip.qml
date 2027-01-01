// The frames of the burst that the viewer's photo is the top photo of, in a row under it (#29).

pragma ComponentBehavior: Bound

import QtQuick

Item {
    id: root
    objectName: "burstStrip"

    required property bool rightToLeft
    required property color badgeFill

    readonly property var burst: backend.burst
    readonly property int tileWidth: 74
    readonly property int tileHeight: 54
    implicitHeight: tileHeight + 18

    function number(n): string {
        return n.toLocaleString(Qt.locale(), "f", 0)
    }

    // The frame on show stays in view.
    function follow(mode) {
        if (burst.current < 0 || list.count !== burst.count)
            return
        scroller.stop()
        // With a part of the frames beside it.
        list.positionViewAtIndex(Math.max(0, burst.current - 1), mode)
        list.positionViewAtIndex(Math.min(list.count - 1, burst.current + 1), mode)
        list.positionViewAtIndex(burst.current, mode)
    }
    Connections {
        target: root.burst
        function onStackChanged() { root.follow(ListView.Contain) }
    }
    Component.onCompleted: follow(ListView.Center)

    ListView {
        id: list
        objectName: "burstStripList"
        y: 6
        height: root.tileHeight
        width: Math.min(root.width - 28, root.burst.count * (root.tileWidth + spacing) - spacing)
        anchors.horizontalCenter: parent.horizontalCenter
        orientation: ListView.Horizontal
        spacing: 4
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        model: root.burst.frames
        onWidthChanged: root.follow(ListView.Contain)
        Accessible.role: Accessible.List
        Accessible.name: qsTr("Burst of %Ln photos", "", root.burst.count)

        WheelScroller {
            id: scroller
            flickable: list
            scrollOrientation: Qt.Horizontal
        }
        WheelHandler {
            orientation: Qt.Horizontal
            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
            enabled: scroller.enabled
            onWheel: function(event) { scroller.scroll(event) }
        }

        delegate: Item {
            id: frame
            required property int index
            required property string key
            required property string thumbUrl
            required property bool isTop
            readonly property bool current: index === root.burst.current
            readonly property int corner: Math.min(list.spacing, theme.radius)
            objectName: "burstFrame_" + index
            width: root.tileWidth
            height: root.tileHeight

            Accessible.role: Accessible.Button
            Accessible.name: qsTr("Frame %1 of %2").arg(root.number(index + 1)).arg(root.number(root.burst.count))
            Accessible.description: isTop ? topLabel.text : ""
            Accessible.selectable: true
            Accessible.selected: current
            Accessible.onPressAction: root.burst.show(index)

            Rectangle {
                anchors.fill: parent
                radius: frame.corner
                color: theme.colors.lighter_background
            }
            Image {
                id: picture
                objectName: "burstFramePicture"
                property int retryRev: 0
                anchors.fill: parent
                asynchronous: true
                cache: false
                fillMode: Image.PreserveAspectCrop
                opacity: frame.current || pointer.containsMouse ? 1 : 0.6
                source: frame.thumbUrl + (retryRev > 0 ? "&v=" + retryRev : "")
                        + "&px=" + Math.ceil(root.tileWidth * Math.max(1, Screen.devicePixelRatio))
                Connections {
                    target: backend
                    enabled: picture.status === Image.Error
                    function onAssetThumbReady(key) {
                        if (key === frame.key)
                            picture.retryRev += 1
                    }
                }
            }
            // The corners are painted over: a clip would be a rectangle.
            Rectangle {
                visible: frame.corner > 0
                anchors.fill: parent
                anchors.margins: -frame.corner
                radius: frame.corner * 2
                color: "transparent"
                border.width: frame.corner
                border.color: theme.background
            }
            Rectangle {
                visible: frame.isTop
                x: root.rightToLeft ? parent.width - width - 4 : 4
                anchors.bottom: parent.bottom
                anchors.bottomMargin: 4
                width: topLabel.implicitWidth + 8
                height: 14
                radius: Math.min(height / 2, theme.radius)
                color: root.badgeFill
                Text {
                    id: topLabel
                    objectName: "burstTopLabel"
                    anchors.centerIn: parent
                    text: qsTr("Top")
                    font.pixelSize: 10
                    font.bold: true
                    color: "#FFFFFF"
                    Accessible.ignored: true
                }
            }
            Rectangle {
                objectName: "burstFrameOutline"
                visible: frame.current
                anchors.fill: parent
                radius: frame.corner
                color: "transparent"
                border.width: 2
                border.color: theme.accent
            }
            MouseArea {
                id: pointer
                anchors.fill: parent
                hoverEnabled: true
                onClicked: root.burst.show(frame.index)
            }
        }
    }
}

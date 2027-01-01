// The frame of a burst under the pointer, over the top photo of its grid tile (#29). There is one for the whole grid,
// loaded on first use: Main.qml moves it into the tile.

import QtQuick

Item {
    id: root
    objectName: "burstPeek"

    required property int decodePixels // as the tile's own picture
    required property bool rightToLeft

    readonly property var burst: backend.burst
    readonly property string wanted: burst.peekUrl === "" ? "" : burst.peekUrl + "&px=" + decodePixels
    property int front: 0

    onWantedChanged: load()
    Component.onCompleted: load()

    // The picture on screen stays until the next one is decoded. One that is being decoded isn't given up for a newer
    // one: under a fast pointer, none would ever be done.
    function load() {
        if (wanted === "") {
            first.source = ""
            second.source = ""
            return
        }
        const shown = front === 0 ? first : second
        const next = front === 0 ? second : first
        if (next.status === Image.Loading || shown.source.toString() === wanted)
            return
        next.source = wanted
        if (next.status === Image.Ready) // it was there already
            settled(next)
    }
    function settled(picture) {
        if (picture.slot === front || picture.source.toString() === "")
            return
        if (picture.status === Image.Ready) {
            front = picture.slot
            load()
        } else if (picture.status === Image.Error && picture.source.toString() !== wanted) {
            load()
        }
    }

    component Picture: Image {
        required property int slot
        anchors.fill: parent
        asynchronous: true
        cache: false
        fillMode: Image.PreserveAspectCrop
        visible: root.wanted !== "" && root.front === slot && status === Image.Ready
        onStatusChanged: root.settled(this)
        Accessible.ignored: true
    }
    Picture {
        id: first
        objectName: "burstPeekPicture0"
        slot: 0
    }
    Picture {
        id: second
        objectName: "burstPeekPicture1"
        slot: 1
    }

    // Which frame it is: a segment for each, or one that moves along a bar where they would be too small to see.
    Item {
        id: ticks
        objectName: "burstPeekTicks"
        readonly property int count: root.burst.peekCount
        readonly property int current: root.burst.peekIndex
        readonly property real segment: (width - (count - 1) * 2) / Math.max(1, count)
        readonly property bool separate: count <= 15 && segment >= 3
        visible: current >= 0
        x: 5
        y: 5
        width: parent.width - 10
        height: 3

        Repeater {
            model: ticks.separate ? ticks.count : 1
            Rectangle {
                required property int index
                x: root.rightToLeft ? ticks.width - width - offset : offset
                readonly property real offset: index * (ticks.segment + 2)
                width: ticks.separate ? ticks.segment : ticks.width
                height: ticks.height
                radius: Math.min(height / 2, theme.radius)
                color: ticks.separate && index === ticks.current ? "#FFFFFF" : "#73FFFFFF"
                border.width: 0
            }
        }
        Rectangle {
            objectName: "burstPeekSegment"
            visible: !ticks.separate
            readonly property real offset: ticks.count > 1 ? (ticks.width - width) * ticks.current / (ticks.count - 1) : 0
            x: root.rightToLeft ? ticks.width - width - offset : offset
            width: Math.max(6, ticks.width / Math.max(1, ticks.count))
            height: ticks.height
            radius: Math.min(height / 2, theme.radius)
            color: "#FFFFFF"
        }
    }
}

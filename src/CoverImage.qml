import QtQuick

// A picture that fills its box, cropped around a point of it rather than its middle, so a cover
// doesn't cut through faces. Only moves the decoded picture: a new point or box decodes nothing.
Item {
    id: root

    // The point, 0..1 of the picture's width and height; undefined is the middle.
    property var focusX
    property var focusY

    property alias source: picture.source
    property alias sourceSize: picture.sourceSize
    property alias asynchronous: picture.asynchronous
    property alias cache: picture.cache
    property bool retainWhileLoading: false // from Qt 6.8 on
    readonly property alias status: picture.status

    // The point of the picture on screen, which with retainWhileLoading is the old one until
    // the next has loaded.
    property real shownX: 0.5
    property real shownY: 0.5

    function takeFocus() {
        if (picture.status === Image.Loading)
            return
        // Not while it loads: that would drop what is loading (see LoadingThumbnail).
        if (retainWhileLoading && "retainWhileLoading" in picture && !picture["retainWhileLoading"])
            picture["retainWhileLoading"] = true
        shownX = focusX === undefined ? 0.5 : focusX
        shownY = focusY === undefined ? 0.5 : focusY
    }

    // Later, so that a source that changes along with the point has started loading.
    onFocusXChanged: Qt.callLater(takeFocus)
    onFocusYChanged: Qt.callLater(takeFocus)
    Component.onCompleted: takeFocus()

    implicitWidth: picture.implicitWidth
    implicitHeight: picture.implicitHeight
    // A caller whose parent already clips to the same box turns this off, to keep batching.
    clip: true

    Image {
        id: picture
        readonly property real zoom: implicitWidth > 0 && implicitHeight > 0
            ? Math.max(root.width / implicitWidth, root.height / implicitHeight) : 0
        width: zoom > 0 ? implicitWidth * zoom : root.width
        height: zoom > 0 ? implicitHeight * zoom : root.height
        x: Math.max(root.width - width, Math.min(0, root.width / 2 - root.shownX * width))
        y: Math.max(root.height - height, Math.min(0, root.height / 2 - root.shownY * height))
        // Decodes to cover sourceSize, and covers the box before the size is known.
        fillMode: Image.PreserveAspectCrop
        onStatusChanged: root.takeFocus()
    }
}

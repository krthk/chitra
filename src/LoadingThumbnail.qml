import QtQuick

// Only slow loads fade. Disk/memory hits retain their immediate first paint.
Image {
    id: root
    property bool animationAllowed: true
    property string contentKey: source.toString()
    property bool delayedLoad: false
    asynchronous: true
    cache: false
    opacity: status === Image.Ready ? 1 : 0
    // Cache-ready retries change the URL query while keeping the same asset.
    // Preserve its delayed state; reset only when the delegate changes identity.
    onContentKeyChanged: delayedLoad = false

    Timer {
        interval: 180
        // The grace period also gates retained previews, independently of whether
        // scrolling/visibility currently permits an arrival animation.
        running: (root.status === Image.Loading || root.status === Image.Error) && !root.delayedLoad
        onTriggered: root.delayedLoad = true
    }
    Behavior on opacity {
        enabled: root.delayedLoad && root.animationAllowed && root.status === Image.Ready
        NumberAnimation { duration: 120; easing.type: Easing.OutCubic }
    }
}

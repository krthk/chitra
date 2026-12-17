import QtQuick

// Only slow loads fade. Disk/memory hits retain their immediate first paint.
// When sourceSize upgrades for the same photo (e.g. after tile zoom settles),
// retainWhileLoading (Qt 6.8+) keeps the existing texture visible so tiles never
// flash blank; switching to a different photo (recycled delegate) clears it at once.
Image {
    id: root
    property bool animationAllowed: true
    property string contentKey: source.toString()
    property bool delayedLoad: false
    property string renderedKey: ""
    property bool hasRetainWhileLoading: false
    readonly property bool showingCurrentKey: contentKey !== "" && renderedKey === contentKey
    readonly property bool retainTexture: hasRetainWhileLoading && showingCurrentKey
    asynchronous: true
    cache: false
    opacity: (status === Image.Ready || retainTexture) ? 1 : 0
    Component.onCompleted: {
        hasRetainWhileLoading = ("retainWhileLoading" in root)
        if (hasRetainWhileLoading)
            root["retainWhileLoading"] = retainTexture
    }
    onRetainTextureChanged: {
        if (hasRetainWhileLoading)
            root["retainWhileLoading"] = retainTexture
    }
    // Cache-ready retries change the URL query while keeping the same asset.
    // Preserve its delayed state; reset only when the delegate changes identity.
    onContentKeyChanged: {
        delayedLoad = false
        renderedKey = ""
    }
    onStatusChanged: {
        if (status === Image.Ready && contentKey !== "")
            renderedKey = contentKey
        // A failed (or emptied) replacement leaves no texture to retain: let the delayed
        // preview and the grid fallback show instead of a blank tile.
        else if (status === Image.Error || status === Image.Null)
            renderedKey = ""
    }

    Timer {
        interval: 180
        // The grace period also gates retained previews, independently of whether
        // scrolling/visibility currently permits an arrival animation.
        running: (root.status === Image.Loading || root.status === Image.Error)
                 && !root.delayedLoad && !root.retainTexture
        onTriggered: root.delayedLoad = true
    }
    Behavior on opacity {
        enabled: root.delayedLoad && root.animationAllowed && root.status === Image.Ready
        NumberAnimation { duration: 120; easing.type: Easing.OutCubic }
    }
}

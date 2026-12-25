import QtQuick

// Only slow loads fade. Disk/memory hits retain their immediate first paint.
// On Qt 6.8+, retainWhileLoading is enabled once (while idle in Ready) and left on so
// QQuickImageBase never clears an in-flight pendingPix load (#546); opacity controls
// whether the retained texture stays visible. When sourceSize upgrades for the same photo
// (e.g. after tile zoom settles), opacity stays 1 so tiles never flash blank; switching
// to a different photo (recycled delegate) drops opacity to 0 at once so the old texture
// is hidden while the new photo loads, unless holdOnKeyChange is active.
// With holdOnKeyChange, a grid reflow hands every tile another photo in one go, nearly all
// of them already decoded, so each tile keeps opacity 1 for the moment the replacement
// takes instead of blanking and running its placeholder (#361, #367). The grace timer
// below ends the hold (via opacity, without toggling retainWhileLoading) if slow.
Image {
    id: root
    property bool animationAllowed: true
    property string contentKey: source.toString()
    property bool delayedLoad: false
    property string renderedKey: ""
    property bool hasRetainWhileLoading: false
    readonly property bool showingCurrentKey: contentKey !== "" && renderedKey === contentKey
    // Set by the owner while the photos are being reassigned among live tiles.
    property bool holdOnKeyChange: false
    property bool holdingPrevious: false
    readonly property bool retainTexture: hasRetainWhileLoading && (showingCurrentKey || holdingPrevious)
    asynchronous: true
    cache: false
    opacity: (status === Image.Ready || retainTexture) ? 1 : 0
    Component.onCompleted: {
        hasRetainWhileLoading = ("retainWhileLoading" in root)
        if (hasRetainWhileLoading && status === Image.Ready)
            root["retainWhileLoading"] = true
    }
    // Cache-ready retries change the URL query while keeping the same asset.
    // Preserve its delayed state; reset only when the delegate changes identity.
    onContentKeyChanged: {
        // Set before renderedKey clears, so retainTexture never drops in between.
        // A second reflow before the replacement arrives keeps the hold it found: the
        // texture on screen is still the last photo that finished loading.
        holdingPrevious = holdOnKeyChange && contentKey !== "" && (renderedKey !== "" || holdingPrevious)
        delayedLoad = false
        renderedKey = ""
    }
    onStatusChanged: {
        if (status === Image.Ready && contentKey !== "") {
            renderedKey = contentKey
            holdingPrevious = false
            // Enable retainWhileLoading once, while idle in Ready, and never toggle
            // it back to false: in Qt 6.8+, setRetainWhileLoading(false) clears
            // pendingPix without restarting the load or updating status, leaving
            // an in-flight tile stuck in Image.Loading (#546). Opacity controls
            // whether the retained texture stays visible.
            if (hasRetainWhileLoading && !root["retainWhileLoading"])
                root["retainWhileLoading"] = true
        }
        // A failed (or emptied) replacement leaves no texture to retain: let the delayed
        // preview and the grid fallback show instead of a blank tile.
        else if (status === Image.Error || status === Image.Null) {
            renderedKey = ""
            holdingPrevious = false
        }
    }

    Timer {
        interval: 180
        // The grace period also gates retained previews, independently of whether
        // scrolling/visibility currently permits an arrival animation.
        running: (root.status === Image.Loading || root.status === Image.Error)
                 && !root.delayedLoad && !(root.hasRetainWhileLoading && root.showingCurrentKey)
        onTriggered: {
            root.holdingPrevious = false
            root.delayedLoad = true
        }
    }
    Behavior on opacity {
        enabled: root.delayedLoad && root.animationAllowed && root.status === Image.Ready
        NumberAnimation { duration: 120; easing.type: Easing.OutCubic }
    }
}

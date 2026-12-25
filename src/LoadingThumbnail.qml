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
// takes instead of blanking and running its placeholder (#361, #367).
// The 180 ms grace deadline and 120 ms arrival fade are driven by loadCoordinator (one
// shared Timer + FrameAnimation on the grid) so each tile instantiates one Image QObject
// instead of five (#375).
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
    property var loadCoordinator: null
    property bool graceArmed: false
    property bool fading: false
    asynchronous: true
    cache: false
    opacity: 0

    function syncGraceAndOpacity(allowFade) {
        const needsGrace = (status === Image.Loading || status === Image.Error)
                           && !delayedLoad && !(hasRetainWhileLoading && showingCurrentKey)
        if (loadCoordinator) {
            if (needsGrace) {
                if (!graceArmed) {
                    graceArmed = true
                    loadCoordinator.armThumbGrace(root)
                }
            } else if (graceArmed) {
                graceArmed = false
                loadCoordinator.cancelThumbGrace(root)
            }
        }
        if (status === Image.Ready) {
            if (allowFade && delayedLoad && animationAllowed && opacity < 1 && loadCoordinator) {
                fading = true
                loadCoordinator.startThumbFade(root)
            } else {
                if (fading && loadCoordinator) {
                    fading = false
                    loadCoordinator.cancelThumbFade(root)
                }
                opacity = 1
            }
        } else {
            if (fading && loadCoordinator) {
                fading = false
                loadCoordinator.cancelThumbFade(root)
            }
            opacity = retainTexture ? 1 : 0
        }
    }

    function onGraceExpired() {
        graceArmed = false
        if ((status === Image.Loading || status === Image.Error)
                && !delayedLoad && !(hasRetainWhileLoading && showingCurrentKey)) {
            holdingPrevious = false
            delayedLoad = true
            syncGraceAndOpacity(false)
        }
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
        // New photo identity gets a fresh 180 ms grace deadline if it needs one.
        if (graceArmed && loadCoordinator) {
            graceArmed = false
            loadCoordinator.cancelThumbGrace(root)
        }
        syncGraceAndOpacity(false)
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
            syncGraceAndOpacity(true)
        } else if (status === Image.Error || status === Image.Null) {
            // A failed (or emptied) replacement leaves no texture to retain: let the delayed
            // preview and the grid fallback show instead of a blank tile.
            renderedKey = ""
            holdingPrevious = false
            syncGraceAndOpacity(false)
        } else {
            syncGraceAndOpacity(false)
        }
    }
}

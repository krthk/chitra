pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Window
import "slideshow.mjs" as Logic

// Slideshow (F1.18, Shift+S). Main.qml loads this only while backend.slideshowRunning, so
// it costs nothing otherwise, and unloading it leaves no timer or image behind.
//
// The viewer is the cursor: each photo shown becomes the viewer's photo, so the order is
// the viewer's (grid, album, filter or Places list), the photos it reads ahead are this
// one's next, and the grid is on the last photo shown when the slideshow ends. Photos
// load through the viewer's display images. The next photo loads behind the one on
// screen, which stays until it is ready and the interval has passed; a photo that can't
// load is skipped. Videos and Live Photos show their still. A modal popup, so the rest of
// the window's shortcuts wait until it ends. What happens on each event (interval, photo
// ready or failed, keys, catalog changes) is decided in slideshow.mjs; this file owns the
// images, the timer and the fade, and does what it says.
Popup {
    id: root
    objectName: "slideshow"

    property var backendRef: null
    property var hostWindow: null
    property var themeObj: null
    property real surfaceScale: 1.0
    property int fadeMs: 500

    property var state: Logic.initial()
    readonly property string shownKey: state.shownKey
    readonly property int candidateIndex: state.wanted
    readonly property bool paused: state.paused
    readonly property bool fading: state.fading

    property bool frontIsA: true
    readonly property size decodeSize: {
        if (!hostWindow)
            return Qt.size(1, 1)
        const screen = hostWindow.screen
        const dpr = Math.max(1.0, (screen ? screen.devicePixelRatio : 0) || hostWindow.devicePixelRatio || 1.0)
        const w = Math.max(screen ? screen.width : 0, hostWindow.width)
        const h = Math.max(screen ? screen.height : 0, hostWindow.height)
        return Qt.size(Math.max(1, Math.ceil(w * dpr)), Math.max(1, Math.ceil(h * dpr)))
    }
    property int savedVisibility: Window.Windowed
    property Item savedFocus: null

    readonly property Layer front: frontIsA ? layerA : layerB
    readonly property Layer back: frontIsA ? layerB : layerA
    readonly property alias timer: intervalTimer

    parent: Overlay.overlay
    x: 0
    y: 0
    width: parent ? parent.width : 0
    height: parent ? parent.height : 0
    padding: 0
    modal: true
    dim: false
    focus: true
    closePolicy: Popup.NoAutoClose
    enter: null
    exit: null

    // A slideshow shows photos on black, whatever the theme.
    background: Rectangle { color: "black" }

    function start() {
        savedFocus = hostWindow.activeFocusItem
        savedVisibility = hostWindow.visibility
        if (savedVisibility !== Window.FullScreen)
            hostWindow.showFullScreen()
        open()
        dispatch({ type: "start" })
    }

    function dispatch(ev) {
        if (!backendRef || !backendRef.slideshowRunning)
            return
        const backend = backendRef
        const result = Logic.next(state, ev, {
            viewerIndex: backend.viewerIndex,
            total: backend.viewerTotalCount,
            assetAt: index => {
                const asset = backend.viewerAssetAt(index)
                return asset.compositeKey ? { key: asset.compositeKey, url: asset.displayUrl || "" } : null
            }
        })
        state = result.state
        for (const action of result.actions)
            apply(action)
    }

    function apply(action) {
        if (action.load) {
            const img = back
            img.assetKey = action.key
            img.url = action.url
            if (action.url === "") {
                Qt.callLater(() => root.dispatch({ type: "failed", key: action.key, url: "" }))
                return
            }
            if (img.status === Image.Error && img.source.toString() === action.url)
                img.source = "" // asked for again: try it again
            img.source = action.url
            if (img.status === Image.Ready) // already decoded
                Qt.callLater(() => root.dispatch({ type: "ready", key: action.key, url: action.url }))
        } else if (action.show) {
            backendRef.stepViewer(action.index - backendRef.viewerIndex, false)
            fade.target = back
            fade.duration = fadeMs
            fade.restart()
        } else if (action.timer !== undefined) {
            if (action.timer)
                intervalTimer.restart()
            else
                intervalTimer.stop()
        } else if (action.stop !== undefined) {
            backendRef.stopSlideshow(action.stop === "nothing" ? qsTr("None of these photos can be shown right now.") : "")
        }
    }

    function finishFade() {
        if (!state.fading)
            return
        back.opacity = 1
        front.opacity = 0
        frontIsA = !frontIsA
        dispatch({ type: "faded" })
    }

    function step(dir: int) {
        if (state.fading) {
            fade.stop()
            finishFade()
        }
        dispatch({ type: "arrow", dir: dir })
    }

    Component.onDestruction: {
        if (hostWindow && savedVisibility !== Window.FullScreen)
            hostWindow.visibility = savedVisibility
        if (savedFocus)
            savedFocus.forceActiveFocus()
    }

    Timer {
        id: intervalTimer
        objectName: "slideshowTimer"
        interval: root.backendRef ? root.backendRef.slideshowIntervalMs : 5000
        onTriggered: root.dispatch({ type: "timer" })
    }

    // Rows arriving, a sync changing the catalog, or the viewer moving under the slideshow.
    Connections {
        target: root.backendRef ? root.backendRef.rowModel : null
        enabled: root.state.status === "rows"
        function onDataChanged() { root.dispatch({ type: "catalog" }) }
    }
    Connections {
        target: root.backendRef
        function onCatalogUpdated() { root.dispatch({ type: "catalog" }) }
        function onViewerChanged() { root.dispatch({ type: "catalog" }) }
    }

    NumberAnimation {
        id: fade
        objectName: "slideshowFade"
        property: "opacity"
        from: 0
        to: 1
        onRunningChanged: if (!running) root.finishFade()
    }

    // A whole frame, photo and black matte together, so a crossfade between a landscape and a
    // portrait photo fades the old one out beside the new one too. While it fades in, it is
    // drawn as one picture (a screen-sized texture for the length of the fade), so the photo
    // and its matte don't each fade separately and darken it.
    component Layer: Rectangle {
        id: photoLayer
        property string assetKey: ""
        property string url: ""
        property alias source: photo.source
        readonly property alias status: photo.status
        anchors.fill: parent
        color: "black"
        opacity: 0
        layer.enabled: root.fading && photoLayer === root.back

        Image {
            id: photo
            anchors.fill: parent
            asynchronous: true
            cache: false
            fillMode: Image.PreserveAspectFit
            sourceSize: root.decodeSize
            onStatusChanged: {
                if (status === Image.Ready && "retainWhileLoading" in photo && !photo["retainWhileLoading"])
                    photo["retainWhileLoading"] = true
                if (photoLayer !== root.back || (status !== Image.Ready && status !== Image.Error))
                    return
                root.dispatch({ type: status === Image.Ready ? "ready" : "failed",
                                key: photoLayer.assetKey, url: photoLayer.url })
            }
        }
    }

    contentItem: Item {
        Accessible.role: Accessible.Pane
        Accessible.name: qsTr("Slideshow")
        Accessible.description: qsTr("Esc ends the slideshow, Left and Right step, Space pauses.")

        Layer {
            id: layerA
            objectName: "slideshowLayerA"
            z: root.frontIsA ? 0 : 1
        }
        Layer {
            id: layerB
            objectName: "slideshowLayerB"
            z: root.frontIsA ? 1 : 0
        }

        Rectangle {
            objectName: "slideshowPaused"
            visible: root.paused
            z: 2
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom
            anchors.bottomMargin: 32
            width: pausedLabel.implicitWidth + Math.round(28 * root.surfaceScale)
            height: pausedLabel.implicitHeight + Math.round(14 * root.surfaceScale)
            radius: height / 2
            color: root.themeObj ? root.themeObj.background : "black"
            opacity: 0.85
            Accessible.role: Accessible.StaticText
            Accessible.name: pausedLabel.text
            // Nothing in the slideshow takes focus, so say it, as the viewer's status does.
            onVisibleChanged: if (visible) Accessible.announce(pausedLabel.text, Accessible.Polite)

            Label {
                id: pausedLabel
                anchors.centerIn: parent
                text: qsTr("Paused")
                font.pixelSize: Math.round(13 + (root.surfaceScale - 1.0) * 4)
                color: root.themeObj ? root.themeObj.foreground : "white"
                textFormat: Text.PlainText
            }
        }

        Shortcut {
            sequence: "Escape"
            onActivated: root.backendRef.stopSlideshow("")
        }
        Shortcut {
            sequence: "Right"
            onActivated: root.step(1)
        }
        Shortcut {
            sequence: "Left"
            onActivated: root.step(-1)
        }
        Shortcut {
            sequence: "Space"
            autoRepeat: false
            onActivated: root.dispatch({ type: "space" })
        }
    }
}

import QtQuick

// Mouse-wheel scrolling that behaves like a web page: each notch eases the view
// towards a target a fixed distance away, and the faster the wheel spins the further
// each notch goes, so a slow spin steps precisely and a fast one covers the library.
//
// Wheel notches are told apart from touchpads by scroll phase, not by device or
// pixelDelta: on Wayland a physical notch also carries a small pixelDelta (the
// compositor's axis value, ~15 px), and on compositors with pointer gestures Qt reports
// every wheel event from its "touchpad" device. Only real touchpads send
// ScrollBegin/Update/End phases; those scroll 1:1 without easing.
//
// The easing runs on a FrameAnimation only while the view is catching up, so idle CPU
// stays at zero. If anything else moves the view (keys, rail jump, drag) mid-ease, the
// ease stops and the next notch starts from wherever the view is.
WheelHandler {
    id: scroller

    property Flickable flickable: null
    // Distance of one notch at a slow, deliberate spin.
    property real pixelsPerNotch: 140
    // Fast spins multiply the notch distance up to this factor.
    property real maxBoost: 5
    // Spin rate (notches per second) where boosting starts, and how many more
    // notches per second add one more multiple of pixelsPerNotch.
    property real boostFromRate: 8
    property real boostPerRate: 8
    // Easing time constant: the view covers ~95% of the remaining distance in 3x this.
    property real settleMs: 60
    // Touchpad pixel deltas are scaled by this (they arrive in small increments).
    property real touchpadScale: 2.2

    readonly property bool easing: easeAnim.running
    property real targetY: 0
    property real lastWrittenY: 0
    property real notchRate: 0
    property double lastNotchMs: 0
    property int lastDirection: 0

    orientation: Qt.Vertical
    acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
    enabled: flickable !== null && flickable.visible
    onEnabledChanged: {
        if (!enabled)
            stop()
    }

    function minY() {
        return flickable.originY
    }
    function maxY() {
        return Math.max(minY(), flickable.originY + flickable.contentHeight - flickable.height)
    }
    function clampY(y) {
        return Math.max(minY(), Math.min(maxY(), y))
    }
    function stop() {
        easeAnim.stop()
    }

    onWheel: function(event) {
        event.accepted = true
        const f = flickable
        if (!f)
            return

        if (event.phase !== Qt.NoScrollPhase) {
            // Touchpad: follow the fingers directly.
            if (event.pixelDelta.y === 0)
                return
            easeAnim.stop()
            f.cancelFlick()
            f.contentY = clampY(f.contentY - event.pixelDelta.y * touchpadScale)
            return
        }

        // Fractional for high-resolution wheels (angleDelta 15, 30, ...).
        const notches = -event.angleDelta.y / 120.0
        if (notches === 0)
            return
        const direction = notches > 0 ? 1 : -1
        const now = Date.now()
        const dt = now - lastNotchMs
        lastNotchMs = now

        if (direction !== lastDirection) {
            // Reversing: drop the speed and the rest of the old ease, turn around now.
            easeAnim.stop()
            notchRate = 0
            lastDirection = direction
        } else if (dt > 250) {
            // A new, separate spin starts at the base speed.
            notchRate = 0
        } else {
            const instRate = Math.abs(notches) * 1000 / Math.max(8, dt)
            notchRate = notchRate * 0.5 + instRate * 0.5
        }
        const boost = 1 + Math.max(0, Math.min(maxBoost - 1, (notchRate - boostFromRate) / boostPerRate))

        // A key or rail jump may have moved the view since the last frame. Check
        // before overwriting lastWrittenY, so this notch cannot revive a stale target.
        if (!easeAnim.running || Math.abs(f.contentY - lastWrittenY) > 0.5)
            targetY = f.contentY
        targetY = clampY(targetY + notches * pixelsPerNotch * boost)
        if (Math.abs(targetY - f.contentY) < 0.5)
            return
        f.cancelFlick()
        lastWrittenY = f.contentY
        easeAnim.start()
    }

    property FrameAnimation easeAnim: FrameAnimation {
        onTriggered: {
            const f = scroller.flickable
            if (!f || !f.visible || Math.abs(f.contentY - scroller.lastWrittenY) > 0.5) {
                // Hidden views stay put; otherwise let external movement win.
                stop()
                return
            }
            // Bounds can change under us (delegate heights are estimated until built).
            const target = scroller.clampY(scroller.targetY)
            scroller.targetY = target
            const dtMs = Math.max(1, Math.min(50, frameTime * 1000))
            const k = 1 - Math.exp(-dtMs / scroller.settleMs)
            let y = f.contentY + (target - f.contentY) * k
            if (Math.abs(target - y) < 0.5) {
                y = target
                stop()
            }
            f.contentY = y
            scroller.lastWrittenY = f.contentY
        }
    }
}

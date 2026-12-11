import QtQuick

// Mouse-wheel scrolling that behaves like a web page: each notch eases the view
// towards a target a fixed distance away, and the faster the wheel spins the further
// each notch goes, so a slow spin steps precisely and a fast one covers the library.
//
// Wheel notches are told apart from touchpads by scroll phase, not by device or
// pixelDelta: on Wayland a physical notch also carries a small pixelDelta (the
// compositor's axis value, ~15 px), and on compositors with pointer gestures Qt reports
// every wheel event from its "touchpad" device. Only real touchpads send
// ScrollUpdate/ScrollEnd phases; those follow the fingers directly, faster the faster
// they move, and keep coasting after the fingers lift as on a Mac (libinput sends no
// momentum of its own).
//
// The ease and the coast run on FrameAnimations only while the view is moving, so idle
// CPU stays at zero. If anything else moves the view (keys, rail jump, drag) meanwhile,
// the animation stops and the next input starts from wherever the view is.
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
    // Touchpad finger travel is scaled by this at a slow, precise swipe. Omarchy sets
    // Hyprland's touchpad scroll_factor to 0.4, so deltas arrive small.
    property real touchpadScale: 3
    // libinput does not accelerate scrolling: faster swipes multiply the gain up to
    // touchpadMaxBoost, starting at touchpadBoostFrom compositor px/s of finger speed.
    property real touchpadMaxBoost: 2.5
    property real touchpadBoostFrom: 400
    property real touchpadBoostSpan: 1200
    // After a flick the release speed decays exponentially with this time constant, so
    // the coast travels about speed * coastTauMs / 1000 px.
    property real coastTauMs: 450
    // Releases slower than this (px/s) stop where the fingers left the view.
    property real coastMinSpeed: 300
    property real maxCoastSpeed: 16000

    readonly property bool easing: easeAnim.running
    readonly property bool coasting: coastAnim.running
    property bool touching: false
    property double lastTouchMs: 0
    // Smoothed finger speed in compositor px/s (sign = content direction) and the
    // matching content speed, for the gain and the release fling.
    property real fingerSpeed: 0
    property real touchVelocity: 0
    property real coastVelocity: 0
    // Coast left over when the fingers land again, so repeated flicks build up speed.
    property real carryVelocity: 0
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
        coastAnim.stop()
    }

    // Qt Wayland reports continuous scrolling as angleDelta = 12 x the compositor's axis
    // value, unrounded, while pixelDelta is rounded to whole pixels: 0-3 px per event for
    // a slow swipe, which judders. Prefer the finer one.
    function touchpadPixels(event) {
        return event.angleDelta.y !== 0 ? event.angleDelta.y / 12.0 : event.pixelDelta.y
    }

    function touchpadScroll(event) {
        const f = flickable
        const now = Date.now()
        if (event.phase === Qt.ScrollEnd) {
            // Fingers lifted: coast if they were still moving in the last ~50 ms.
            touching = false
            let v = now - lastTouchMs < 50 ? touchVelocity : 0
            const carry = carryVelocity
            carryVelocity = 0
            // A slow touch is how fingers stop a coast (resting fingers send no events):
            // only a real flick in the same direction builds on the old coast.
            if (Math.abs(v) < coastMinSpeed)
                return
            if (carry * v > 0)
                v += carry
            coastVelocity = Math.max(-maxCoastSpeed, Math.min(maxCoastSpeed, v))
            lastWrittenY = f.contentY
            coastAnim.start()
            return
        }
        const finger = -touchpadPixels(event)
        if (finger === 0)
            return
        // Qt Wayland sends no ScrollBegin: a gesture starts with its first update.
        if (!touching || now - lastTouchMs > 150) {
            touching = true
            carryVelocity = coastAnim.running ? coastVelocity : 0
            fingerSpeed = 0
        } else {
            // Smooth the per-event speed over a few events (they arrive every ~8 ms).
            const inst = finger * 1000 / Math.max(4, Math.min(50, now - lastTouchMs))
            fingerSpeed = inst * fingerSpeed < 0 ? inst : fingerSpeed * 0.6 + inst * 0.4
        }
        lastTouchMs = now
        const boost = 1 + Math.max(0, Math.min(touchpadMaxBoost - 1,
                                               (Math.abs(fingerSpeed) - touchpadBoostFrom) / touchpadBoostSpan))
        const gain = touchpadScale * boost
        touchVelocity = fingerSpeed * gain
        easeAnim.stop()
        coastAnim.stop()
        f.cancelFlick()
        f.contentY = clampY(f.contentY + finger * gain)
    }

    onWheel: function(event) {
        event.accepted = true
        const f = flickable
        if (!f)
            return

        if (event.phase !== Qt.NoScrollPhase) {
            touchpadScroll(event)
            return
        }
        coastAnim.stop()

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

    property FrameAnimation coastAnim: FrameAnimation {
        onTriggered: {
            const f = scroller.flickable
            if (!f || !f.visible || Math.abs(f.contentY - scroller.lastWrittenY) > 0.5) {
                stop()
                return
            }
            const dtMs = Math.max(1, Math.min(50, frameTime * 1000))
            const decay = Math.exp(-dtMs / scroller.coastTauMs)
            // The exact distance an exponential decay covers over this frame.
            const y = scroller.clampY(f.contentY
                                      + scroller.coastVelocity * scroller.coastTauMs / 1000 * (1 - decay))
            scroller.coastVelocity *= decay
            f.contentY = y
            scroller.lastWrittenY = f.contentY
            if (y <= scroller.minY() || y >= scroller.maxY() || Math.abs(scroller.coastVelocity) < 20)
                stop()
        }
    }
}

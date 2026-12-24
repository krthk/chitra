import QtQuick

// Vertical grids, sidebars, panes and horizontal strips share the same input response.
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
    // When true, Ctrl+Wheel events are intercepted and emitted via controlWheel()
    // instead of scrolling the Flickable (used by gallery tile zoom). The position is in
    // scene coordinates: a zoom settle scales the flickable, which skews its local ones.
    property bool emitControlWheel: false
    signal controlWheel(real sceneX, real sceneY, real angleY, real pixelY, int phase)
    // A wheel or touchpad scroll by the user (not Ctrl+wheel, not a programmatic jump).
    signal userScroll()
    // Input normally arrives from the vertical wheel handler; horizontal views
    // forward horizontal events to scroll() as well, sharing one ease/coast state.
    property int scrollOrientation: Qt.Vertical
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
    // Touchpad finger travel is scaled by this at a slow, precise swipe. It was tuned on
    // Omarchy, whose Hyprland touchpad scroll_factor of 0.4 shrinks every delta: 3 x 0.4
    // gives 1.2 x libinput's travel. Any factor below 1 gets that same gain back; at 1
    // and above, and on other desktops, deltas are followed as they arrive.
    property real touchpadScale: theme.touchpadScrollFactor < 1 ? 3 * (0.4 / theme.touchpadScrollFactor) : 1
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
    property double touchGestureStartMs: 0
    // Short rolling window of recent touchpad scroll deltas so a PinchHandler that
    // activates right after libinput misclassifies the first ~100 ms can undo only
    // that stray movement without rolling back a deliberate multi-second scroll.
    property var recentTouchSamples: []
    // How far the coast after the last touchpad gesture moved the view, so a pinch rolls it
    // back with the samples. Only the coast adds to it (it stops if anything else moves the
    // view), so a timeline jump after the scroll is never undone.
    property real coastDistance: 0
    // Smoothed finger speed in compositor px/s (sign = content direction) and the
    // matching content speed, for the gain and the release fling.
    property real fingerSpeed: 0
    property real touchVelocity: 0
    property real coastVelocity: 0
    // Coast left over when the fingers land again, so repeated flicks build up speed.
    property real carryVelocity: 0
    property real targetPosition: 0
    property real lastWrittenPosition: 0
    property real notchRate: 0
    property double lastNotchMs: 0
    property int lastDirection: 0
    // Tests set this so that a stalled runner can't change a gesture's speed or age; the
    // app never does, and reads the wall clock.
    property double testClockMs: -1

    orientation: Qt.Vertical
    acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
    enabled: flickable !== null && flickable.visible
    onEnabledChanged: {
        if (!enabled)
            stop()
    }

    function inputTime() {
        return testClockMs >= 0 ? testClockMs : Date.now()
    }
    function position() {
        return scrollOrientation === Qt.Horizontal ? flickable.contentX : flickable.contentY
    }
    function writePosition(value) {
        if (scrollOrientation === Qt.Horizontal)
            flickable.contentX = value
        else
            flickable.contentY = value
    }
    function setPosition(value) {
        // Variable-height ListViews estimate origin and content extent until edge rows
        // are built. Writing contentY/contentX refills delegates and can rebase those
        // bounds past the position we just clamped to the old estimate; re-clamp right
        // away so the view never rests outside its real bounds (#179).
        let target = bounded(value)
        for (let i = 0; i < 3; ++i) {
            writePosition(target)
            const pos = position()
            const clamped = bounded(pos)
            if (clamped === pos)
                break
            target = clamped
        }
    }
    function minimum() {
        return scrollOrientation === Qt.Horizontal ? flickable.originX : flickable.originY
    }
    function maximum() {
        const extent = scrollOrientation === Qt.Horizontal
            ? flickable.contentWidth - flickable.width : flickable.contentHeight - flickable.height
        return Math.max(minimum(), minimum() + extent)
    }
    function axisDelta(delta) {
        // A vertical mouse wheel also traverses a horizontal strip.
        return scrollOrientation === Qt.Horizontal && delta.x !== 0 ? delta.x : delta.y
    }
    function bounded(value) {
        return Math.max(minimum(), Math.min(maximum(), value))
    }
    function stop() {
        easeAnim.stop()
        coastAnim.stop()
    }
    function undoRecentTouchpadScroll(windowMs) {
        stop()
        const limit = windowMs > 0 ? windowMs : 120
        const now = inputTime()
        // Only if the view is still where the scroll (or its coast) left it: a jump made
        // since (the timeline, a key) is the user's choice, not stray input.
        if (flickable && recentTouchSamples.length > 0
                && now - lastTouchMs <= limit
                && now - touchGestureStartMs <= limit * 2
                && Math.abs(position() - lastWrittenPosition) <= 0.5) {
            let rollback = 0
            for (let i = 0; i < recentTouchSamples.length; ++i) {
                if (now - recentTouchSamples[i].t <= limit)
                    rollback += recentTouchSamples[i].dy
            }
            rollback += coastDistance
            if (rollback !== 0)
                setPosition(position() - rollback)
        }
        recentTouchSamples = []
        coastDistance = 0
        touching = false
    }

    // Qt Wayland reports continuous scrolling as angleDelta = 12 x the compositor's axis
    // value, unrounded, while pixelDelta is rounded to whole pixels: 0-3 px per event for
    // a slow swipe, which judders. Prefer the finer one.
    function touchpadPixels(event) {
        const angle = axisDelta(event.angleDelta)
        return angle !== 0 ? angle / 12.0 : axisDelta(event.pixelDelta)
    }

    function touchpadScroll(event) {
        const f = flickable
        const now = inputTime()
        if (event.phase === Qt.ScrollEnd) {
            // Fingers lifted: coast if they were still moving in the last ~50 ms.
            // Keep recentTouchSamples: libinput ends the stray scroll right before the
            // pinch begins, and the samples' own time window bounds the rollback.
            touching = false
            coastDistance = 0
            let v = now - lastTouchMs < 50 ? touchVelocity : 0
            const carry = carryVelocity
            carryVelocity = 0
            // A slow touch is how fingers stop a coast (resting fingers send no events):
            // only a real flick in the same direction builds on the old coast.
            if (Math.abs(v) < coastMinSpeed)
                return
            if (carry * v > 0)
                v += carry
            const pos = scroller.position()
            if ((v < 0 && pos <= minimum()) || (v > 0 && pos >= maximum()))
                return
            coastVelocity = Math.max(-maxCoastSpeed, Math.min(maxCoastSpeed, v))
            lastWrittenPosition = pos
            coastAnim.start()
            return
        }
        const finger = -touchpadPixels(event)
        if (finger === 0)
            return
        // Qt Wayland sends no ScrollBegin: a gesture starts with its first update.
        if (!touching || now - lastTouchMs > 150) {
            touching = true
            touchGestureStartMs = now
            coastDistance = 0
            carryVelocity = coastAnim.running ? coastVelocity : 0
            fingerSpeed = 0
            recentTouchSamples = []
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
        const before = position()
        setPosition(bounded(before + finger * gain))
        lastWrittenPosition = position()
        const actualDelta = position() - before
        if (actualDelta !== 0) {
            let kept = []
            for (let i = 0; i < recentTouchSamples.length; ++i) {
                if (now - recentTouchSamples[i].t <= 250)
                    kept.push(recentTouchSamples[i])
            }
            kept.push({ t: now, dy: actualDelta })
            recentTouchSamples = kept
        }
    }

    onWheel: function(event) { scroll(event) }

    function scroll(event) {
        event.accepted = true
        const f = flickable
        if (!f)
            return

        if (emitControlWheel && (event.modifiers & Qt.ControlModifier)) {
            stop()
            f.cancelFlick()
            const pt = scroller.point.scenePosition
            controlWheel(pt.x, pt.y, event.angleDelta.y, event.pixelDelta.y, event.phase)
            return
        }
        userScroll()

        if (event.phase !== Qt.NoScrollPhase) {
            touchpadScroll(event)
            return
        }
        coastAnim.stop()

        // Fractional for high-resolution wheels (angleDelta 15, 30, ...).
        const notches = -axisDelta(event.angleDelta) / 120.0
        if (notches === 0)
            return
        const direction = notches > 0 ? 1 : -1
        const now = inputTime()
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
        // before overwriting lastWrittenPosition, so this notch cannot revive a stale target.
        if (!easeAnim.running || Math.abs(scroller.position() - lastWrittenPosition) > 0.5)
            targetPosition = scroller.position()
        targetPosition = bounded(targetPosition + notches * pixelsPerNotch * boost)
        if (Math.abs(targetPosition - scroller.position()) < 0.5)
            return
        f.cancelFlick()
        lastWrittenPosition = scroller.position()
        easeAnim.start()
    }

    property FrameAnimation easeAnim: FrameAnimation {
        onTriggered: {
            const f = scroller.flickable
            if (!f || !f.visible || Math.abs(scroller.position() - scroller.lastWrittenPosition) > 0.5) {
                // Hidden views stay put; otherwise let external movement win.
                stop()
                return
            }
            // Bounds can change under us (delegate heights are estimated until built).
            const target = scroller.bounded(scroller.targetPosition)
            scroller.targetPosition = target
            const dtMs = Math.max(1, Math.min(50, frameTime * 1000))
            const k = 1 - Math.exp(-dtMs / scroller.settleMs)
            let next = scroller.position() + (target - scroller.position()) * k
            const done = Math.abs(target - next) < 0.5
            if (done)
                next = target
            scroller.setPosition(next)
            const pos = scroller.position()
            scroller.lastWrittenPosition = pos
            scroller.targetPosition = scroller.bounded(scroller.targetPosition)
            if (done || Math.abs(scroller.targetPosition - pos) < 0.5)
                stop()
        }
    }

    property FrameAnimation coastAnim: FrameAnimation {
        onTriggered: {
            const f = scroller.flickable
            if (!f || !f.visible || Math.abs(scroller.position() - scroller.lastWrittenPosition) > 0.5) {
                stop()
                return
            }
            const dtMs = Math.max(1, Math.min(50, frameTime * 1000))
            const decay = Math.exp(-dtMs / scroller.coastTauMs)
            // The exact distance an exponential decay covers over this frame.
            const next = scroller.bounded(scroller.position()
                                      + scroller.coastVelocity * scroller.coastTauMs / 1000 * (1 - decay))
            scroller.coastVelocity *= decay
            const before = scroller.position()
            scroller.setPosition(next)
            const pos = scroller.position()
            scroller.coastDistance += pos - before
            scroller.lastWrittenPosition = pos
            if ((scroller.coastVelocity < 0 && pos <= scroller.minimum())
                    || (scroller.coastVelocity > 0 && pos >= scroller.maximum())
                    || Math.abs(scroller.coastVelocity) < 20)
                stop()
        }
    }
}

import QtQuick

// A PinchHandler that also reports the real finger spread.
//
// A touchpad pinch reaches Qt as native zoom gestures whose value is the *difference*
// between successive platform scales, and PinchHandler compounds those as (1 + difference).
// Its activeScale therefore drifts from the fingers: a pinch closed to 0.36x reads as about
// 0.52x and one opened to 2.5x as about 4.6x. fingerScale sums the differences back into the
// scale the platform sent, so 2x apart is 2x on every touchpad. A touchscreen pinch is
// measured from the touch points and is already exact.
PinchHandler {
    id: root
    target: null

    // Finger spread relative to where this gesture began; 1 while inactive.
    property real fingerScale: 1.0
    property real lastActiveScale: 1.0

    onActiveChanged: {
        lastActiveScale = 1.0
        fingerScale = 1.0
    }
    onActiveScaleChanged: {
        if (!active || activeScale <= 0)
            return
        const step = activeScale / Math.max(1e-6, lastActiveScale)
        lastActiveScale = activeScale
        const device = centroid.device
        const touchscreen = device && device.type === PointerDevice.TouchScreen
        fingerScale = touchscreen ? fingerScale * step : Math.max(0.01, fingerScale + (step - 1.0))
    }
}

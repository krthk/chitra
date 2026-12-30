// Full-window photo, video and Live Photo viewer page (Page 1 of Main.qml's workspace).

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: viewerPage
    objectName: "viewerPage"

    required property bool rightToLeft
    required property real surfaceScale
    required property int barHeight // as the grid's
    required property int sidebarButtonInset
    required property string glyphFamily
    required property string glyphChevronLeft
    required property string glyphChevronRight
    required property string glyphCopy
    required property string glyphExport
    required property string glyphInfo
    required property string glyphMore
    required property color badgeFill
    required property bool viewerIsVideo
    required property bool viewerIsLivePhoto
    required property bool videoMuted
    required property bool moreMenuOpen
    required property var backText
    required property var tileAccessibleName
    required property var sampleVideoMute
    required property var setVideoMuted
    required property var dragGhost
    required property var dropArea
    required property var litPerson // InfoPanel's: whose face to outline, or null

    signal leaveRequested()
    signal moreMenuToggled(Item button)
    signal contextMenuRequested(real sceneX, real sceneY, bool fromKeyboard)

    readonly property alias zoom: viewerZoom
    readonly property alias canvas: viewerCanvas
    readonly property alias favoriteButton: viewerFavoriteButton
    readonly property alias moreButton: viewerMoreButton
    readonly property alias retryButton: viewerMediaRetryButton
    readonly property var activeVideoPlayer: videoPlayerLoader.item


    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // Viewer top bar
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: viewerPage.barHeight
            color: theme.colors.lighter_background || theme.background

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 12 + viewerPage.sidebarButtonInset
                anchors.rightMargin: 12
                spacing: 10

                SecondaryButton {
                    id: viewerBack
                    objectName: "viewerBackButton"
                    text: viewerPage.backText(backend.backTarget)
                    // Elides once the title has no room left to give, so a narrow
                    // window never pushes the buttons on the far side out.
                    Layout.fillWidth: true
                    Layout.minimumWidth: 80
                    Layout.maximumWidth: Math.min(240, Math.ceil(implicitWidth))
                    Accessible.name: text
                    onClicked: viewerPage.leaveRequested()
                    contentItem: RowLayout {
                        spacing: 6
                        Text {
                            text: viewerPage.rightToLeft ? viewerPage.glyphChevronRight : viewerPage.glyphChevronLeft
                            font.family: viewerPage.glyphFamily
                            font.pixelSize: 12
                            color: theme.foreground
                            Accessible.ignored: true
                        }
                        Label {
                            objectName: "viewerBackLabel"
                            Layout.fillWidth: true
                            textFormat: Text.PlainText
                            text: viewerBack.text
                            font: viewerBack.font
                            elide: Text.ElideRight
                        }
                    }
                }

                // When and where, for everyone; the rest is behind Info (I).
                ColumnLayout {
                    id: viewerTitleBlock
                    readonly property var info: backend.info && backend.info.details.key === backend.viewerAsset.compositeKey
                        ? backend.info.details : ({})
                    Layout.fillWidth: true
                    Layout.preferredWidth: 0
                    spacing: 0

                    Label {
                        objectName: "viewerTitle"
                        text: viewerTitleBlock.info.place || viewerTitleBlock.info.dateText
                            || backend.viewerAsset.dateText || ""
                        font.bold: true
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    Label {
                        objectName: "viewerSubtitle"
                        readonly property var i: viewerTitleBlock.info
                        text: [i.place ? i.dateText : "", i.timeText].filter(p => !!p).join(" · ")
                        visible: text !== ""
                        font.pixelSize: 12
                        color: theme.colors.muted || theme.foreground
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                }

                // What to do with the photo, as icons (Q48); More holds the rest.
                RowLayout {
                    spacing: 4

                    IconButton {
                        glyphFamily: viewerPage.glyphFamily
                        id: viewerFavoriteButton
                        objectName: "viewerFavoriteButton"
                        visible: backend.favoriteTarget.available
                        enabled: backend.favoriteTarget.enabled
                        opacity: 1 // no blink while a change is on its way to iCloud
                        tintChecked: false // the filled heart says it
                        contentItem: Item {
                            HeartIcon {
                                anchors.centerIn: parent
                                filled: viewerFavoriteButton.checked
                            }
                        }
                        checked: !!backend.viewerAsset.isFavorite
                        focusPolicy: Qt.StrongFocus
                        tip: checked ? qsTr("Remove from Favorites") : qsTr("Add to Favorites")
                        Accessible.checkable: true
                        Accessible.checked: checked
                        ToolTip.text: tip + " (F)"
                        onClicked: backend.toggleFavorite()
                    }

                    IconButton {
                        glyphFamily: viewerPage.glyphFamily
                        objectName: "viewerCopyButton"
                        glyph: viewerPage.glyphCopy
                        tip: qsTr("Copy")
                        ToolTip.text: tip + " (Ctrl+C)"
                        onClicked: backend.copyAssetToClipboard(-1)
                    }

                    IconButton {
                        glyphFamily: viewerPage.glyphFamily
                        objectName: "viewerExportButton"
                        glyph: viewerPage.glyphExport
                        tip: qsTr("Export…")
                        ToolTip.text: tip + " (Ctrl+S)"
                        onClicked: backend.exporter?.openForViewer()
                    }

                    IconButton {
                        glyphFamily: viewerPage.glyphFamily
                        objectName: "viewerInfoButton"
                        glyph: viewerPage.glyphInfo
                        tip: backend.info?.open ? qsTr("Hide Info") : qsTr("Get Info")
                        ToolTip.text: tip + " (I)"
                        checked: Boolean(backend.info?.open)
                        onClicked: backend.info?.toggle()
                    }

                    IconButton {
                        glyphFamily: viewerPage.glyphFamily
                        id: viewerMoreButton
                        objectName: "viewerMoreButton"
                        glyph: viewerPage.glyphMore
                        tip: qsTr("More")
                        checked: viewerPage.moreMenuOpen
                        Accessible.expandable: true
                        Accessible.expanded: checked
                        onClicked: viewerPage.moreMenuToggled(viewerMoreButton)
                    }
                }
            }
        }

        // Viewer canvas. The still is a full-resolution pixel grid that fit, 100%
        // and wheel zoom share; a region decode replaces the scaled display image
        // once the gesture settles (#10).
        Item {
            id: viewerCanvas
            objectName: "viewerCanvas"
            focus: true
            Layout.fillWidth: true
            Layout.fillHeight: true
            Accessible.role: Accessible.Graphic
            Accessible.name: backend.viewerOpen && backend.viewerAsset.compositeKey
                ? viewerPage.tileAccessibleName(backend.viewerAsset, false) : ""

            Item {
                id: viewerZoom
                objectName: "viewerZoom"
                anchors.fill: parent
                anchors.margins: 16
                clip: true
                // A clip rarely has the still's exact shape, so the still would
                // frame it. Opacity, not visible: gestures stay live.
                opacity: viewerPage.activeVideoPlayer && viewerPage.activeVideoPlayer.showingFrame ? 0 : 1

                readonly property int contentW: {
                    const w = backend.viewerContentWidth
                    if (w > 0)
                        return w
                    const aw = backend.viewerAsset.width || 0
                    return aw > 0 ? aw : 1
                }
                readonly property int contentH: {
                    const h = backend.viewerContentHeight
                    if (h > 0)
                        return h
                    const ah = backend.viewerAsset.height || 0
                    return ah > 0 ? ah : 1
                }
                readonly property real dpr: Math.max(0.1, Screen.devicePixelRatio)
                readonly property real fitScale: (width < 2 || height < 2)
                                                 ? 1
                                                 : Math.min(width / contentW, height / contentH)
                readonly property real oneToOne: 1 / dpr
                readonly property real maxScale: Math.max(oneToOne * 8, fitScale * 4)
                readonly property real panStepX: Math.max(24, width * 0.15)
                readonly property real panStepY: Math.max(24, height * 0.15)
                property real zoomScale: 1
                property real originX: 0
                property real originY: 0
                property bool userZoomed: false
                property bool detailReady: false
                property int detailSlot: 0
                property string photoKey: backend.viewerOpen
                                          ? (backend.viewerAsset.compositeKey || "")
                                          : ""
                property int viewerImageRetryRev: 0
                property int viewerThumbRetryRev: 0

                readonly property bool needsFullRes: {
                    const a = backend.viewerAsset
                    if (!a || a.isEdited || a.isVideo)
                        return false
                    const dw = backend.viewerDisplayWidth
                    if (dw <= 0 || contentW <= 0)
                        return false
                    return zoomScale * dpr > (dw / contentW) * 1.05
                }

                onPhotoKeyChanged: {
                    viewerImageRetryRev = 0
                    viewerThumbRetryRev = 0
                    viewerThumb.loadedKey = ""
                    viewerImage.loadedKey = ""
                    resetToFit()
                }
                onWidthChanged: if (!userZoomed) resetToFit()
                onHeightChanged: if (!userZoomed) resetToFit()
                onContentWChanged: if (!userZoomed) resetToFit()
                onContentHChanged: if (!userZoomed) resetToFit()
                // Dimension handlers can run before this derived binding updates.
                // Refit again with the final scale after an async size/orientation probe.
                onFitScaleChanged: if (!userZoomed) resetToFit()
                Component.onCompleted: resetToFit()

                function clampPan() {
                    // An overflowing axis never shows a gap past the photo's edge, and a
                    // letterboxed one stays inside the viewport. Either way it is a clamp,
                    // not a recentre, so the point under the cursor holds while zooming in
                    // and an axis passes from letterboxed to overflowing without a jump.
                    const sw = contentW * zoomScale
                    const sh = contentH * zoomScale
                    originX = Math.min(Math.max(0, width - sw), Math.max(Math.min(0, width - sw), originX))
                    originY = Math.min(Math.max(0, height - sh), Math.max(Math.min(0, height - sh), originY))
                }

                function resetToFit() {
                    zoomAnim.stop()
                    applyFit()
                }

                function applyFit() {
                    userZoomed = false
                    zoomScale = fitScale
                    originX = (width - contentW * zoomScale) / 2
                    originY = (height - contentH * zoomScale) / 2
                    clearDetail()
                }

                function zoomAt(sx, sy, next, allowBelowFit) {
                    if (zoomScale <= 0)
                        zoomScale = fitScale
                    // A point in the letterbox is outside the photo. Zooming around it
                    // pushes the photo off screen, so clamp onto the photo first.
                    const imgLeft = originX
                    const imgTop = originY
                    const imgRight = originX + contentW * zoomScale
                    const imgBottom = originY + contentH * zoomScale
                    sx = Math.min(Math.max(sx, imgLeft), Math.max(imgLeft, imgRight - 1))
                    sy = Math.min(Math.max(sy, imgTop), Math.max(imgTop, imgBottom - 1))
                    const minScale = allowBelowFit ? Math.min(fitScale, oneToOne) : fitScale
                    next = Math.min(maxScale, Math.max(minScale, next))
                    if (!allowBelowFit && next <= fitScale * 1.001) {
                        applyFit()
                        return
                    }
                    const prev = zoomScale
                    const cx = (sx - originX) / prev
                    const cy = (sy - originY) / prev
                    const sw = contentW * next
                    const sh = contentH * next
                    let ox = sx - cx * next
                    let oy = sy - cy * next
                    // Zooming out stays anchored at the cursor only as far as the photo
                    // also closes in on centre in step with the scale, so it lands on
                    // the fitted position instead of snapping there.
                    if (next < prev && prev > fitScale) {
                        const t = Math.max(0, (next - fitScale) / (prev - fitScale))
                        const midX = (width - sw) / 2
                        const midY = (height - sh) / 2
                        const limX = Math.abs(originX - (width - contentW * prev) / 2) * t
                        const limY = Math.abs(originY - (height - contentH * prev) / 2) * t
                        ox = midX + Math.max(-limX, Math.min(limX, ox - midX))
                        oy = midY + Math.max(-limY, Math.min(limY, oy - midY))
                    }
                    zoomScale = next
                    originX = ox
                    originY = oy
                    // 100% of a photo smaller than the viewport is centered, not fitted.
                    if (allowBelowFit) {
                        if (sw <= width)
                            originX = (width - sw) / 2
                        if (sh <= height)
                            originY = (height - sh) / 2
                    }
                    clampPan()
                    userZoomed = zoomScale > fitScale * 1.01
                    if (userZoomed)
                        detailTimer.restart()
                    else
                        clearDetail()
                }

                // Wheel notches, keys and double-clicks glide to their scale. A step
                // that lands mid-glide retargets it from the scale it was heading to,
                // so a fast flick zooms as far as its notches add up to, smoothly.
                property real animScale: 1
                property real animX: 0
                property real animY: 0
                property bool animBelowFit: false
                readonly property bool zoomAnimating: zoomAnim.running
                readonly property real targetScale: zoomAnim.running ? zoomAnim.to : zoomScale

                NumberAnimation {
                    id: zoomAnim
                    target: viewerZoom
                    property: "animScale"
                    duration: 140
                    easing.type: Easing.OutCubic
                }
                onAnimScaleChanged: if (zoomAnim.running)
                    zoomAt(animX, animY, animScale, animBelowFit)

                function glideTo(sx, sy, next, allowBelowFit) {
                    const minScale = allowBelowFit ? Math.min(fitScale, oneToOne) : fitScale
                    next = Math.min(maxScale, Math.max(minScale, next))
                    zoomAnim.stop()
                    if (Math.abs(next - zoomScale) < 1e-6) {
                        zoomAt(sx, sy, next, allowBelowFit)
                        return
                    }
                    animX = sx
                    animY = sy
                    animBelowFit = allowBelowFit
                    animScale = zoomScale
                    zoomAnim.from = zoomScale
                    zoomAnim.to = next
                    zoomAnim.start()
                }

                function zoomBy(factor) {
                    glideTo(width / 2, height / 2, targetScale * factor, false)
                }

                function zoomIn() { zoomBy(1.25) }
                function zoomOut() { zoomBy(1 / 1.25) }
                function zoomActual() { glideTo(width / 2, height / 2, oneToOne, true) }
                function zoomToFit() { glideTo(width / 2, height / 2, fitScale, false) }

                function toggleAt(sx, sy) {
                    if (userZoomed)
                        glideTo(sx, sy, fitScale, false)
                    else
                        glideTo(sx, sy, oneToOne, true)
                }

                function panBy(dx, dy) {
                    if (!userZoomed)
                        return
                    if (contentW * zoomScale > width + 0.5)
                        originX += dx
                    if (contentH * zoomScale > height + 0.5)
                        originY += dy
                    clampPan()
                    scheduleDetail()
                }

                function scheduleDetail() {
                    detailTimer.restart()
                }

                // The visible part of the photo in content pixels, widened to whole
                // pixels of the file the region is decoded from (tierW x tierH), so the
                // decoded image lines up exactly with the base image under it.
                function visibleRect(tierW, tierH) {
                    const kx = tierW / contentW
                    const ky = tierH / contentH
                    const x0 = Math.max(0, Math.floor(-originX / zoomScale * kx))
                    const y0 = Math.max(0, Math.floor(-originY / zoomScale * ky))
                    const x1 = Math.min(tierW, Math.ceil((width - originX) / zoomScale * kx))
                    const y1 = Math.min(tierH, Math.ceil((height - originY) / zoomScale * ky))
                    return { x: x0 / kx, y: y0 / ky,
                             w: Math.max(0, x1 - x0) / kx, h: Math.max(0, y1 - y0) / ky }
                }

                function regionUrl(tier, rect) {
                    const key = backend.viewerAsset.compositeKey || ""
                    if (!key)
                        return ""
                    return "image://chitra/region/" + encodeURIComponent(key)
                        + "?s=" + tier
                        + "&x=" + (rect.x / contentW).toFixed(7)
                        + "&y=" + (rect.y / contentH).toFixed(7)
                        + "&w=" + (rect.w / contentW).toFixed(7)
                        + "&h=" + (rect.h / contentH).toFixed(7)
                }

                function clearDetail() {
                    detailReady = false
                    detailA.source = ""
                    detailB.source = ""
                    detailA.wanted = ""
                    detailB.wanted = ""
                }

                function publishDetail() {
                    if (!backend.viewerOpen || !userZoomed || viewerPage.viewerIsVideo) {
                        clearDetail()
                        return
                    }
                    if (needsFullRes && !backend.viewerOriginalReady && !backend.viewerOriginalFailed)
                        backend.requestViewerOriginal()
                    const tier = (needsFullRes && backend.viewerOriginalReady) ? "original" : "display"
                    const original = tier === "original" || backend.viewerDisplayWidth <= 0
                    const rect = visibleRect(original ? contentW : backend.viewerDisplayWidth,
                                             original ? contentH : backend.viewerDisplayHeight)
                    if (rect.w < 1 || rect.h < 1)
                        return
                    const url = regionUrl(tier, rect)
                    const out = Qt.size(
                        Math.max(1, Math.ceil(rect.w * zoomScale * dpr)),
                        Math.max(1, Math.ceil(rect.h * zoomScale * dpr)))
                    // Already showing exactly this region.
                    const showingA = detailSlot === 0 && String(detailA.source) === url
                            && detailA.status === Image.Ready
                            && detailA.outSize.width === out.width && detailA.outSize.height === out.height
                    const showingB = detailSlot === 1 && String(detailB.source) === url
                            && detailB.status === Image.Ready
                            && detailB.outSize.width === out.width && detailB.outSize.height === out.height
                    if (detailReady && (showingA || showingB))
                        return
                    // The hidden buffer loads the new region; the other stays up until it is ready.
                    if (detailSlot === 0)
                        loadDetail(detailB, 1, url, rect, out)
                    else
                        loadDetail(detailA, 0, url, rect, out)
                }

                function loadDetail(img, slotIndex, url, rect, out) {
                    img.cx = rect.x
                    img.cy = rect.y
                    img.cw = rect.w
                    img.ch = rect.h
                    img.outSize = out
                    if (String(img.source) === url && img.status === Image.Ready) {
                        detailSlot = slotIndex
                        detailReady = true
                        return
                    }
                    img.wanted = url
                    img.source = url
                }

                Connections {
                    target: backend
                    function onViewerOriginalChanged() {
                        if (viewerZoom.userZoomed && backend.viewerOriginalReady)
                            viewerZoom.scheduleDetail()
                    }
                }

                function noteDetailReady(slotIndex) {
                    const readyA = slotIndex === 0 && detailA.status === Image.Ready
                            && detailA.wanted !== "" && String(detailA.source) === detailA.wanted
                    const readyB = slotIndex === 1 && detailB.status === Image.Ready
                            && detailB.wanted !== "" && String(detailB.source) === detailB.wanted
                    if (!readyA && !readyB)
                        return
                    detailSlot = slotIndex
                    detailReady = true
                    // Free the slot that was showing: two screen-sized detail
                    // images would double the zoom's memory (#10).
                    if (slotIndex === 0) {
                        detailB.wanted = ""
                        detailB.source = ""
                    } else {
                        detailA.wanted = ""
                        detailA.source = ""
                    }
                }

                Timer {
                    id: detailTimer
                    objectName: "viewerDetailTimer"
                    interval: 90
                    repeat: false
                    onTriggered: viewerZoom.publishDetail()
                }

                Image {
                    id: viewerThumb
                    objectName: "viewerThumb"
                    property string loadedKey: ""
                    readonly property url expectedSource: backend.viewerOpen && !backend.slideshowRunning && backend.viewerAsset.thumbUrl
                            ? (backend.viewerAsset.thumbUrl
                               + (viewerZoom.viewerThumbRetryRev > 0 ? "&v=" + viewerZoom.viewerThumbRetryRev : ""))
                            : ""
                    x: viewerZoom.originX
                    y: viewerZoom.originY
                    width: viewerZoom.contentW
                    height: viewerZoom.contentH
                    scale: viewerZoom.zoomScale
                    transformOrigin: Item.TopLeft
                    visible: backend.viewerOpen && !viewerImage.showingCurrent
                             && loadedKey !== "" && loadedKey === viewerZoom.photoKey
                    asynchronous: true
                    cache: false
                    fillMode: Image.PreserveAspectFit
                    source: expectedSource
                    onStatusChanged: {
                        if (status === Image.Ready && expectedSource.toString() !== ""
                                && source.toString() === expectedSource.toString()
                                && viewerZoom.photoKey !== "")
                            loadedKey = viewerZoom.photoKey
                        else if (status === Image.Error || status === Image.Null)
                            loadedKey = ""
                    }
                }

                Image {
                    id: viewerImage
                    objectName: "viewerImage"
                    property string loadedKey: ""
                    // A slideshow draws the photo itself: don't decode it twice.
                    readonly property url expectedSource: backend.viewerOpen && !backend.slideshowRunning && backend.viewerAsset.displayUrl
                            ? (backend.viewerAsset.displayUrl
                               + (viewerZoom.viewerImageRetryRev > 0 ? "&v=" + viewerZoom.viewerImageRetryRev : ""))
                            : ""
                    readonly property bool showingCurrent: backend.viewerOpen
                            && loadedKey !== "" && loadedKey === viewerZoom.photoKey
                            && status !== Image.Error
                    x: viewerZoom.originX
                    y: viewerZoom.originY
                    width: viewerZoom.contentW
                    height: viewerZoom.contentH
                    scale: viewerZoom.zoomScale
                    transformOrigin: Item.TopLeft
                    visible: showingCurrent
                    asynchronous: true
                    cache: false
                    fillMode: Image.PreserveAspectFit
                    source: expectedSource
                    sourceSize: Qt.size(
                        Math.max(1, Math.ceil(viewerZoom.width * viewerZoom.dpr)),
                        Math.max(1, Math.ceil(viewerZoom.height * viewerZoom.dpr))
                    )
                    onStatusChanged: {
                        if (status === Image.Ready && expectedSource.toString() !== ""
                                && source.toString() === expectedSource.toString()
                                && viewerZoom.photoKey !== "")
                            loadedKey = viewerZoom.photoKey
                        else if (status === Image.Error || status === Image.Null)
                            loadedKey = ""
                    }
                }

                Image {
                    id: detailA
                    objectName: "viewerDetailA"
                    property real cx: 0
                    property real cy: 0
                    property real cw: 0
                    property real ch: 0
                    property string wanted: ""
                    property size outSize: Qt.size(1, 1)
                    asynchronous: true
                    cache: false
                    fillMode: Image.Stretch
                    z: 1
                    x: viewerZoom.originX + cx * viewerZoom.zoomScale
                    y: viewerZoom.originY + cy * viewerZoom.zoomScale
                    width: Math.max(1, cw * viewerZoom.zoomScale)
                    height: Math.max(1, ch * viewerZoom.zoomScale)
                    sourceSize: outSize
                    visible: viewerZoom.detailSlot === 0 && status === Image.Ready && wanted !== ""
                    onStatusChanged: viewerZoom.noteDetailReady(0)
                }
                Image {
                    id: detailB
                    objectName: "viewerDetailB"
                    property real cx: 0
                    property real cy: 0
                    property real cw: 0
                    property real ch: 0
                    property string wanted: ""
                    property size outSize: Qt.size(1, 1)
                    asynchronous: true
                    cache: false
                    fillMode: Image.Stretch
                    z: 1
                    x: viewerZoom.originX + cx * viewerZoom.zoomScale
                    y: viewerZoom.originY + cy * viewerZoom.zoomScale
                    width: Math.max(1, cw * viewerZoom.zoomScale)
                    height: Math.max(1, ch * viewerZoom.zoomScale)
                    sourceSize: outSize
                    visible: viewerZoom.detailSlot === 1 && status === Image.Ready && wanted !== ""
                    onStatusChanged: viewerZoom.noteDetailReady(1)
                }

                // The face of the person pointed at in the Info panel. Its box is of the picture the index looked at, so
                // it is left out over one of another shape, and while a video or clip plays.
                Loader {
                    id: faceOutline
                    objectName: "viewerFaceOutline"
                    readonly property var person: viewerPage.litPerson
                    active: Boolean(person) && person.key === viewerZoom.photoKey && !viewerPage.viewerIsVideo
                            && !backend.viewerLivePlaying && !backend.slideshowRunning
                            && (viewerImage.showingCurrent || viewerThumb.visible)
                            && Math.abs(person.aspect * viewerZoom.contentH / viewerZoom.contentW - 1) < 0.03
                    z: 3
                    x: person ? viewerZoom.originX + person.box.x * viewerZoom.contentW * viewerZoom.zoomScale : 0
                    y: person ? viewerZoom.originY + person.box.y * viewerZoom.contentH * viewerZoom.zoomScale : 0
                    width: person ? person.box.width * viewerZoom.contentW * viewerZoom.zoomScale : 0
                    height: person ? person.box.height * viewerZoom.contentH * viewerZoom.zoomScale : 0
                    sourceComponent: Item {
                        Rectangle { // against a photo of the accent's color
                            anchors.fill: parent
                            anchors.margins: -3
                            color: "transparent"
                            radius: Math.min(9, theme.radius)
                            border.width: 4
                            border.color: theme.background
                        }
                        Rectangle {
                            anchors.fill: parent
                            anchors.margins: -2
                            color: "transparent"
                            radius: Math.min(8, theme.radius)
                            border.width: 2
                            border.color: theme.accent
                        }
                        Rectangle {
                            objectName: "viewerFaceName"
                            // Beneath the face, or above where that is out of view.
                            readonly property bool under: faceOutline.y + faceOutline.height + height + 8 <= viewerZoom.height
                            width: Math.min(viewerZoom.width, faceName.implicitWidth + 16)
                            height: 24
                            x: Math.max(-faceOutline.x, Math.min(viewerZoom.width - faceOutline.x - width, (parent.width - width) / 2))
                            y: under ? parent.height + 6 : -height - 6
                            radius: Math.min(6, theme.radius)
                            color: theme.colors.lighter_background || theme.background
                            border.width: 1
                            border.color: theme.colors.selection || theme.accent
                            Label {
                                id: faceName
                                anchors.fill: parent
                                anchors.leftMargin: 8
                                anchors.rightMargin: 8
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                                textFormat: Text.PlainText
                                text: faceOutline.person?.name ?? ""
                                font.pixelSize: 12
                                color: theme.foreground
                                elide: Text.ElideRight
                            }
                        }
                    }
                }

                Rectangle {
                    objectName: "viewerZoomLabel"
                    visible: viewerZoom.userZoomed
                    anchors.horizontalCenter: parent.horizontalCenter
                    anchors.bottom: parent.bottom
                    anchors.bottomMargin: 8
                    z: 4
                    width: zoomPct.implicitWidth + 16
                    height: 26
                    radius: Math.min(8, theme.radius)
                    color: theme.colors.lighter_background || theme.background
                    border.width: 1
                    border.color: theme.colors.selection || theme.accent
                    Label {
                        id: zoomPct
                        anchors.centerIn: parent
                        font.pixelSize: 12
                        color: theme.foreground
                        //: Viewer zoom level, e.g. "150%"
                        text: qsTr("%1%").arg(Math.round(viewerZoom.zoomScale / viewerZoom.oneToOne * 100))
                    }
                }

                // MouseArea, not WheelHandler: the handler's event position is not in
                // this item's coordinates, so the point under the cursor would drift.
                MouseArea {
                    objectName: "viewerWheel"
                    anchors.fill: parent
                    acceptedButtons: Qt.NoButton
                    enabled: backend.viewerOpen && !viewerPage.viewerIsVideo
                    onWheel: function(wheel) {
                        // A Wayland wheel notch also carries a small pixelDelta (~15 px), so
                        // tell a touchpad by its scroll phase, as WheelScroller does.
                        let factor = 1
                        if (wheel.phase !== Qt.NoScrollPhase && wheel.pixelDelta.y !== 0)
                            factor = Math.pow(1.0018, wheel.pixelDelta.y)
                        else if (wheel.phase === Qt.NoScrollPhase && wheel.angleDelta.y !== 0)
                            factor = Math.pow(1.25, wheel.angleDelta.y / 120)
                        else
                            return
                        // A touchpad streams many small steps: follow it directly. A
                        // mouse notch glides, adding up with notches still in flight.
                        if (factor !== 1 && wheel.phase !== Qt.NoScrollPhase) {
                            zoomAnim.stop()
                            viewerZoom.zoomAt(wheel.x, wheel.y, viewerZoom.zoomScale * factor, false)
                        } else {
                            viewerZoom.glideTo(wheel.x, wheel.y, viewerZoom.targetScale * factor, false)
                        }
                        wheel.accepted = true
                    }
                }

                TapHandler {
                    enabled: backend.viewerOpen && !viewerPage.viewerIsVideo
                    acceptedButtons: Qt.LeftButton
                    onDoubleTapped: function(eventPoint) {
                        viewerZoom.toggleAt(eventPoint.position.x, eventPoint.position.y)
                    }
                }

                FingerPinchHandler {
                    id: viewerPinch
                    enabled: backend.viewerOpen && !viewerPage.viewerIsVideo
                    property real startScale: 1
                    onActiveChanged: {
                        if (active) {
                            zoomAnim.stop()
                            startScale = viewerZoom.zoomScale
                        }
                        else
                            viewerZoom.scheduleDetail()
                    }
                    onFingerScaleChanged: {
                        if (active)
                            viewerZoom.zoomAt(centroid.position.x, centroid.position.y,
                                              startScale * fingerScale, false)
                    }
                }
            }

            // Lazy-loaded QtMultimedia video / Live Photo player (zero startup/idle cost).
            Loader {
                id: videoPlayerLoader
                objectName: "videoPlayerLoader"
                anchors.fill: parent
                anchors.margins: 16
                active: backend.viewerOpen
                        && backend.viewerMediaUrl !== ""
                        && (viewerPage.viewerIsVideo || (viewerPage.viewerIsLivePhoto && backend.viewerLivePlaying))
                source: "qrc:/VideoPlayerView.qml"
                onStatusChanged: {
                    if (status === Loader.Error)
                        backend.reportPlaybackError("")
                }
                onLoaded: {
                    const p = viewerPage.activeVideoPlayer
                    if (!p)
                        return
                    viewerPage.sampleVideoMute(true)
                    p.mediaSource = Qt.binding(() => backend.viewerMediaUrl)
                    p.livePhotoMode = Qt.binding(() => viewerPage.viewerIsLivePhoto)
                    p.muted = Qt.binding(() => viewerPage.videoMuted)
                    p.surfaceColor = Qt.binding(() => theme.colors.lighter_background || theme.background)
                    p.foregroundColor = Qt.binding(() => theme.foreground)
                    p.accentColor = Qt.binding(() => theme.accent)
                    p.accentForegroundColor = Qt.binding(() => theme.accentForeground)
                    p.mutedColor = Qt.binding(() => theme.colors.muted || theme.foreground)
                    p.borderColor = Qt.binding(() => theme.colors.selection || theme.foreground)
                    p.cornerRadius = Qt.binding(() => theme.radius)
                    p.surfaceScale = Qt.binding(() => viewerPage.surfaceScale)
                    p.livePlaybackFinished.connect(() => backend.stopLivePhotoPlayback())
                    p.livePlaybackFailed.connect(err => backend.reportPlaybackError(err))
                    p.playbackFailed.connect(() => backend.fallbackViewerStream())
                    p.muteRequested.connect(m => { viewerPage.setVideoMuted(m) })
                }
            }

            // Press-and-hold anywhere on a Live Photo still to play its motion clip.
            MouseArea {
                id: viewerLiveHoldArea
                objectName: "viewerLiveHoldArea"
                anchors.fill: parent
                enabled: viewerPage.viewerIsLivePhoto && !viewerZoom.userZoomed
                pressAndHoldInterval: 220
                property bool holdingLive: false
                onPressAndHold: {
                    holdingLive = true
                    backend.startLivePhotoPlayback()
                }
                onReleased: {
                    if (holdingLive) {
                        holdingLive = false
                        backend.stopLivePhotoPlayback()
                    }
                }
                onCanceled: {
                    if (holdingLive) {
                        holdingLive = false
                        backend.stopLivePhotoPlayback()
                    }
                }
            }

            // Right-click anywhere in the viewer canvas opens the photo context menu.
            // Only accepts RightButton so left-button zoom, pan, Live Photo hold, and video clicks pass through.
            MouseArea {
                id: viewerContextArea
                objectName: "viewerContextArea"
                anchors.fill: parent
                z: 4
                acceptedButtons: Qt.RightButton
                enabled: backend.viewerOpen
                onPressed: function(mouse) {
                    if (mouse.button === Qt.RightButton) {
                        const pos = mapToItem(null, mouse.x, mouse.y)
                        viewerPage.contextMenuRequested(pos.x, pos.y, false)
                        mouse.accepted = true
                    }
                }
            }

            // Interactive Live Photo badge in the viewer corner (click or Shift+Space to play).
            Button {
                id: viewerLiveBtn
                objectName: "viewerLiveButton"
                visible: viewerPage.viewerIsLivePhoto
                anchors.top: parent.top
                anchors.left: parent.left
                anchors.margins: 24
                z: 5
                implicitHeight: 30
                leftPadding: 10
                rightPadding: 10
                focusPolicy: Qt.NoFocus
                Accessible.role: Accessible.Button
                Accessible.name: backend.viewerLivePlaying
                                 ? qsTr("Stop Live Photo")
                                 : qsTr("Play Live Photo")
                onClicked: backend.toggleLivePhotoPlayback()
                background: Rectangle {
                    radius: Math.min(height / 2, theme.radius)
                    color: backend.viewerLivePlaying
                           ? theme.accent
                           : (viewerLiveBtn.hovered ? "#B3000000" : viewerPage.badgeFill)
                }
                contentItem: Label {
                    text: qsTr("LIVE")
                    font.pixelSize: 11
                    font.bold: true
                    color: backend.viewerLivePlaying ? theme.accentForeground : "#FFFFFF"
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
            }

            // Quiet bottom-trailing corner status for all viewer loading, buffering,
            // full-resolution and error states (Q25 / #177). At most one status is shown.
            Rectangle {
                id: viewerMediaStatusPill
                objectName: "viewerMediaStatusPill"

                readonly property string currentKey: viewerZoom.photoKey
                readonly property bool videoPlaybackErrored: viewerPage.viewerIsVideo && !viewerPage.viewerIsLivePhoto
                    && Boolean(viewerPage.activeVideoPlayer) && viewerPage.activeVideoPlayer.hasError
                readonly property bool videoBufferingActive: viewerPage.viewerIsVideo && !viewerPage.viewerIsLivePhoto
                    && Boolean(viewerPage.activeVideoPlayer) && viewerPage.activeVideoPlayer.showBuffering
                    && !viewerPage.activeVideoPlayer.hasError
                readonly property bool originalLoadingActive: !viewerPage.viewerIsVideo
                    && viewerZoom.userZoomed && viewerZoom.needsFullRes
                    && backend.viewerOriginalLoading
                readonly property bool photoLoadingActive: !viewerPage.viewerIsVideo
                    && viewerImage.status === Image.Loading && !viewerImage.showingCurrent
                readonly property bool photoErrorActive: !viewerPage.viewerIsVideo
                    && viewerImage.status === Image.Error

                readonly property string rawState: {
                    if (!backend.viewerOpen || currentKey === "")
                        return ""
                    if ((viewerPage.viewerIsVideo || viewerPage.viewerIsLivePhoto) && !backend.viewerMediaLoading
                            && backend.viewerMediaError !== "")
                        return "media_error"
                    if (videoPlaybackErrored)
                        return "playback_error"
                    if (photoErrorActive)
                        return "photo_error"
                    if ((viewerPage.viewerIsVideo || viewerPage.viewerIsLivePhoto) && backend.viewerMediaLoading)
                        return "media_loading"
                    if (videoBufferingActive)
                        return "video_buffering"
                    if (originalLoadingActive)
                        return "original_loading"
                    if (photoLoadingActive)
                        return "photo_loading"
                    return ""
                }

                readonly property bool isImmediateState: rawState === "media_error"
                    || rawState === "playback_error" || rawState === "photo_error"
                    || rawState === "video_buffering"
                readonly property bool isTransientState: rawState === "media_loading"
                    || rawState === "original_loading" || rawState === "photo_loading"

                property string graceKey: ""
                property string graceState: ""
                property bool graceReady: false

                function syncGrace() {
                    const transient = rawState === "media_loading"
                        || rawState === "original_loading" || rawState === "photo_loading"
                    if (!backend.viewerOpen || currentKey === "" || !transient) {
                        viewerStatusGraceTimer.stop()
                        graceKey = ""
                        graceState = ""
                        graceReady = false
                        return
                    }
                    if (graceKey === currentKey && graceState === rawState)
                        return
                    viewerStatusGraceTimer.stop()
                    graceKey = currentKey
                    graceState = rawState
                    graceReady = false
                    viewerStatusGraceTimer.restart()
                }

                onCurrentKeyChanged: syncGrace()
                onRawStateChanged: syncGrace()
                onIsTransientStateChanged: syncGrace()

                Connections {
                    target: backend
                    function onViewerChanged() {
                        viewerMediaStatusPill.syncGrace()
                    }
                }

                Timer {
                    id: viewerStatusGraceTimer
                    objectName: "viewerStatusGraceTimer"
                    interval: 300
                    repeat: false
                    onTriggered: {
                        if (backend.viewerOpen
                                && viewerMediaStatusPill.currentKey !== ""
                                && viewerMediaStatusPill.currentKey === viewerMediaStatusPill.graceKey
                                && viewerMediaStatusPill.rawState === viewerMediaStatusPill.graceState
                                && viewerMediaStatusPill.isTransientState) {
                            viewerMediaStatusPill.graceReady = true
                        }
                    }
                }

                readonly property string visibleState: {
                    if (!backend.viewerOpen || currentKey === "")
                        return ""
                    if (isImmediateState)
                        return rawState
                    if (isTransientState && graceReady && graceKey === currentKey && graceState === rawState)
                        return rawState
                    return ""
                }
                readonly property bool isError: visibleState === "media_error"
                    || visibleState === "playback_error" || visibleState === "photo_error"
                readonly property bool isLoading: visibleState === "media_loading"
                    || visibleState === "video_buffering" || visibleState === "original_loading"
                    || visibleState === "photo_loading"
                readonly property bool canRetry: isError

                readonly property string accessibleStateText: {
                    const _lang = translator.language
                    switch (visibleState) {
                    case "media_error":
                        return backend.viewerMediaError !== "" ? backend.viewerMediaError : qsTr("Couldn’t load this video.")
                    case "playback_error":
                        return (viewerPage.activeVideoPlayer && viewerPage.activeVideoPlayer.playbackError !== "")
                               ? qsTr("Couldn’t play this video. %1").arg(viewerPage.activeVideoPlayer.playbackError)
                               : qsTr("Couldn’t play this video.")
                    case "photo_error":
                        return backend.viewerImageError !== "" ? backend.viewerImageError : qsTr("Couldn’t load this photo.")
                    case "media_loading":
                        return viewerPage.viewerIsLivePhoto ? qsTr("Loading Live Photo…") : qsTr("Downloading video…")
                    case "video_buffering":
                        return qsTr("Buffering…")
                    case "original_loading":
                        return qsTr("Loading full resolution…")
                    case "photo_loading":
                        return qsTr("Loading photo…")
                    default:
                        return ""
                    }
                }

                function retryCurrent() {
                    if (visibleState === "photo_error") {
                        backend.clearViewerImageError()
                        viewerZoom.viewerImageRetryRev += 1
                        if (viewerThumb.status === Image.Error)
                            viewerZoom.viewerThumbRetryRev += 1
                    } else if (visibleState === "media_error" || visibleState === "playback_error") {
                        backend.retryViewerMedia()
                    }
                }

                onVisibleStateChanged: {
                    if (visibleState !== "" && accessibleStateText !== "")
                        Accessible.announce(accessibleStateText, Accessible.Polite)
                }

                visible: visibleState !== ""
                anchors.right: parent.right
                anchors.rightMargin: 16
                anchors.bottom: parent.bottom
                anchors.bottomMargin: viewerPage.viewerIsVideo
                                      ? Math.round(90 + (viewerPage.surfaceScale - 1.0) * 18)
                                      : (viewerZoom.userZoomed && width > Math.max(0, (viewerCanvas.width - 96) / 2)
                                         ? 58 : 16)
                z: 6
                readonly property real maxStatusWidth: Math.max(120, Math.min(400, viewerCanvas.width - 32))
                width: Math.min(maxStatusWidth, Math.ceil(mediaStatusRow.implicitWidth + 20))
                height: Math.max(32, Math.ceil(mediaStatusRow.implicitHeight + 12))
                radius: Math.min(10, theme.radius)
                color: theme.colors.lighter_background || theme.background
                border.width: 1
                border.color: isError
                              ? (theme.colors.red || theme.accent)
                              : (theme.colors.selection || theme.accent)
                Accessible.role: Accessible.StatusBar
                Accessible.name: accessibleStateText

                RowLayout {
                    id: mediaStatusRow
                    anchors.fill: parent
                    anchors.leftMargin: 10
                    anchors.rightMargin: 10
                    anchors.topMargin: 6
                    anchors.bottomMargin: 6
                    spacing: 8

                    BusyIndicator {
                        id: viewerMediaSpinner
                        objectName: "viewerMediaSpinner"
                        visible: viewerMediaStatusPill.isLoading
                        running: viewerMediaStatusPill.visible && viewerMediaStatusPill.isLoading
                        padding: 0
                        implicitWidth: 16
                        implicitHeight: 16
                        Layout.preferredWidth: 16
                        Layout.preferredHeight: 16
                        Layout.alignment: Qt.AlignVCenter
                    }

                    Label {
                        id: viewerMediaStatusLabel
                        objectName: "viewerMediaStatusLabel"
                        Layout.fillWidth: true
                        Layout.alignment: Qt.AlignVCenter
                        font.pixelSize: 12
                        textFormat: Text.PlainText
                        wrapMode: viewerMediaStatusPill.isError ? Text.Wrap : Text.NoWrap
                        maximumLineCount: viewerMediaStatusPill.isError ? 3 : 1
                        elide: Text.ElideRight
                        color: viewerMediaStatusPill.isError
                               ? (theme.light
                                  ? Qt.darker(theme.colors.red || theme.foreground, 1.5)
                                  : (theme.colors.red || theme.foreground))
                               : theme.foreground
                        text: {
                            const _lang = translator.language
                            if (viewerMediaStatusPill.visibleState === "media_loading" && !viewerPage.viewerIsLivePhoto) {
                                if (backend.viewerMediaTotalMb > 0.05) {
                                    return qsTr("Downloading video… %1 / %2 MB")
                                        .arg(backend.viewerMediaReceivedMb.toLocaleString(Qt.locale(), 'f', 1))
                                        .arg(backend.viewerMediaTotalMb.toLocaleString(Qt.locale(), 'f', 1))
                                }
                                if (backend.viewerMediaReceivedMb > 0.05) {
                                    return qsTr("Downloading video… %1 MB")
                                        .arg(backend.viewerMediaReceivedMb.toLocaleString(Qt.locale(), 'f', 1))
                                }
                            }
                            return viewerMediaStatusPill.accessibleStateText
                        }
                    }

                    SecondaryButton {
                        id: viewerMediaRetryButton
                        objectName: "viewerMediaRetryButton"
                        visible: viewerMediaStatusPill.canRetry
                        Layout.alignment: Qt.AlignVCenter
                        implicitHeight: 26
                        leftPadding: 10
                        rightPadding: 10
                        font.pixelSize: 12
                        focusPolicy: Qt.TabFocus
                        Accessible.role: Accessible.Button
                        Accessible.name: qsTr("Retry")
                        text: qsTr("Retry")
                        Keys.onReturnPressed: clicked()
                        Keys.onEnterPressed: clicked()
                        onVisibleChanged: {
                            if (!visible && activeFocus && backend.viewerOpen)
                                viewerCanvas.forceActiveFocus(Qt.TabFocusReason)
                        }
                        onClicked: viewerMediaStatusPill.retryCurrent()
                    }
                }
            }

            DragHandler {
                id: viewerDrag
                target: null
                property point dragLast: Qt.point(0, 0)
                property bool draggingOut: false
                onActiveChanged: {
                    if (active) {
                        dragLast = centroid.scenePosition
                        draggingOut = !viewerZoom.userZoomed
                        if (draggingOut) {
                            backend.beginDragOut(-1, theme.accent, theme.accentForeground)
                            viewerPage.dragGhost.begin(backend.viewerAsset.thumbUrl || "", centroid.scenePosition)
                        }
                    } else {
                        if (!draggingOut && viewerZoom.userZoomed) {
                            viewerZoom.scheduleDetail()
                        }
                    }
                }
                // Not when active ends: that comes before canceled, too.
                onCanceled: viewerPage.dropArea.release(true)
                onGrabChanged: (transition, point) => {
                    if (transition === PointerDevice.UngrabExclusive) // also when the window loses the keyboard focus
                        viewerPage.dropArea.release(point.state !== EventPoint.Released, point.scenePosition)
                }
                onCentroidChanged: {
                    if (!active)
                        return
                    const p = centroid.scenePosition
                    if (viewerZoom.userZoomed)
                        viewerZoom.panBy(p.x - dragLast.x, p.y - dragLast.y)
                    else if (draggingOut)
                        viewerPage.dragGhost.moveTo(p)
                    dragLast = p
                }
            }

            Button {
                id: prevBtn
                objectName: "viewerPrevButton"
                anchors.left: parent.left
                anchors.verticalCenter: parent.verticalCenter
                anchors.leftMargin: 16
                visible: backend.viewerIndex > 0
                width: Math.round(40 + (viewerPage.surfaceScale - 1.0) * 23)
                height: width
                padding: 0
                leftPadding: 0
                rightPadding: 0
                topPadding: 0
                bottomPadding: 0
                topInset: 0
                bottomInset: 0
                text: "‹"
                focusPolicy: Qt.NoFocus
                onClicked: backend.stepViewer(-1)
                background: Rectangle {
                    radius: width / 2
                    color: "#88000000"
                }
                contentItem: Label {
                    text: prevBtn.text
                    font.pixelSize: Math.round(22 + (viewerPage.surfaceScale - 1.0) * 10)
                    color: "#FFFFFF"
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
            }

            Button {
                id: nextBtn
                objectName: "viewerNextButton"
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                anchors.rightMargin: 16
                visible: backend.viewerIndex >= 0 && backend.viewerIndex < backend.viewerTotalCount - 1
                width: Math.round(40 + (viewerPage.surfaceScale - 1.0) * 23)
                height: width
                padding: 0
                leftPadding: 0
                rightPadding: 0
                topPadding: 0
                bottomPadding: 0
                topInset: 0
                bottomInset: 0
                text: "›"
                focusPolicy: Qt.NoFocus
                onClicked: backend.stepViewer(1)
                background: Rectangle {
                    radius: width / 2
                    color: "#88000000"
                }
                contentItem: Label {
                    text: nextBtn.text
                    font.pixelSize: Math.round(22 + (viewerPage.surfaceScale - 1.0) * 10)
                    color: "#FFFFFF"
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
            }
        }
    }
}

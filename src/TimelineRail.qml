pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// Right-edge all-in-one-page timeline navigator.
// Fits every year in the catalog vertically with zero rail scrolling, and lets the user
// switch between Elastic Fisheye Ribbon (default) and 2D Year x Month Heatmap Matrix.
// When too many populated years compete for the rail's height, older/inactive decades
// collapse into decade bands while the active decade stays unpacked for direct year/month access.
FocusScope {
    id: root
    objectName: "scrubberRail"

    required property var yearBuckets
    required property int activeYear
    required property int activeMonth
    required property string timelineStyle
    required property bool heatmapPinned
    required property string granularity
    required property bool rightToLeft
    required property var themeObj
    required property string languageKey
    property bool photosOnly: false
    property real surfaceScale: 1.0
    // The photos near a searched town, which aren't by date: a last stop below the years (#915). 0: no such stop.
    property string nearbyTitle: ""
    property int nearbyCount: 0
    readonly property bool nearbyActive: activeYear < 0

    signal jumpToYearMonthRequested(int year, int month, string label)
    signal jumpToYearRequested(int year)
    signal jumpToNearbyRequested()
    signal toggleStyleRequested()
    signal toggleHeatmapPinnedRequested()

    readonly property bool isHeatmap: timelineStyle === "heatmap"
    readonly property int ribbonWidth: Math.round(76 * (1 + (surfaceScale - 1) * 0.65))
    readonly property int heatmapCompactWidth: Math.round(58 * (1 + (surfaceScale - 1) * 0.5))
    readonly property int heatmapExpandedWidth: Math.round(178 * (1 + (surfaceScale - 1) * 0.75))
    readonly property int hmYearColW: Math.round(32 * (1 + (surfaceScale - 1) * 0.35))
    readonly property int yearLabelPx: Math.round(10 * (1 + (surfaceScale - 1) * 0.35))
    readonly property int monthLabelPx: Math.round(9 * (1 + (surfaceScale - 1) * 0.35))
    readonly property int restingWidth: isHeatmap ? (heatmapPinned ? heatmapExpandedWidth : heatmapCompactWidth) : ribbonWidth
    width: restingWidth

    property int expandedYear: -1
    property int selectedDecade: -1
    property bool jumpInFlight: false
    property int pendingFocusDecade: -1
    // Set while a catalog or layout refresh re-reads the viewport date: only navigation releases a selection.
    property bool passiveRefresh: false
    property int focusGeneration: 0
    property bool fisheyeDragging: false
    property bool heatmapDragging: false
    property bool heatmapPeekHovered: false

    // Floating callout state (shown on hover/scrub beside the rail)
    property bool calloutVisible: false
    property real calloutY: 0
    property string calloutDate: ""
    property string calloutMeta: ""

    // Group populated years (already newest-first) into decade buckets.
    // Recomputed only when yearBuckets changes, never on resize or scroll.
    readonly property var decadeBuckets: {
        const years = root.yearBuckets || []
        if (years.length === 0)
            return []
        const groups = []
        const byDecade = {}
        let maxDecadeCount = 1
        for (let i = 0; i < years.length; ++i) {
            const y = years[i]
            const yVal = Number(y.year || 0)
            const dec = Math.floor(yVal / 10) * 10
            let g = byDecade[dec]
            if (!g) {
                g = {
                    decade: dec,
                    years: [],
                    count: 0,
                    minYear: yVal,
                    maxYear: yVal,
                    slotCounts: [0, 0, 0, 0, 0, 0, 0, 0, 0, 0],
                    maxYearCount: Math.max(1, Number(y.maxYearCount || 1))
                }
                byDecade[dec] = g
                groups.push(g)
            }
            g.years.push(y)
            const c = Number(y.count || 0)
            g.count += c
            if (yVal < g.minYear)
                g.minYear = yVal
            if (yVal > g.maxYear)
                g.maxYear = yVal
            const digit = ((yVal % 10) + 10) % 10
            g.slotCounts[digit] += c
            if (g.count > maxDecadeCount)
                maxDecadeCount = g.count
        }
        for (let j = 0; j < groups.length; ++j)
            groups[j].maxDecadeCount = maxDecadeCount
        return groups
    }

    readonly property int nearbyBandHeight: Math.round(24 * surfaceScale)
    readonly property int nearbyReserve: nearbyCount > 0 ? nearbyBandHeight + 3 + 4 : 0 // divider, gap and the column's spacing
    // Usable vertical budget below the top toggle row (derived from root.height to avoid layout loops).
    readonly property real usableRailHeight: Math.max(0, root.height - 38 - nearbyReserve)
    // Use the same Label font and localized glyphs as the rows, including fallback fonts.
    Label {
        id: ribbonMonthMeasure
        visible: false
        font.pixelSize: 9
        font.bold: true
        text: {
            const years = root.yearBuckets || []
            const months = years.length > 0 ? years[0].months || [] : []
            return months.map(month => String(month.shortLabel || "")).join(" ")
        }
    }
    readonly property real monthRowMinHeight: Math.ceil(ribbonMonthMeasure.implicitHeight)
    // Normal band margins + header + gap + readable rows + row spacing.
    readonly property real minimumExpandedYearHeight: 6 + 16 + 1 + 12 * monthRowMinHeight + 11
    readonly property real flatExpandedHeight: Math.max(minimumExpandedYearHeight, Math.min(204, Math.floor(usableRailHeight * 0.44)))

    // Collapse automatically by populated year count vs available height (never by calendar span,
    // so stray EXIF outlier dates like 1904/1970 do not collapse a small library).
    readonly property bool decadeCollapsed: {
        const years = root.yearBuckets ? root.yearBuckets.length : 0
        if (years <= 10 || root.decadeBuckets.length < 2 || root.usableRailHeight <= 0)
            return false
        const comfortableMax = Math.floor(root.usableRailHeight / 24)
        const expandedFitMax = Math.floor((root.usableRailHeight - root.flatExpandedHeight) / 16) + 1
        return years > Math.min(comfortableMax, expandedFitMax)
    }

    // Active decade stays unpacked inline so recent/current years remain directly reachable on hover.
    // An explicitly chosen decade stays unpacked even when the oldest decade is shorter than one
    // viewport and the grid clamps at the bottom, until the user resumes browsing.
    readonly property int activeDecade: {
        const buckets = root.decadeBuckets
        if (buckets.length === 0)
            return -1
        if (root.selectedDecade >= 0) {
            for (let i = 0; i < buckets.length; ++i) {
                if (buckets[i].decade === root.selectedDecade)
                    return root.selectedDecade
            }
        }
        if (root.nearbyActive)
            return buckets[buckets.length - 1].decade // the one next to it
        if (root.activeYear > 0) {
            const target = Math.floor(root.activeYear / 10) * 10
            for (let i = 0; i < buckets.length; ++i) {
                if (buckets[i].decade === target)
                    return target
            }
        }
        return buckets[0].decade
    }

    function revealFocusedControl(item) {
        const viewport = root.isHeatmap ? hmDecadesViewport : ribbonDecadesViewport
        if (!root.decadeCollapsed || !viewport.visible)
            return
        const top = item.mapToItem(viewport.contentItem, 0, 0).y
        const bottom = top + item.height
        if (top < viewport.contentY)
            viewport.contentY = Math.max(0, top)
        else if (bottom > viewport.contentY + viewport.height)
            viewport.contentY = Math.min(viewport.contentHeight - viewport.height, bottom - viewport.height)
    }

    // A wheel ease or touchpad coast still running would carry the focused control away again.
    function revealKeyboardFocus(item) {
        ribbonDecadeScroller.stop()
        hmDecadeScroller.stop()
        revealFocusedControl(item)
    }

    property int revealGeneration: 0

    function queueActiveGroupReveal() {
        const generation = ++revealGeneration
        Qt.callLater(() => {
            if (generation !== root.revealGeneration || !root.visible || !root.decadeCollapsed)
                return
            const layout = root.isHeatmap ? hmDecadesCol : fisheyeDecadesCol
            const repeater = root.isHeatmap ? hmDecadeRepeater : ribbonDecadeRepeater
            // Geometry must reflect the newly unpacked group before mapping its bounds.
            layout.ensurePolished()
            for (let i = 0; i < repeater.count; ++i) {
                const slot = repeater.itemAt(i)
                if (slot && slot.isActiveDecade) {
                    root.revealFocusedControl(slot.activeGroup)
                    return
                }
            }
        })
    }

    function cancelFocusHandoffs() {
        focusGeneration += 1
        pendingFocusDecade = -1
    }

    function selectDecadeForJump(decade) {
        selectedDecade = decade
        jumpInFlight = true
    }

    function noteJumpSettled() {
        jumpInFlight = false
    }

    function cancelJump() {
        selectedDecade = -1
        jumpInFlight = false
    }

    onYearBucketsChanged: {
        // Count/metadata refreshes replace the buckets without changing the selected view.
        const exists = (yearBuckets || []).some(bucket => Math.floor(Number(bucket.year) / 10) * 10 === selectedDecade)
        if (!exists)
            cancelJump()
        cancelFocusHandoffs()
    }
    onActiveYearChanged: {
        queueActiveGroupReveal()
        if (!jumpInFlight && !passiveRefresh && selectedDecade >= 0)
            selectedDecade = -1
    }
    // Old callbacks must not reclaim focus after a view is hidden and shown again.
    onVisibleChanged: {
        cancelFocusHandoffs()
        queueActiveGroupReveal()
    }
    onHeightChanged: queueActiveGroupReveal()
    onTimelineStyleChanged: {
        queueActiveGroupReveal()
        expandedYear = -1
        calloutVisible = false
        fisheyeDragging = false
        heatmapDragging = false
        cancelFocusHandoffs()
    }
    onGranularityChanged: {
        cancelFocusHandoffs()
        if (granularity === "years")
            expandedYear = -1
    }
    onDecadeCollapsedChanged: {
        queueActiveGroupReveal()
        cancelFocusHandoffs()
        if (decadeCollapsed && expandedYear > 0
                && Math.floor(expandedYear / 10) * 10 !== activeDecade) {
            expandedYear = -1
        }
        hideCallout()
    }
    onActiveDecadeChanged: {
        queueActiveGroupReveal()
        if (decadeCollapsed && expandedYear > 0
                && Math.floor(expandedYear / 10) * 10 !== activeDecade) {
            expandedYear = -1
        }
    }

    function formatDecade(decade) {
        const _lang = root.languageKey
        return qsTr("%1s").arg(decade)
    }

    function showCallout(item, dateText, count) {
        const _lang = root.languageKey
        const mapped = item.mapToItem(root, 0, item.height / 2)
        calloutY = Math.max(26, Math.min(root.height - 26, mapped.y))
        calloutDate = dateText
        calloutMeta = countText(count)
        calloutVisible = true
    }

    function countText(count) {
        const _lang = root.languageKey
        return count <= 0 ? qsTr("No photos")
            : root.photosOnly ? qsTr("%Ln photos", "", count) : qsTr("%Ln items", "", count)
    }

    function hideCallout() {
        calloutVisible = false
    }

    // The month or stop a drag last went to.
    property Item scrubbed: null

    // A press on one of them goes on as a drag along the rail. Its own area keeps the pointer, so the others don't
    // see it pass, and goes away when the year it is in folds up: the drag is followed here, over them.
    Item {
        anchors.fill: root.isHeatmap ? heatmapPanel : root
        z: 1000
        PointHandler {
            target: null
            acceptedButtons: Qt.LeftButton
            onPointChanged: {
                if (active && (root.fisheyeDragging || root.heatmapDragging))
                    root.scrubTo(point.scenePosition)
            }
            onActiveChanged: {
                if (active)
                    return
                root.fisheyeDragging = false
                root.heatmapDragging = false
                root.scrubbed = null
                // Where the pointer is now is only looked up as a frame is drawn, and with all at rest none is due.
                root.Window.window?.update()
            }
        }
    }

    function scrubTo(scenePosition) {
        const panel = root.isHeatmap ? heatmapPanel : fisheyeRoot
        const at = panel.mapFromItem(null, scenePosition.x, scenePosition.y)
        // Beside the rail the drag goes on, and past its end it stays on the last stop.
        const point = panel.mapToItem(root, Math.max(8, Math.min(panel.width - 8, at.x)),
                                      Math.max(8, Math.min(panel.height - 8, at.y)))
        let stop = null
        for (let item = panel; item;) {
            if (typeof item.scrub === "function")
                stop = item
            const inside = item.mapFromItem(root, point.x, point.y)
            item = item.childAt(inside.x, inside.y)
        }
        if (stop && stop !== root.scrubbed) {
            root.scrubbed = stop
            stop.scrub()
        }
    }

    // Shared Ribbon year band (used both in flat mode and inside the unpacked active decade).
    component RibbonYearBand: Rectangle {
        id: yearBand
        required property var yearData
        required property real restingBandHeight
        required property real targetExpandedHeight
        property bool allowInlineExpand: true
        property int minCollapsedHeight: 14
        property int barMaxW: 18

        readonly property int yearValue: Number(yearData.year || 0)
        readonly property bool isActiveYear: yearValue === root.activeYear
        readonly property bool isExpanded: allowInlineExpand && root.expandedYear === yearValue && root.granularity !== "years"
        readonly property bool compactMonths: targetExpandedHeight < 110
        // Never shorter than the resting band: in a library spanning only a few
        // years, shrinking the hovered year would slide it out from under a still
        // cursor, expand the neighbour instead, and flicker between the two.
        readonly property real expandedHeight: Math.max(restingBandHeight, targetExpandedHeight)
        readonly property int barW: Math.max(4, Math.round((Number(yearData.count || 0) / Math.max(1, Number(yearData.maxYearCount || 1))) * barMaxW))

        function activateYear() {
            if (root.granularity !== "years" && allowInlineExpand)
                root.expandedYear = yearValue
            root.selectDecadeForJump(Math.floor(yearValue / 10) * 10)
            root.jumpToYearRequested(yearValue)
        }

        function scrub() {
            if (root.granularity === "years" || !allowInlineExpand)
                activateYear()
            else
                root.expandedYear = yearValue
        }

        objectName: "timelineYear_" + yearValue
        activeFocusOnTab: true
        onActiveFocusChanged: if (activeFocus) root.revealKeyboardFocus(this)
        Layout.fillWidth: true
        Layout.fillHeight: !isExpanded
        Layout.minimumHeight: isExpanded ? expandedHeight : minCollapsedHeight
        Layout.preferredHeight: isExpanded ? expandedHeight : -1
        radius: Math.min(5, root.themeObj.radius)
        clip: true
        color: isExpanded
               ? (root.themeObj.colors.lighter_background || root.themeObj.colors.selection)
               : (isActiveYear ? root.themeObj.colors.selection : "transparent")
        border.width: (isExpanded || activeFocus) ? 1 : 0
        border.color: root.themeObj.accent

        Accessible.role: Accessible.Button
        Accessible.name: String(yearData.yearLabel || "")
        Accessible.onPressAction: activateYear()

        Keys.onReturnPressed: (event) => { event.accepted = true; activateYear() }
        Keys.onEnterPressed: (event) => { event.accepted = true; activateYear() }
        Keys.onSpacePressed: (event) => { event.accepted = true; activateYear() }

        // Hovering anywhere on the year band locks expansion with hysteresis
        HoverHandler {
            onHoveredChanged: {
                if (hovered) {
                    if (root.granularity === "years" || !yearBand.allowInlineExpand) {
                        root.showCallout(yearBand, String(yearBand.yearData.yearLabel), Number(yearBand.yearData.count || 0))
                    } else {
                        root.expandedYear = yearBand.yearValue
                    }
                }
            }
        }

        ColumnLayout {
            anchors.fill: parent
            anchors.leftMargin: 4
            anchors.rightMargin: 4
            anchors.topMargin: yearBand.isExpanded ? (yearBand.compactMonths ? 2 : 3) : 0
            anchors.bottomMargin: yearBand.isExpanded ? (yearBand.compactMonths ? 2 : 3) : 0
            spacing: 1

            // Year label + volume bar header
            Item {
                Layout.fillWidth: true
                Layout.fillHeight: !yearBand.isExpanded
                Layout.preferredHeight: yearBand.isExpanded ? (yearBand.compactMonths ? 13 : 16) : -1

                RowLayout {
                    anchors.fill: parent
                    spacing: 3

                    Label {
                        text: String(yearBand.yearData.yearLabel || "")
                        font.pixelSize: root.yearLabelPx
                        font.bold: yearBand.isActiveYear || yearBand.isExpanded
                        color: (yearBand.isActiveYear || yearBand.isExpanded)
                               ? root.themeObj.accent
                               : (root.themeObj.colors.muted || root.themeObj.foreground)
                        Layout.fillWidth: true
                        verticalAlignment: Text.AlignVCenter
                    }

                    Rectangle {
                        Layout.preferredWidth: yearBand.barW
                        Layout.preferredHeight: 4
                        radius: 2
                        color: root.themeObj.accent
                        opacity: (yearBand.isActiveYear || yearBand.isExpanded) ? 0.95 : 0.42
                    }
                }

                MouseArea {
                    anchors.fill: parent
                    hoverEnabled: true
                    onEntered: {
                        if (root.granularity === "years" || !yearBand.allowInlineExpand) {
                            root.showCallout(yearBand, String(yearBand.yearData.yearLabel), Number(yearBand.yearData.count || 0))
                        } else {
                            root.expandedYear = yearBand.yearValue
                        }
                    }
                    onClicked: yearBand.activateYear()
                }
            }

            // Unfolded 12 months (newest first: Dec -> Jan) when expanded
            ColumnLayout {
                visible: yearBand.isExpanded
                Layout.fillWidth: true
                Layout.fillHeight: true
                spacing: yearBand.compactMonths ? 0 : 1

                Repeater {
                    model: yearBand.isExpanded ? 12 : 0

                    delegate: Rectangle {
                        id: feMonthRow
                        required property int index
                        readonly property var mData: yearBand.yearData.months[11 - index]
                        readonly property bool isActiveMonth: Number(mData.year) === root.activeYear
                                                              && Number(mData.month) === root.activeMonth
                        readonly property bool hasPhotos: Boolean(mData.hasPhotos)
                        readonly property int pipW: hasPhotos
                            ? Math.max(3, Math.round((Number(mData.count || 0) / Math.max(1, Number(yearBand.yearData.maxMonthCount || 1))) * 18))
                            : 0

                        function scrub() {
                            root.showCallout(feMonthRow, String(mData.fullLabel || mData.label), Number(mData.count || 0))
                            root.jumpToYearMonthRequested(Number(mData.year), Number(mData.month), String(mData.label))
                        }

                        objectName: "timelineMonth_" + mData.year + "_" + mData.month
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        Layout.minimumHeight: root.monthRowMinHeight
                        radius: Math.min(3, root.themeObj.radius)
                        color: feMonthMouse.containsMouse
                               ? root.themeObj.accent
                               : (isActiveMonth ? root.themeObj.colors.selection : "transparent")
                        opacity: hasPhotos ? 1.0 : 0.36

                        Accessible.role: Accessible.Button
                        Accessible.name: String(mData.fullLabel || mData.label || "")

                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: 3
                            anchors.rightMargin: 3
                            spacing: 2

                            Label {
                                text: String(feMonthRow.mData.shortLabel || "")
                                font.pixelSize: 9
                                font.bold: feMonthMouse.containsMouse || feMonthRow.isActiveMonth
                                color: feMonthMouse.containsMouse
                                       ? root.themeObj.accentForeground
                                       : (feMonthRow.isActiveMonth ? root.themeObj.accent : root.themeObj.foreground)
                                Layout.fillWidth: true
                                elide: Text.ElideRight
                            }

                            Rectangle {
                                visible: feMonthRow.pipW > 0
                                Layout.preferredWidth: feMonthRow.pipW
                                Layout.preferredHeight: 3
                                radius: 1.5
                                color: feMonthMouse.containsMouse
                                       ? root.themeObj.accentForeground
                                       : root.themeObj.accent
                                opacity: feMonthMouse.containsMouse ? 0.9 : 0.65
                            }
                        }

                        MouseArea {
                            id: feMonthMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            onEntered: root.showCallout(feMonthRow, String(feMonthRow.mData.fullLabel || feMonthRow.mData.label), Number(feMonthRow.mData.count || 0))
                            onPressed: {
                                // Emitted before dragging starts: the press is the jump, the drag scrubs.
                                root.selectDecadeForJump(Math.floor(Number(feMonthRow.mData.year) / 10) * 10)
                                root.jumpToYearMonthRequested(Number(feMonthRow.mData.year), Number(feMonthRow.mData.month), String(feMonthRow.mData.label))
                                root.scrubbed = feMonthRow
                                root.fisheyeDragging = true
                            }
                        }
                    }
                }
            }
        }
    }

    // Shared Heatmap year row (used both in flat mode and inside the unpacked active decade).
    component HeatmapYearRow: Rectangle {
        id: hmYearRow
        required property var yearData
        required property bool panelExpanded
        property int minRowHeight: 12

        readonly property int yearValue: Number(yearData.year || 0)
        readonly property bool isActiveYear: yearValue === root.activeYear

        Layout.fillWidth: true
        Layout.fillHeight: true
        Layout.minimumHeight: minRowHeight
        radius: Math.min(3, root.themeObj.radius)
        color: isActiveYear ? Qt.rgba(root.themeObj.accent.r, root.themeObj.accent.g, root.themeObj.accent.b, 0.12) : "transparent"

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: 2
            anchors.rightMargin: 2
            spacing: 4

            // Year button
            Item {
                id: hmYearBtn
                objectName: "heatmapYear_" + hmYearRow.yearValue
                activeFocusOnTab: true
                onActiveFocusChanged: if (activeFocus) root.revealKeyboardFocus(this)
                Layout.preferredWidth: root.hmYearColW
                Layout.fillHeight: true

                function activateYear() {
                    root.selectDecadeForJump(Math.floor(hmYearRow.yearValue / 10) * 10)
                    root.jumpToYearRequested(hmYearRow.yearValue)
                }
                function scrub() { activateYear() }

                Accessible.role: Accessible.Button
                Accessible.name: String(hmYearRow.yearData.yearLabel || "")
                Accessible.onPressAction: activateYear()

                Keys.onReturnPressed: (event) => { event.accepted = true; activateYear() }
                Keys.onEnterPressed: (event) => { event.accepted = true; activateYear() }
                Keys.onSpacePressed: (event) => { event.accepted = true; activateYear() }

                Label {
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.left: parent.left
                    width: parent.width
                    elide: Text.ElideRight
                    fontSizeMode: Text.HorizontalFit
                    minimumPixelSize: 8
                    text: String(hmYearRow.yearData.yearLabel || "")
                    font.pixelSize: root.yearLabelPx
                    font.bold: hmYearRow.isActiveYear || hmYearBtn.activeFocus
                    color: (hmYearMouse.containsMouse || hmYearRow.isActiveYear || hmYearBtn.activeFocus)
                           ? root.themeObj.accent
                           : (root.themeObj.colors.muted || root.themeObj.foreground)
                }

                MouseArea {
                    id: hmYearMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    onEntered: root.showCallout(hmYearRow, String(hmYearRow.yearData.yearLabel), Number(hmYearRow.yearData.count || 0))
                    onClicked: hmYearBtn.activateYear()
                }
            }

            // Compact sparkline when Auto-Peek is collapsed
            Rectangle {
                visible: !hmYearRow.panelExpanded
                Layout.preferredWidth: Math.max(4, Math.round((Number(hmYearRow.yearData.count || 0) / Math.max(1, Number(hmYearRow.yearData.maxYearCount || 1))) * 14))
                Layout.preferredHeight: 4
                radius: 2
                color: root.themeObj.accent
                opacity: hmYearRow.isActiveYear ? 1.0 : 0.55
            }

            // 12 Month heatmap cells (Jan..Dec)
            RowLayout {
                visible: hmYearRow.panelExpanded
                Layout.fillWidth: true
                Layout.fillHeight: true
                spacing: 2

                Repeater {
                    model: hmYearRow.panelExpanded ? hmYearRow.yearData.months : []

                    delegate: Rectangle {
                        id: hmCell
                        required property var modelData
                        readonly property bool hasPhotos: Boolean(modelData.hasPhotos)
                        readonly property bool isActiveMonth: Number(modelData.year) === root.activeYear
                                                              && Number(modelData.month) === root.activeMonth
                        readonly property real intensity: hasPhotos
                            ? (0.24 + 0.76 * Math.pow(Number(modelData.count || 0) / Math.max(1, Number(hmYearRow.yearData.maxMonthCount || 1)), 0.7))
                            : 0.0

                        function scrub() {
                            root.showCallout(hmCell, String(modelData.fullLabel || modelData.label), Number(modelData.count || 0))
                            if (hasPhotos)
                                root.jumpToYearMonthRequested(Number(modelData.year), Number(modelData.month), String(modelData.label))
                        }

                        objectName: "heatmapMonth_" + modelData.year + "_" + modelData.month
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        Layout.maximumHeight: 18
                        Layout.alignment: Qt.AlignVCenter
                        radius: 2
                        color: hasPhotos
                               ? Qt.rgba(root.themeObj.accent.r, root.themeObj.accent.g, root.themeObj.accent.b, intensity)
                               : (root.themeObj.colors.selection || root.themeObj.background)
                        opacity: hasPhotos ? 1.0 : 0.28
                        border.width: (isActiveMonth || hmCellMouse.containsMouse) ? 1.5 : 0
                        border.color: root.themeObj.foreground

                        Accessible.role: Accessible.Button
                        Accessible.name: String(modelData.fullLabel || modelData.label || "")

                        MouseArea {
                            id: hmCellMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            onEntered: root.showCallout(hmCell, String(hmCell.modelData.fullLabel || hmCell.modelData.label), Number(hmCell.modelData.count || 0))
                            onPressed: {
                                root.selectDecadeForJump(Math.floor(Number(hmCell.modelData.year) / 10) * 10)
                                root.jumpToYearMonthRequested(Number(hmCell.modelData.year), Number(hmCell.modelData.month), String(hmCell.modelData.label))
                                root.scrubbed = hmCell
                                root.heatmapDragging = true
                            }
                        }
                    }
                }
            }
        }
    }

    // The last stop, in either style. Not built without photos nearby.
    component NearbyStop: Loader {
        active: false
        visible: active
        Layout.fillWidth: true
        Layout.preferredHeight: root.nearbyBandHeight + 3
        sourceComponent: Item {
            Rectangle {
                objectName: "timelineNearbyDivider"
                width: parent.width
                height: 1
                color: root.themeObj.colors.selection || root.themeObj.background
            }
            Rectangle {
                id: nearbyBand
                objectName: "timelineNearby"
                readonly property bool lit: root.nearbyActive || activeFocus || nearbyMouse.containsMouse

                function activate() {
                    root.selectDecadeForJump(-1)
                    root.jumpToNearbyRequested()
                }
                function scrub() {
                    root.showCallout(nearbyBand, root.nearbyTitle, root.nearbyCount)
                    activate()
                }

                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: root.nearbyBandHeight
                radius: Math.min(5, root.themeObj.radius)
                color: root.nearbyActive ? root.themeObj.colors.selection
                    : nearbyMouse.containsMouse ? (root.themeObj.colors.lighter_background || root.themeObj.colors.selection)
                    : "transparent"
                border.width: activeFocus ? 1 : 0
                border.color: root.themeObj.accent
                activeFocusOnTab: true

                Accessible.role: Accessible.Button
                Accessible.name: qsTr("%1, %2").arg(root.nearbyTitle).arg(root.countText(root.nearbyCount))
                Accessible.onPressAction: activate()

                Keys.onReturnPressed: (event) => { event.accepted = true; activate() }
                Keys.onEnterPressed: (event) => { event.accepted = true; activate() }
                Keys.onSpacePressed: (event) => { event.accepted = true; activate() }

                Label {
                    anchors.fill: parent
                    anchors.leftMargin: 4
                    anchors.rightMargin: 4
                    horizontalAlignment: Text.AlignLeft
                    verticalAlignment: Text.AlignVCenter
                    elide: Text.ElideRight
                    fontSizeMode: Text.HorizontalFit
                    minimumPixelSize: 8
                    text: {
                        const _lang = root.languageKey
                        return qsTr("Nearby")
                    }
                    font.pixelSize: root.yearLabelPx
                    font.bold: nearbyBand.lit
                    color: nearbyBand.lit ? root.themeObj.accent : (root.themeObj.colors.muted || root.themeObj.foreground)
                }

                MouseArea {
                    id: nearbyMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    onEntered: root.showCallout(nearbyBand, root.nearbyTitle, root.nearbyCount)
                    onPressed: {
                        nearbyBand.activate()
                        root.scrubbed = nearbyBand
                        if (root.isHeatmap)
                            root.heatmapDragging = true
                        else
                            root.fisheyeDragging = true
                    }
                }
            }
        }
    }

    // Subtle divider along the inner edge of the rail
    Rectangle {
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        width: 1
        color: root.themeObj.colors.selection || root.themeObj.background
    }

    // =========================================================================
    // MODE 1: ELASTIC FISHEYE RIBBON (DEFAULT)
    // =========================================================================
    Rectangle {
        id: fisheyeRoot
        objectName: "fisheyeTimeline"
        visible: !root.isHeatmap
        anchors.fill: parent
        anchors.leftMargin: 1
        color: root.themeObj.background

        // Tracks pointer exit cleanly so the expanded year collapses when leaving the rail.
        HoverHandler {
            readonly property bool left: !hovered && !root.fisheyeDragging // a drag can end beside the rail
            onLeftChanged: {
                if (left) {
                    root.expandedYear = -1
                    root.hideCallout()
                }
            }
        }

        ColumnLayout {
            anchors.fill: parent
            anchors.leftMargin: 4
            anchors.rightMargin: 4
            anchors.topMargin: 6
            anchors.bottomMargin: 6
            spacing: 4

            // Compact top style toggle button (Fisheye -> Heatmap)
            Rectangle {
                id: fisheyeToggleBtn
                objectName: "timelineStyleToggle"
                Layout.fillWidth: true
                Layout.fillHeight: false
                Layout.preferredHeight: 22
                Layout.maximumHeight: 22
                radius: Math.min(4, root.themeObj.radius)
                color: fisheyeToggleMouse.containsMouse
                       ? root.themeObj.colors.selection
                       : (root.themeObj.colors.lighter_background || root.themeObj.background)
                border.width: 1
                border.color: root.themeObj.colors.selection || root.themeObj.background

                Accessible.role: Accessible.Button
                Accessible.name: {
                    const _lang = root.languageKey
                    return qsTr("Show timeline as a grid")
                }

                Label {
                    anchors.centerIn: parent
                    width: parent.width - 6
                    horizontalAlignment: Text.AlignHCenter
                    elide: Text.ElideRight
                    fontSizeMode: Text.HorizontalFit
                    minimumPixelSize: 8
                    text: {
                        const _lang = root.languageKey
                        return qsTr("Grid")
                    }
                    font.pixelSize: root.yearLabelPx
                    font.bold: true
                    color: fisheyeToggleMouse.containsMouse
                           ? root.themeObj.accent
                           : (root.themeObj.colors.muted || root.themeObj.foreground)
                }

                MouseArea {
                    id: fisheyeToggleMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    onClicked: root.toggleStyleRequested()
                }

                ToolTip.visible: fisheyeToggleMouse.containsMouse
                ToolTip.delay: 350
                ToolTip.text: {
                    const _lang = root.languageKey
                    return qsTr("Show timeline as a grid (T)")
                }
            }

            // Flat years view when all populated years fit comfortably in the rail.
            ColumnLayout {
                id: fisheyeYearsCol
                visible: !root.decadeCollapsed
                Layout.fillWidth: true
                Layout.fillHeight: true
                spacing: 2

                readonly property int yearCount: root.yearBuckets ? root.yearBuckets.length : 0
                readonly property real restingBandHeight: yearCount > 0
                    ? (height - spacing * (yearCount - 1)) / yearCount : 0
                readonly property real targetExpandedHeight: root.flatExpandedHeight
                readonly property bool canExpandYearInline: targetExpandedHeight
                    + Math.max(0, yearCount - 1) * (14 + spacing) <= root.usableRailHeight

                Repeater {
                    // Only the active view builds its per-year delegates (~10 MB at 300k).
                    model: (!root.isHeatmap && !root.decadeCollapsed) ? root.yearBuckets : []

                    delegate: RibbonYearBand {
                        required property var modelData
                        yearData: modelData
                        restingBandHeight: fisheyeYearsCol.restingBandHeight
                        targetExpandedHeight: fisheyeYearsCol.targetExpandedHeight
                        allowInlineExpand: fisheyeYearsCol.canExpandYearInline
                    }
                }
            }

            // Smart Hybrid decades view when populated years exceed flat capacity:
            // the active decade stays unpacked as individual years while other decades
            // collapse into compact decade bands with 10-year micro-ticks.
            Flickable {
                id: ribbonDecadesViewport
                objectName: "timelineDecadesViewport"
                visible: root.decadeCollapsed
                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                interactive: false
                boundsBehavior: Flickable.StopAtBounds
                contentWidth: width
                contentHeight: fisheyeDecadesCol.height
                WheelScroller {
                    id: ribbonDecadeScroller
                    objectName: "decadeWheelScroller"
                    onUserScroll: ++root.revealGeneration
                    flickable: ribbonDecadesViewport
                    enabled: ribbonDecadesViewport.contentHeight > ribbonDecadesViewport.height
                }
                ColumnLayout {
                    id: fisheyeDecadesCol
                    width: ribbonDecadesViewport.width
                    height: Math.max(ribbonDecadesViewport.height, minimumRestingHeight)
                    readonly property real minimumRestingHeight: activeRestMinH + otherDecadesFloor
                    spacing: root.decadeBuckets.length > 6 ? 1 : 2

                    readonly property int decadeCount: root.decadeBuckets.length
                    readonly property int otherDecadeCount: Math.max(1, decadeCount - 1)
                    readonly property int collapsedDecadeMinH: decadeCount > 10 ? 11 : (decadeCount > 6 ? 12 : 16)
                    readonly property int activeYearMinH: decadeCount > 6 ? 10 : 13
                    readonly property int activeDecadeYears: {
                        for (let i = 0; i < root.decadeBuckets.length; ++i) {
                            if (root.decadeBuckets[i].decade === root.activeDecade)
                                return root.decadeBuckets[i].years.length
                        }
                        return 1
                    }
                    // Active box chrome: top+bottom padding (4) + header (13) + header-to-years gap (1) = 18 px.
                    readonly property real activeBoxChrome: 18
                    readonly property real totalSpacing: Math.max(0, decadeCount - 1) * spacing
                    readonly property real otherDecadesFloor: Math.max(0, decadeCount - 1) * collapsedDecadeMinH + totalSpacing
                    readonly property real activeOtherYearsFloor: Math.max(0, activeDecadeYears - 1) * (activeYearMinH + 1)
                    readonly property real availableForExpandedYear: Math.floor(height - otherDecadesFloor - activeOtherYearsFloor - activeBoxChrome)
                    readonly property bool canExpandYearInline: availableForExpandedYear >= root.minimumExpandedYearHeight
                    readonly property bool activeHasExpandedYear: canExpandYearInline
                                                                  && root.expandedYear > 0
                                                                  && root.granularity !== "years"
                                                                  && Math.floor(root.expandedYear / 10) * 10 === root.activeDecade
                    readonly property real activeExpandedMonthH: Math.max(root.minimumExpandedYearHeight, Math.min(184, availableForExpandedYear))
                    readonly property real activeRestMinH: activeBoxChrome + activeDecadeYears * activeYearMinH + Math.max(0, activeDecadeYears - 1)
                    readonly property real activeExpandedTotalH: activeBoxChrome + activeOtherYearsFloor + activeExpandedMonthH
                    readonly property real activeTargetH: activeHasExpandedYear
                        ? activeExpandedTotalH
                        : Math.max(activeRestMinH, Math.min(Math.floor((height - otherDecadesFloor) * 0.85), Math.floor(height * 0.50), activeBoxChrome + activeDecadeYears * 24))
                    readonly property real collapsedTargetH: Math.max(
                        collapsedDecadeMinH,
                        Math.floor((height - activeTargetH - totalSpacing) / otherDecadeCount)
                    )

                    Repeater {
                        id: ribbonDecadeRepeater
                        model: (!root.isHeatmap && root.decadeCollapsed) ? root.decadeBuckets : []

                        delegate: Item {
                            id: decadeSlot
                            readonly property Item activeGroup: activeDecadeBox
                            required property var modelData
                            readonly property int decadeValue: Number(modelData.decade || 0)
                            readonly property bool isActiveDecade: decadeValue === root.activeDecade
                            readonly property int yearCountInDecade: modelData.years ? modelData.years.length : 0

                            Layout.fillWidth: true
                            Layout.fillHeight: !isActiveDecade || !fisheyeDecadesCol.activeHasExpandedYear
                            Layout.minimumHeight: isActiveDecade
                                ? (fisheyeDecadesCol.activeHasExpandedYear ? fisheyeDecadesCol.activeExpandedTotalH : fisheyeDecadesCol.activeRestMinH)
                                : fisheyeDecadesCol.collapsedDecadeMinH
                            Layout.preferredHeight: isActiveDecade
                                ? fisheyeDecadesCol.activeTargetH
                                : fisheyeDecadesCol.collapsedTargetH

                            // Active decade: unpacked inline as individual RibbonYearBand rows
                            Rectangle {
                                id: activeDecadeBox
                                visible: decadeSlot.isActiveDecade
                                anchors.fill: parent
                                radius: Math.min(6, root.themeObj.radius + 1)
                                color: root.themeObj.colors.lighter_background || root.themeObj.background
                                border.width: 1
                                border.color: Qt.rgba(root.themeObj.accent.r, root.themeObj.accent.g, root.themeObj.accent.b, 0.5)
                                clip: true

                                ColumnLayout {
                                    anchors.fill: parent
                                    anchors.margins: 2
                                    spacing: 1

                                    // Decade group header (clicking or keyboard activates top of decade)
                                    Rectangle {
                                        id: activeDecadeHeader
                                        objectName: "timelineDecadeHeader_" + decadeSlot.decadeValue
                                        activeFocusOnTab: true
                                        onActiveFocusChanged: if (activeFocus) root.revealKeyboardFocus(this)
                                        Layout.fillWidth: true
                                        Layout.preferredHeight: 13
                                        Layout.maximumHeight: 13
                                        radius: Math.min(3, root.themeObj.radius)
                                        color: activeFocus ? root.themeObj.colors.selection : "transparent"

                                        function activateHeader() {
                                            root.expandedYear = -1
                                            root.hideCallout()
                                            root.selectDecadeForJump(decadeSlot.decadeValue)
                                            root.jumpToYearRequested(Number(decadeSlot.modelData.maxYear || 0))
                                        }

                                        function claimPendingFocus() {
                                            if (decadeSlot.isActiveDecade && root.pendingFocusDecade === decadeSlot.decadeValue) {
                                                const generation = root.focusGeneration
                                                Qt.callLater(() => {
                                                    if (generation === root.focusGeneration && activeDecadeHeader.visible
                                                            && decadeSlot.isActiveDecade && root.pendingFocusDecade === decadeSlot.decadeValue) {
                                                        activeDecadeHeader.forceActiveFocus(Qt.TabFocusReason)
                                                        root.pendingFocusDecade = -1
                                                    }
                                                })
                                            }
                                        }

                                        Connections {
                                            target: root
                                            function onPendingFocusDecadeChanged() { activeDecadeHeader.claimPendingFocus() }
                                            function onActiveDecadeChanged() { activeDecadeHeader.claimPendingFocus() }
                                        }

                                        // A hidden header keeps Qt focus unless we move it to its visible band.
                                        Connections {
                                            target: decadeSlot
                                            function onIsActiveDecadeChanged() {
                                                if (decadeSlot.isActiveDecade && collapsedDecadeBand.activeFocus) {
                                                    root.pendingFocusDecade = decadeSlot.decadeValue
                                                    activeDecadeHeader.claimPendingFocus()
                                                }
                                                if (!decadeSlot.isActiveDecade && activeDecadeHeader.activeFocus) {
                                                    const generation = root.focusGeneration
                                                    Qt.callLater(() => {
                                                        if (generation === root.focusGeneration && !decadeSlot.isActiveDecade && collapsedDecadeBand.visible)
                                                            collapsedDecadeBand.forceActiveFocus(Qt.OtherFocusReason)
                                                    })
                                                }
                                            }
                                        }

                                        Accessible.role: Accessible.Button
                                        Accessible.name: root.formatDecade(decadeSlot.decadeValue)
                                        Accessible.onPressAction: activateHeader()

                                        Keys.onReturnPressed: (event) => { event.accepted = true; activateHeader() }
                                        Keys.onEnterPressed: (event) => { event.accepted = true; activateHeader() }
                                        Keys.onSpacePressed: (event) => { event.accepted = true; activateHeader() }

                                        RowLayout {
                                            anchors.fill: parent
                                            anchors.leftMargin: 3
                                            anchors.rightMargin: 3
                                            spacing: 2

                                            Label {
                                                text: root.formatDecade(decadeSlot.decadeValue)
                                                font.pixelSize: 9
                                                font.bold: true
                                                fontSizeMode: Text.HorizontalFit
                                                minimumPixelSize: 7
                                                color: root.themeObj.accent
                                                Layout.fillWidth: true
                                                verticalAlignment: Text.AlignVCenter
                                            }
                                        }

                                        Rectangle {
                                            anchors.left: parent.left
                                            anchors.right: parent.right
                                            anchors.bottom: parent.bottom
                                            height: 1
                                            color: root.themeObj.colors.selection || root.themeObj.background
                                        }

                                        MouseArea {
                                            anchors.fill: parent
                                            hoverEnabled: true
                                            onEntered: root.showCallout(activeDecadeBox, root.formatDecade(decadeSlot.decadeValue), Number(decadeSlot.modelData.count || 0))
                                            onClicked: activeDecadeHeader.activateHeader()
                                        }
                                    }

                                    ColumnLayout {
                                        id: activeDecadeYearsCol
                                        Layout.fillWidth: true
                                        Layout.fillHeight: true
                                        spacing: 1

                                        readonly property real restingBandHeight: decadeSlot.yearCountInDecade > 0
                                            ? (height - spacing * (decadeSlot.yearCountInDecade - 1)) / decadeSlot.yearCountInDecade
                                            : 0

                                        Repeater {
                                            model: (!root.isHeatmap && root.decadeCollapsed && decadeSlot.isActiveDecade)
                                                   ? decadeSlot.modelData.years : []

                                            delegate: RibbonYearBand {
                                                required property var modelData
                                                yearData: modelData
                                                restingBandHeight: activeDecadeYearsCol.restingBandHeight
                                                targetExpandedHeight: fisheyeDecadesCol.activeExpandedMonthH
                                                allowInlineExpand: fisheyeDecadesCol.canExpandYearInline
                                                minCollapsedHeight: fisheyeDecadesCol.activeYearMinH
                                                barMaxW: 16
                                            }
                                        }
                                    }
                                }
                            }

                            // Inactive decade: collapsed compact band with decade bar + 10-year micro-ticks
                            Rectangle {
                                id: collapsedDecadeBand
                                visible: !decadeSlot.isActiveDecade
                                objectName: "timelineDecade_" + decadeSlot.decadeValue
                                activeFocusOnTab: true
                                onActiveFocusChanged: if (activeFocus) root.revealKeyboardFocus(this)
                                anchors.fill: parent
                                radius: Math.min(5, root.themeObj.radius)
                                clip: true
                                color: (collapsedDecadeMouse.containsMouse || activeFocus)
                                       ? (root.themeObj.colors.lighter_background || root.themeObj.colors.selection)
                                       : "transparent"
                                border.width: activeFocus ? 1.5 : (collapsedDecadeMouse.containsMouse ? 1 : 0)
                                border.color: activeFocus ? root.themeObj.accent : (root.themeObj.colors.selection || root.themeObj.accent)

                                readonly property int barW: Math.max(4, Math.round((Number(decadeSlot.modelData.count || 0) / Math.max(1, Number(decadeSlot.modelData.maxDecadeCount || 1))) * 16))

                                function activateDecade(transferFocus) {
                                    root.expandedYear = -1
                                    root.hideCallout()
                                    root.selectDecadeForJump(decadeSlot.decadeValue)
                                    if (transferFocus)
                                        root.pendingFocusDecade = decadeSlot.decadeValue
                                    root.jumpToYearRequested(Number(decadeSlot.modelData.maxYear || 0))
                                }
                                function scrub() { activateDecade(false) }

                                Accessible.role: Accessible.Button
                                Accessible.name: root.formatDecade(decadeSlot.decadeValue)
                                Accessible.onPressAction: activateDecade(true)

                                Keys.onReturnPressed: (event) => { event.accepted = true; activateDecade(true) }
                                Keys.onEnterPressed: (event) => { event.accepted = true; activateDecade(true) }
                                Keys.onSpacePressed: (event) => { event.accepted = true; activateDecade(true) }

                                ColumnLayout {
                                    anchors.verticalCenter: parent.verticalCenter
                                    anchors.left: parent.left
                                    anchors.right: parent.right
                                    anchors.leftMargin: 4
                                    anchors.rightMargin: 4
                                    spacing: 3

                                    RowLayout {
                                        Layout.fillWidth: true
                                        Layout.preferredHeight: Math.min(13, collapsedDecadeBand.height)
                                        spacing: 3

                                        Label {
                                            id: ribbonDecadeLabel
                                            Layout.minimumWidth: Math.ceil(ribbonDecadeMinimumText.width)
                                            text: root.formatDecade(decadeSlot.decadeValue)
                                            font.pixelSize: 10
                                            font.bold: true
                                            fontSizeMode: Text.HorizontalFit
                                            minimumPixelSize: 8
                                            color: (collapsedDecadeMouse.containsMouse || collapsedDecadeBand.activeFocus)
                                                   ? root.themeObj.accent
                                                   : (root.themeObj.colors.muted || root.themeObj.foreground)
                                            Layout.fillWidth: true
                                            verticalAlignment: Text.AlignVCenter

                                            TextMetrics {
                                                id: ribbonDecadeMinimumText
                                                text: ribbonDecadeLabel.text
                                                font.family: ribbonDecadeLabel.font.family
                                                font.pixelSize: ribbonDecadeLabel.minimumPixelSize
                                                font.weight: ribbonDecadeLabel.font.weight
                                                font.italic: ribbonDecadeLabel.font.italic
                                                font.letterSpacing: ribbonDecadeLabel.font.letterSpacing
                                                font.kerning: ribbonDecadeLabel.font.kerning
                                            }
                                        }

                                        Rectangle {
                                            Layout.preferredWidth: collapsedDecadeBand.barW
                                            Layout.preferredHeight: 4
                                            radius: 2
                                            color: root.themeObj.accent
                                            opacity: (collapsedDecadeMouse.containsMouse || collapsedDecadeBand.activeFocus) ? 0.9 : 0.45
                                        }
                                    }

                                    // 10-year density micro-ticks (9..0 newest-first) when height permits
                                    RowLayout {
                                        visible: collapsedDecadeBand.height >= 22
                                        Layout.fillWidth: true
                                        Layout.preferredHeight: 3
                                        Layout.maximumHeight: 3
                                        spacing: 1

                                        Repeater {
                                            model: (!decadeSlot.isActiveDecade && collapsedDecadeBand.height >= 22) ? 10 : 0

                                            delegate: Rectangle {
                                                required property int index
                                                readonly property bool populated: Number(decadeSlot.modelData.slotCounts[9 - index] || 0) > 0
                                                Layout.fillWidth: true
                                                Layout.fillHeight: true
                                                radius: 1
                                                color: populated ? root.themeObj.accent : (root.themeObj.colors.selection || root.themeObj.background)
                                                opacity: populated ? 0.6 : 0.35
                                            }
                                        }
                                    }
                                }

                                MouseArea {
                                    id: collapsedDecadeMouse
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    onEntered: {
                                        // Keep any expanded year above stationary so this decade target never shifts
                                        // away from the pointer before the user clicks.
                                        root.showCallout(collapsedDecadeBand, root.formatDecade(decadeSlot.decadeValue), Number(decadeSlot.modelData.count || 0))
                                    }
                                    onClicked: collapsedDecadeBand.activateDecade(false)
                                }
                            }
                        }
                    }
                }
            }

            NearbyStop { active: root.nearbyCount > 0 && !root.isHeatmap }
        }
    }

    // =========================================================================
    // MODE 2: 2D YEAR x MONTH HEATMAP MATRIX (TOGGLEABLE, PINNED OR AUTO-PEEK)
    // =========================================================================
    Rectangle {
        id: heatmapPanel
        objectName: "heatmapTimeline"
        visible: root.isHeatmap
        readonly property bool expanded: root.heatmapPinned || root.heatmapPeekHovered

        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.right: parent.right
        width: expanded ? (root.heatmapPinned ? root.heatmapExpandedWidth - 1 : root.heatmapExpandedWidth + 6)
                        : root.heatmapCompactWidth - 1
        z: expanded && !root.heatmapPinned ? 15 : 1
        color: root.themeObj.background
        border.width: (!root.heatmapPinned && expanded) ? 1 : 0
        border.color: root.themeObj.accent

        HoverHandler {
            readonly property bool left: !hovered && !root.heatmapDragging
            onHoveredChanged: root.heatmapPeekHovered = hovered
            onLeftChanged: if (left) root.hideCallout()
        }

        ColumnLayout {
            anchors.fill: parent
            anchors.leftMargin: 6
            anchors.rightMargin: 6
            anchors.topMargin: 6
            anchors.bottomMargin: 6
            spacing: 4

            // Top controls: Style toggle (back to Fisheye) + Pin/Auto-Peek toggle
            RowLayout {
                Layout.fillWidth: true
                Layout.fillHeight: false
                Layout.preferredHeight: 22
                Layout.maximumHeight: 22
                spacing: 4

                Rectangle {
                    id: hmStyleToggle
                    objectName: "heatmapStyleToggle"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    radius: Math.min(4, root.themeObj.radius)
                    color: hmStyleMouse.containsMouse
                           ? root.themeObj.colors.selection
                           : (root.themeObj.colors.lighter_background || root.themeObj.background)
                    border.width: 1
                    border.color: root.themeObj.colors.selection || root.themeObj.background

                    Accessible.role: Accessible.Button
                    Accessible.name: {
                        const _lang = root.languageKey
                        return qsTr("Show timeline as a ribbon")
                    }

                    Label {
                        anchors.centerIn: parent
                        width: parent.width - 6
                        horizontalAlignment: Text.AlignHCenter
                        elide: Text.ElideRight
                        fontSizeMode: Text.HorizontalFit
                        minimumPixelSize: 8
                        text: {
                            const _lang = root.languageKey
                            return heatmapPanel.expanded ? qsTr("Ribbon") : "≡"
                        }
                        font.pixelSize: root.yearLabelPx
                        font.bold: true
                        color: hmStyleMouse.containsMouse
                               ? root.themeObj.accent
                               : (root.themeObj.colors.muted || root.themeObj.foreground)
                    }

                    MouseArea {
                        id: hmStyleMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        onClicked: root.toggleStyleRequested()
                    }

                    ToolTip.visible: hmStyleMouse.containsMouse
                    ToolTip.delay: 350
                    ToolTip.text: {
                        const _lang = root.languageKey
                        return qsTr("Show timeline as a ribbon (T)")
                    }
                }

                Rectangle {
                    id: hmPinToggle
                    objectName: "heatmapPinToggle"
                    visible: heatmapPanel.expanded
                    Layout.preferredWidth: 58
                    Layout.fillHeight: true
                    radius: Math.min(4, root.themeObj.radius)
                    color: hmPinMouse.containsMouse
                           ? root.themeObj.colors.selection
                           : (root.themeObj.colors.lighter_background || root.themeObj.background)
                    border.width: 1
                    border.color: root.heatmapPinned ? root.themeObj.accent : (root.themeObj.colors.selection || root.themeObj.background)

                    Accessible.role: Accessible.Button
                    Accessible.name: {
                        const _lang = root.languageKey
                        return root.heatmapPinned ? qsTr("Hide timeline when not in use") : qsTr("Keep timeline open")
                    }

                    Label {
                        anchors.centerIn: parent
                        width: parent.width - 6
                        horizontalAlignment: Text.AlignHCenter
                        elide: Text.ElideRight
                        fontSizeMode: Text.HorizontalFit
                        minimumPixelSize: 8
                        text: {
                            const _lang = root.languageKey
                            return root.heatmapPinned ? qsTr("Pinned") : qsTr("Peek")
                        }
                        font.pixelSize: root.yearLabelPx
                        font.bold: root.heatmapPinned
                        color: root.heatmapPinned
                               ? root.themeObj.accent
                               : (root.themeObj.colors.muted || root.themeObj.foreground)
                    }

                    MouseArea {
                        id: hmPinMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        onClicked: root.toggleHeatmapPinnedRequested()
                    }

                    ToolTip.visible: hmPinMouse.containsMouse
                    ToolTip.delay: 350
                    ToolTip.text: Accessible.name
                }
            }

            // Localized 1-letter month headers (J F M A M J J A S O N D)
            RowLayout {
                visible: heatmapPanel.expanded && root.yearBuckets.length > 0
                Layout.fillWidth: true
                Layout.fillHeight: false
                Layout.preferredHeight: 14
                Layout.maximumHeight: 14
                spacing: 4

                Item { Layout.preferredWidth: root.hmYearColW }

                RowLayout {
                    Layout.fillWidth: true
                    spacing: 2

                    Repeater {
                        model: root.isHeatmap && root.yearBuckets.length > 0 ? root.yearBuckets[0].months : []
                        delegate: Label {
                            required property var modelData
                            Layout.fillWidth: true
                            horizontalAlignment: Text.AlignHCenter
                            text: String(modelData.letter || "")
                            font.pixelSize: root.monthLabelPx
                            font.bold: true
                            color: root.themeObj.colors.muted || root.themeObj.foreground
                        }
                    }
                }
            }

            // Flat Heatmap: all years x 12 months when they fit comfortably.
            ColumnLayout {
                visible: !root.decadeCollapsed
                Layout.fillWidth: true
                Layout.fillHeight: true
                spacing: 2

                Repeater {
                    model: (root.isHeatmap && !root.decadeCollapsed) ? root.yearBuckets : []

                    delegate: HeatmapYearRow {
                        required property var modelData
                        yearData: modelData
                        panelExpanded: heatmapPanel.expanded
                    }
                }
            }

            // Smart Hybrid Heatmap: active decade unpacked into Year x Month rows,
            // other decades collapsed into compact 10-year density rows.
            Flickable {
                id: hmDecadesViewport
                objectName: "heatmapDecadesViewport"
                visible: root.decadeCollapsed
                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                interactive: false
                boundsBehavior: Flickable.StopAtBounds
                contentWidth: width
                contentHeight: hmDecadesCol.height
                WheelScroller {
                    id: hmDecadeScroller
                    objectName: "decadeWheelScroller"
                    onUserScroll: ++root.revealGeneration
                    flickable: hmDecadesViewport
                    enabled: hmDecadesViewport.contentHeight > hmDecadesViewport.height
                }
                ColumnLayout {
                    id: hmDecadesCol
                    width: hmDecadesViewport.width
                    height: Math.max(hmDecadesViewport.height, minimumRestingHeight)
                    readonly property real minimumRestingHeight: activeMinH + Math.max(0, decadeCount - 1) * collapsedRowMinH + totalSpacing
                    spacing: root.decadeBuckets.length > 6 ? 1 : 2

                    // Derive the budget from the rail, never from the layout sized by these hints.
                    readonly property real availableHeight: Math.max(0, root.height - 42 - root.nearbyReserve - (heatmapPanel.expanded ? 18 : 0))
                    readonly property int decadeCount: root.decadeBuckets.length
                    readonly property int otherDecadeCount: Math.max(1, decadeCount - 1)
                    readonly property int collapsedRowMinH: decadeCount > 10 ? 11 : (decadeCount > 6 ? 12 : 16)
                    readonly property int activeRowMinH: decadeCount > 6 ? 10 : 12
                    readonly property int activeDecadeYears: {
                        for (let i = 0; i < root.decadeBuckets.length; ++i) {
                            if (root.decadeBuckets[i].decade === root.activeDecade)
                                return root.decadeBuckets[i].years.length
                        }
                        return 1
                    }
                    readonly property real totalSpacing: Math.max(0, decadeCount - 1) * spacing
                    readonly property real activeMinH: 18 + activeDecadeYears * activeRowMinH + Math.max(0, activeDecadeYears - 1)
                    readonly property real activeTargetH: Math.max(
                        activeMinH,
                        Math.min(Math.floor(availableHeight * 0.56), 20 + activeDecadeYears * 22)
                    )
                    readonly property real collapsedTargetH: Math.max(
                        collapsedRowMinH,
                        Math.floor((availableHeight - activeTargetH - totalSpacing) / otherDecadeCount)
                    )

                    Repeater {
                        id: hmDecadeRepeater
                        model: (root.isHeatmap && root.decadeCollapsed) ? root.decadeBuckets : []

                        delegate: Item {
                            id: hmDecadeSlot
                            readonly property Item activeGroup: hmActiveDecadeBox
                            required property var modelData
                            readonly property int decadeValue: Number(modelData.decade || 0)
                            readonly property bool isActiveDecade: decadeValue === root.activeDecade

                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            Layout.minimumHeight: isActiveDecade ? hmDecadesCol.activeMinH : hmDecadesCol.collapsedRowMinH
                            Layout.preferredHeight: isActiveDecade
                                ? hmDecadesCol.activeTargetH
                                : hmDecadesCol.collapsedTargetH

                            // Active decade unpacked into Year x Month rows
                            Rectangle {
                                id: hmActiveDecadeBox
                                visible: hmDecadeSlot.isActiveDecade
                                anchors.fill: parent
                                radius: Math.min(5, root.themeObj.radius)
                                color: root.themeObj.colors.lighter_background || root.themeObj.background
                                border.width: 1
                                border.color: Qt.rgba(root.themeObj.accent.r, root.themeObj.accent.g, root.themeObj.accent.b, 0.45)
                                clip: true

                                ColumnLayout {
                                    anchors.fill: parent
                                    anchors.margins: 2
                                    spacing: 1

                                    Rectangle {
                                        id: hmActiveDecadeHeader
                                        objectName: "heatmapDecadeHeader_" + hmDecadeSlot.decadeValue
                                        activeFocusOnTab: true
                                        onActiveFocusChanged: if (activeFocus) root.revealKeyboardFocus(this)
                                        Layout.fillWidth: true
                                        Layout.preferredHeight: 13
                                        Layout.maximumHeight: 13
                                        radius: Math.min(3, root.themeObj.radius)
                                        color: activeFocus ? root.themeObj.colors.selection : "transparent"

                                        function activateHeader() {
                                            root.selectDecadeForJump(hmDecadeSlot.decadeValue)
                                            root.jumpToYearRequested(Number(hmDecadeSlot.modelData.maxYear || 0))
                                        }

                                        function claimPendingFocus() {
                                            if (hmDecadeSlot.isActiveDecade && root.pendingFocusDecade === hmDecadeSlot.decadeValue) {
                                                const generation = root.focusGeneration
                                                Qt.callLater(() => {
                                                    if (generation === root.focusGeneration && hmActiveDecadeHeader.visible
                                                            && hmDecadeSlot.isActiveDecade && root.pendingFocusDecade === hmDecadeSlot.decadeValue) {
                                                        hmActiveDecadeHeader.forceActiveFocus(Qt.TabFocusReason)
                                                        root.pendingFocusDecade = -1
                                                    }
                                                })
                                            }
                                        }

                                        Connections {
                                            target: root
                                            function onPendingFocusDecadeChanged() { hmActiveDecadeHeader.claimPendingFocus() }
                                            function onActiveDecadeChanged() { hmActiveDecadeHeader.claimPendingFocus() }
                                        }

                                        // A hidden header keeps Qt focus unless we move it to its visible band.
                                        Connections {
                                            target: hmDecadeSlot
                                            function onIsActiveDecadeChanged() {
                                                if (hmDecadeSlot.isActiveDecade && hmCollapsedDecadeRow.activeFocus) {
                                                    root.pendingFocusDecade = hmDecadeSlot.decadeValue
                                                    hmActiveDecadeHeader.claimPendingFocus()
                                                }
                                                if (!hmDecadeSlot.isActiveDecade && hmActiveDecadeHeader.activeFocus) {
                                                    const generation = root.focusGeneration
                                                    Qt.callLater(() => {
                                                        if (generation === root.focusGeneration && !hmDecadeSlot.isActiveDecade && hmCollapsedDecadeRow.visible)
                                                            hmCollapsedDecadeRow.forceActiveFocus(Qt.OtherFocusReason)
                                                    })
                                                }
                                            }
                                        }

                                        Accessible.role: Accessible.Button
                                        Accessible.name: root.formatDecade(hmDecadeSlot.decadeValue)
                                        Accessible.onPressAction: activateHeader()

                                        Keys.onReturnPressed: (event) => { event.accepted = true; activateHeader() }
                                        Keys.onEnterPressed: (event) => { event.accepted = true; activateHeader() }
                                        Keys.onSpacePressed: (event) => { event.accepted = true; activateHeader() }

                                        Label {
                                            anchors.fill: parent
                                            anchors.leftMargin: 3
                                            anchors.rightMargin: 3
                                            text: root.formatDecade(hmDecadeSlot.decadeValue)
                                            font.pixelSize: 9
                                            font.bold: true
                                            fontSizeMode: Text.HorizontalFit
                                            minimumPixelSize: 7
                                            color: root.themeObj.accent
                                            verticalAlignment: Text.AlignVCenter
                                        }

                                        MouseArea {
                                            anchors.fill: parent
                                            hoverEnabled: true
                                            onEntered: root.showCallout(hmActiveDecadeBox, root.formatDecade(hmDecadeSlot.decadeValue), Number(hmDecadeSlot.modelData.count || 0))
                                            onClicked: hmActiveDecadeHeader.activateHeader()
                                        }
                                    }

                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        Layout.fillHeight: true
                                        spacing: 1

                                        Repeater {
                                            model: (root.isHeatmap && root.decadeCollapsed && hmDecadeSlot.isActiveDecade)
                                                   ? hmDecadeSlot.modelData.years : []

                                            delegate: HeatmapYearRow {
                                                required property var modelData
                                                yearData: modelData
                                                panelExpanded: heatmapPanel.expanded
                                                minRowHeight: hmDecadesCol.activeRowMinH
                                            }
                                        }
                                    }
                                }
                            }

                            // Collapsed inactive decade row
                            Rectangle {
                                id: hmCollapsedDecadeRow
                                visible: !hmDecadeSlot.isActiveDecade
                                objectName: "heatmapDecade_" + hmDecadeSlot.decadeValue
                                activeFocusOnTab: true
                                onActiveFocusChanged: if (activeFocus) root.revealKeyboardFocus(this)
                                anchors.fill: parent
                                radius: Math.min(4, root.themeObj.radius)
                                color: (hmDecadeMouse.containsMouse || activeFocus)
                                       ? (root.themeObj.colors.selection || root.themeObj.background)
                                       : (root.themeObj.colors.lighter_background || "transparent")
                                border.width: activeFocus ? 1.5 : (hmDecadeMouse.containsMouse ? 1 : 0)
                                border.color: root.themeObj.accent

                                function activateDecade(transferFocus) {
                                    root.hideCallout()
                                    root.selectDecadeForJump(hmDecadeSlot.decadeValue)
                                    if (transferFocus)
                                        root.pendingFocusDecade = hmDecadeSlot.decadeValue
                                    root.jumpToYearRequested(Number(hmDecadeSlot.modelData.maxYear || 0))
                                }
                                function scrub() { activateDecade(false) }

                                Accessible.role: Accessible.Button
                                Accessible.name: root.formatDecade(hmDecadeSlot.decadeValue)
                                Accessible.onPressAction: activateDecade(true)

                                Keys.onReturnPressed: (event) => { event.accepted = true; activateDecade(true) }
                                Keys.onEnterPressed: (event) => { event.accepted = true; activateDecade(true) }
                                Keys.onSpacePressed: (event) => { event.accepted = true; activateDecade(true) }

                                RowLayout {
                                    anchors.fill: parent
                                    anchors.leftMargin: 3
                                    anchors.rightMargin: 3
                                    spacing: 4

                                    Label {
                                        id: heatmapDecadeLabel
                                        Layout.minimumWidth: Math.ceil(heatmapDecadeMinimumText.width)
                                        Layout.preferredWidth: root.hmYearColW
                                        text: root.formatDecade(hmDecadeSlot.decadeValue)
                                        font.pixelSize: root.yearLabelPx
                                        font.bold: true
                                        fontSizeMode: Text.HorizontalFit
                                        minimumPixelSize: 7
                                        color: (hmDecadeMouse.containsMouse || hmCollapsedDecadeRow.activeFocus)
                                               ? root.themeObj.accent
                                               : (root.themeObj.colors.muted || root.themeObj.foreground)
                                        verticalAlignment: Text.AlignVCenter

                                        TextMetrics {
                                            id: heatmapDecadeMinimumText
                                            text: heatmapDecadeLabel.text
                                            font.family: heatmapDecadeLabel.font.family
                                            font.pixelSize: heatmapDecadeLabel.minimumPixelSize
                                            font.weight: heatmapDecadeLabel.font.weight
                                            font.italic: heatmapDecadeLabel.font.italic
                                            font.letterSpacing: heatmapDecadeLabel.font.letterSpacing
                                            font.kerning: heatmapDecadeLabel.font.kerning
                                        }
                                    }

                                    // Compact sparkline when Auto-Peek is collapsed
                                    Rectangle {
                                        visible: !heatmapPanel.expanded
                                        Layout.preferredWidth: Math.max(4, Math.round((Number(hmDecadeSlot.modelData.count || 0) / Math.max(1, Number(hmDecadeSlot.modelData.maxDecadeCount || 1))) * 10))
                                        Layout.preferredHeight: 4
                                        radius: 2
                                        color: root.themeObj.accent
                                        opacity: (hmDecadeMouse.containsMouse || hmCollapsedDecadeRow.activeFocus) ? 0.95 : 0.55
                                    }

                                    // 10 chronological year-intensity cells (0..9) when expanded
                                    RowLayout {
                                        visible: heatmapPanel.expanded
                                        Layout.fillWidth: true
                                        Layout.fillHeight: true
                                        spacing: 2

                                        Repeater {
                                            model: (!hmDecadeSlot.isActiveDecade && heatmapPanel.expanded) ? 10 : 0

                                            delegate: Rectangle {
                                                required property int index
                                                readonly property int yearCount: Number(hmDecadeSlot.modelData.slotCounts[index] || 0)
                                                readonly property bool hasPhotos: yearCount > 0
                                                readonly property real intensity: hasPhotos
                                                    ? (0.25 + 0.75 * Math.pow(yearCount / Math.max(1, Number(hmDecadeSlot.modelData.maxYearCount || 1)), 0.65))
                                                    : 0.0

                                                Layout.fillWidth: true
                                                Layout.fillHeight: true
                                                Layout.maximumHeight: 14
                                                Layout.alignment: Qt.AlignVCenter
                                                radius: 2
                                                color: hasPhotos
                                                       ? Qt.rgba(root.themeObj.accent.r, root.themeObj.accent.g, root.themeObj.accent.b, intensity)
                                                       : (root.themeObj.colors.selection || root.themeObj.background)
                                                opacity: hasPhotos ? 1.0 : 0.24
                                            }
                                        }
                                    }
                                }

                                MouseArea {
                                    id: hmDecadeMouse
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    onEntered: root.showCallout(hmCollapsedDecadeRow, root.formatDecade(hmDecadeSlot.decadeValue), Number(hmDecadeSlot.modelData.count || 0))
                                    onClicked: hmCollapsedDecadeRow.activateDecade(false)
                                }
                            }
                        }
                    }
                }
            }

            NearbyStop { active: root.nearbyCount > 0 && root.isHeatmap }
        }
    }

    // Floating date + photo-count preview pill anchored beside the rail
    Rectangle {
        id: calloutPill
        objectName: "timelineCallout"
        visible: root.calloutVisible
        z: 30
        anchors.right: parent.left
        anchors.rightMargin: root.isHeatmap && !root.heatmapPinned && root.heatmapPeekHovered
                             ? (heatmapPanel.width - root.restingWidth + 10) : 10
        y: Math.round(root.calloutY - height / 2)
        width: calloutCol.implicitWidth + 22
        height: calloutCol.implicitHeight + 12
        radius: Math.min(8, root.themeObj.radius + 2)
        color: root.themeObj.colors.lighter_background || root.themeObj.background
        border.width: 1
        border.color: root.themeObj.accent

        ColumnLayout {
            id: calloutCol
            anchors.centerIn: parent
            spacing: 1

            Label {
                text: root.calloutDate
                font.pixelSize: 12
                font.bold: true
                color: root.themeObj.foreground
            }
            Label {
                text: root.calloutMeta
                font.pixelSize: 10
                font.bold: true
                color: root.themeObj.accent
            }
        }
    }
}

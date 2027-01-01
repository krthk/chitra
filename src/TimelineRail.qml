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
    readonly property var themeObj: theme // for the tests
    property bool photosOnly: false
    property real surfaceScale: 1.0
    // The groups below a search's own photos, which aren't by date: the last stops, below the years (#915). Each is a
    // {day, name, stop, title, count}, and the active one's day is activeYear. There are no years beside those of a
    // ranking (#994), so nothing to show in another style.
    property var groupsBelow: []
    readonly property bool hasYears: yearBuckets.length > 0

    signal jumpToYearMonthRequested(int year, int month, string label)
    signal jumpToYearRequested(int year)
    signal jumpToGroupBelowRequested(int day)
    signal toggleStyleRequested()
    signal toggleHeatmapPinnedRequested()

    readonly property bool isHeatmap: timelineStyle === "heatmap" && hasYears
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
    property bool dragging: false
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

    readonly property int belowBandHeight: Math.round(24 * surfaceScale)
    readonly property int belowReserve: groupsBelow.length * (belowBandHeight + 3 + 4) // divider, gap and the column's spacing
    // Usable vertical budget below the top toggle row (derived from root.height to avoid layout loops).
    readonly property real usableRailHeight: Math.max(0, root.height - 38 - belowReserve)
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
        if (root.selectedDecade >= 0 && buckets.some(bucket => bucket.decade === root.selectedDecade))
            return root.selectedDecade
        if (root.activeYear < 0)
            return buckets[buckets.length - 1].decade // the one next to it
        if (root.activeYear > 0) {
            const target = Math.floor(root.activeYear / 10) * 10
            if (buckets.some(bucket => bucket.decade === target))
                return target
        }
        return buckets[0].decade
    }

    readonly property int decadeCount: decadeBuckets.length
    readonly property int otherDecadeCount: Math.max(1, decadeCount - 1)
    readonly property int activeDecadeYears: decadeBuckets.find(bucket => bucket.decade === activeDecade)?.years.length ?? 1
    readonly property int collapsedDecadeMinH: decadeCount > 10 ? 11 : (decadeCount > 6 ? 12 : 16)
    readonly property int decadeSpacing: decadeCount > 6 ? 1 : 2
    readonly property int totalDecadeSpacing: Math.max(0, decadeCount - 1) * decadeSpacing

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
        dragging = false
        cancelFocusHandoffs()
    }
    onGranularityChanged: {
        cancelFocusHandoffs()
        if (granularity === "years")
            expandedYear = -1
    }
    function foldInactiveYear() {
        if (decadeCollapsed && expandedYear > 0 && Math.floor(expandedYear / 10) * 10 !== activeDecade)
            expandedYear = -1
    }
    onDecadeCollapsedChanged: {
        queueActiveGroupReveal()
        cancelFocusHandoffs()
        foldInactiveYear()
        hideCallout()
    }
    onActiveDecadeChanged: {
        queueActiveGroupReveal()
        foldInactiveYear()
    }

    function formatDecade(decade) {
        return qsTr("%1s").arg(decade)
    }

    function showCallout(item, dateText, count) {
        const mapped = item.mapToItem(root, 0, item.height / 2)
        calloutY = Math.max(26, Math.min(root.height - 26, mapped.y))
        calloutDate = dateText
        calloutMeta = countText(count)
        calloutVisible = true
    }

    function countText(count) {
        return count <= 0 ? qsTr("No photos")
            : root.photosOnly ? qsTr("%Ln photos", "", count) : qsTr("%Ln items", "", count)
    }

    function hideCallout() {
        calloutVisible = false
    }

    // The month or stop a drag last went to.
    property Item scrubbed: null

    function jumpToMonth(month) {
        jumpToYearMonthRequested(Number(month.year), Number(month.month), String(month.label))
    }
    // Emitted before dragging starts: the press is the jump, the drag scrubs.
    function pressMonth(item, month) {
        selectDecadeForJump(Math.floor(Number(month.year) / 10) * 10)
        jumpToMonth(month)
        scrubbed = item
        dragging = true
    }

    function openDecade(bucket, transferFocus) {
        expandedYear = -1
        selectDecadeForJump(Number(bucket.decade))
        if (transferFocus)
            pendingFocusDecade = Number(bucket.decade)
        jumpToYearRequested(Number(bucket.maxYear))
    }

    // A press on one of them goes on as a drag along the rail. Its own area keeps the pointer, so the others don't
    // see it pass, and goes away when the year it is in folds up: the drag is followed here, over them.
    Item {
        anchors.fill: root.isHeatmap ? heatmapPanel : root
        z: 1000
        PointHandler {
            target: null
            acceptedButtons: Qt.LeftButton
            onPointChanged: {
                if (active && root.dragging)
                    root.scrubTo(point.scenePosition)
            }
            onActiveChanged: {
                if (active)
                    return
                root.dragging = false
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

    // A stop on the rail that the keyboard reaches too.
    component RailStop: Rectangle {
        property string name: ""
        signal activated() // by a key or a screen reader
        color: "transparent"
        activeFocusOnTab: true
        onActiveFocusChanged: if (activeFocus) root.revealKeyboardFocus(this)
        Accessible.role: Accessible.Button
        Accessible.name: name
        Accessible.onPressAction: activated()
        Keys.onReturnPressed: activated()
        Keys.onEnterPressed: activated()
        Keys.onSpacePressed: activated()
    }

    // Shared Ribbon year band (used both in flat mode and inside the unpacked active decade).
    component RibbonYearBand: RailStop {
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

        function pointedAt() {
            if (root.granularity === "years" || !allowInlineExpand)
                root.showCallout(yearBand, String(yearData.yearLabel), Number(yearData.count || 0))
            else
                root.expandedYear = yearValue
        }

        function scrub() {
            if (root.granularity === "years" || !allowInlineExpand)
                activateYear()
            else
                root.expandedYear = yearValue
        }

        objectName: "timelineYear_" + yearValue
        Layout.fillWidth: true
        Layout.fillHeight: !isExpanded
        Layout.minimumHeight: isExpanded ? expandedHeight : minCollapsedHeight
        Layout.preferredHeight: isExpanded ? expandedHeight : -1
        radius: Math.min(5, theme.radius)
        clip: true
        color: isExpanded
               ? theme.colors.lighter_background
               : (isActiveYear ? theme.colors.selection : "transparent")
        border.width: (isExpanded || activeFocus) ? 1 : 0
        border.color: theme.accent

        name: String(yearData.yearLabel || "")
        onActivated: activateYear()

        // Hovering anywhere on the year band locks expansion with hysteresis
        HoverHandler {
            onHoveredChanged: if (hovered) yearBand.pointedAt()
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
                               ? theme.accent
                               : theme.colors.muted
                        Layout.fillWidth: true
                        verticalAlignment: Text.AlignVCenter
                    }

                    Rectangle {
                        Layout.preferredWidth: yearBand.barW
                        Layout.preferredHeight: 4
                        radius: 2
                        color: theme.accent
                        opacity: (yearBand.isActiveYear || yearBand.isExpanded) ? 0.95 : 0.42
                    }
                }

                MouseArea {
                    anchors.fill: parent
                    hoverEnabled: true
                    onEntered: yearBand.pointedAt()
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
                            root.jumpToMonth(mData)
                        }

                        objectName: "timelineMonth_" + mData.year + "_" + mData.month
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        Layout.minimumHeight: root.monthRowMinHeight
                        radius: Math.min(3, theme.radius)
                        color: feMonthMouse.containsMouse
                               ? theme.accent
                               : (isActiveMonth ? theme.colors.selection : "transparent")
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
                                       ? theme.accentForeground
                                       : (feMonthRow.isActiveMonth ? theme.accent : theme.foreground)
                                Layout.fillWidth: true
                                elide: Text.ElideRight
                            }

                            Rectangle {
                                visible: feMonthRow.pipW > 0
                                Layout.preferredWidth: feMonthRow.pipW
                                Layout.preferredHeight: 3
                                radius: 1.5
                                color: feMonthMouse.containsMouse
                                       ? theme.accentForeground
                                       : theme.accent
                                opacity: feMonthMouse.containsMouse ? 0.9 : 0.65
                            }
                        }

                        MouseArea {
                            id: feMonthMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            onEntered: root.showCallout(feMonthRow, String(feMonthRow.mData.fullLabel || feMonthRow.mData.label), Number(feMonthRow.mData.count || 0))
                            onPressed: root.pressMonth(feMonthRow, feMonthRow.mData)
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
        radius: Math.min(3, theme.radius)
        color: isActiveYear ? Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, 0.12) : "transparent"

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: 2
            anchors.rightMargin: 2
            spacing: 4

            // Year button
            RailStop {
                id: hmYearBtn
                objectName: "heatmapYear_" + hmYearRow.yearValue
                Layout.preferredWidth: root.hmYearColW
                Layout.fillHeight: true

                function activateYear() {
                    root.selectDecadeForJump(Math.floor(hmYearRow.yearValue / 10) * 10)
                    root.jumpToYearRequested(hmYearRow.yearValue)
                }
                function scrub() { activateYear() }

                name: String(hmYearRow.yearData.yearLabel || "")
                onActivated: activateYear()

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
                           ? theme.accent
                           : theme.colors.muted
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
                color: theme.accent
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
                                root.jumpToMonth(modelData)
                        }

                        objectName: "heatmapMonth_" + modelData.year + "_" + modelData.month
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        Layout.maximumHeight: 18
                        Layout.alignment: Qt.AlignVCenter
                        radius: 2
                        color: hasPhotos
                               ? Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, intensity)
                               : theme.colors.selection
                        opacity: hasPhotos ? 1.0 : 0.28
                        border.width: (isActiveMonth || hmCellMouse.containsMouse) ? 1.5 : 0
                        border.color: theme.foreground

                        Accessible.role: Accessible.Button
                        Accessible.name: String(modelData.fullLabel || modelData.label || "")

                        MouseArea {
                            id: hmCellMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            onEntered: root.showCallout(hmCell, String(hmCell.modelData.fullLabel || hmCell.modelData.label), Number(hmCell.modelData.count || 0))
                            onPressed: root.pressMonth(hmCell, hmCell.modelData)
                        }
                    }
                }
            }
        }
    }

    // The last stops, in either style. One isn't built without its group, and stays, with the keyboard, while the counts
    // change: a list of the groups as the model would make them all anew.
    component StopsBelow: Repeater {
        id: stopsBelow
        required property bool shown
        model: ["Best", "More", "Partial", "Nearby"] // the names PhotoRowModel::groupsBelow has
        delegate: Loader {
            id: stopBelow
            required property string modelData
            readonly property var group: root.groupsBelow.find(group => group.name === modelData)
            readonly property string title: group?.title ?? ""
            readonly property int count: group?.count ?? 0
            readonly property string stopName: "timeline" + modelData
            readonly property bool current: count > 0 && root.activeYear === group.day

            active: stopsBelow.shown && count > 0
            visible: active
            Layout.fillWidth: true
            Layout.preferredHeight: root.belowBandHeight + 3
            sourceComponent: Item {
                Rectangle {
                    objectName: stopBelow.stopName + "Divider"
                    width: parent.width
                    height: 1
                    color: theme.colors.selection
                }
                Rectangle {
                    id: bandBelow
                    objectName: stopBelow.stopName
                    readonly property bool lit: stopBelow.current || activeFocus || bandMouse.containsMouse

                    function activate() {
                        root.selectDecadeForJump(-1)
                        root.jumpToGroupBelowRequested(stopBelow.group.day)
                    }
                    function scrub() {
                        root.showCallout(bandBelow, stopBelow.title, stopBelow.count)
                        activate()
                    }

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    height: root.belowBandHeight
                    radius: Math.min(5, theme.radius)
                    color: stopBelow.current ? theme.colors.selection
                        : bandMouse.containsMouse ? theme.colors.lighter_background
                        : "transparent"
                    border.width: activeFocus ? 1 : 0
                    border.color: theme.accent
                    activeFocusOnTab: true

                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("%1, %2").arg(stopBelow.title).arg(root.countText(stopBelow.count))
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
                        text: stopBelow.group?.stop ?? ""
                        font.pixelSize: root.yearLabelPx
                        font.bold: bandBelow.lit
                        color: bandBelow.lit ? theme.accent : theme.colors.muted
                    }

                    MouseArea {
                        id: bandMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        onEntered: root.showCallout(bandBelow, stopBelow.title, stopBelow.count)
                        onPressed: {
                            bandBelow.activate()
                            root.scrubbed = bandBelow
                            root.dragging = true
                        }
                    }
                }
            }
        }
    }

    // The heading of the unpacked decade; `band` is what stands for the decade while it is packed.
    component DecadeHeader: RailStop {
        id: decadeHeader
        required property Item slot
        required property Item band
        Layout.fillWidth: true
        Layout.preferredHeight: 13
        Layout.maximumHeight: 13
        radius: Math.min(3, theme.radius)
        color: activeFocus ? theme.colors.selection : "transparent"
        name: root.formatDecade(slot.decadeValue)
        onActivated: {
            if (!root.isHeatmap)
                root.hideCallout()
            root.openDecade(slot.modelData, false)
        }

        function claimPendingFocus() {
            if (slot.isActiveDecade && root.pendingFocusDecade === slot.decadeValue) {
                const generation = root.focusGeneration
                Qt.callLater(() => {
                    if (generation === root.focusGeneration && decadeHeader.visible
                            && slot.isActiveDecade && root.pendingFocusDecade === slot.decadeValue) {
                        decadeHeader.forceActiveFocus(Qt.TabFocusReason)
                        root.pendingFocusDecade = -1
                    }
                })
            }
        }

        Connections {
            target: root
            function onPendingFocusDecadeChanged() { decadeHeader.claimPendingFocus() }
            function onActiveDecadeChanged() { decadeHeader.claimPendingFocus() }
        }

        // A hidden header keeps Qt focus unless we move it to its visible band.
        Connections {
            target: decadeHeader.slot
            function onIsActiveDecadeChanged() {
                const slot = decadeHeader.slot, band = decadeHeader.band
                if (slot.isActiveDecade && band.activeFocus) {
                    root.pendingFocusDecade = slot.decadeValue
                    decadeHeader.claimPendingFocus()
                }
                if (!slot.isActiveDecade && decadeHeader.activeFocus) {
                    const generation = root.focusGeneration
                    Qt.callLater(() => {
                        if (generation === root.focusGeneration && !slot.isActiveDecade && band.visible)
                            band.forceActiveFocus(Qt.OtherFocusReason)
                    })
                }
            }
        }

        Label {
            anchors.fill: parent
            anchors.leftMargin: 3
            anchors.rightMargin: 3
            text: decadeHeader.name
            font.pixelSize: 9
            font.bold: true
            fontSizeMode: Text.HorizontalFit
            minimumPixelSize: 7
            color: theme.accent
            verticalAlignment: Text.AlignVCenter
        }

        MouseArea {
            anchors.fill: parent
            hoverEnabled: true
            onEntered: root.showCallout(decadeHeader.slot.activeGroup, decadeHeader.name, Number(decadeHeader.slot.modelData.count))
            onClicked: decadeHeader.activated()
        }
    }

    // A packed decade.
    component DecadeBand: RailStop {
        id: decadeBand
        required property Item slot
        readonly property bool hovered: bandMouse.containsMouse
        readonly property bool lit: hovered || activeFocus
        readonly property real share: Number(slot.modelData.count) / Math.max(1, Number(slot.modelData.maxDecadeCount))
        visible: !slot.isActiveDecade
        anchors.fill: parent
        border.width: activeFocus ? 1.5 : hovered ? 1 : 0
        name: root.formatDecade(slot.decadeValue)
        onActivated: open(true)
        function open(transferFocus) {
            root.hideCallout()
            root.openDecade(slot.modelData, transferFocus)
        }
        function scrub() { open(false) }

        MouseArea {
            id: bandMouse
            anchors.fill: parent
            hoverEnabled: true
            // Any expanded year above stays as it is, so this decade never shifts away from the pointer before the click.
            onEntered: root.showCallout(decadeBand, decadeBand.name, Number(decadeBand.slot.modelData.count))
            onClicked: decadeBand.open(false)
        }
    }

    // It shrinks to fit, but never below what its smallest size needs.
    component DecadeLabel: Label {
        id: decadeLabel
        required property DecadeBand band
        Layout.minimumWidth: Math.ceil(minimumText.width)
        text: band.name
        font.bold: true
        fontSizeMode: Text.HorizontalFit
        color: band.lit ? theme.accent : theme.colors.muted
        verticalAlignment: Text.AlignVCenter
        TextMetrics {
            id: minimumText
            text: decadeLabel.text
            font.family: decadeLabel.font.family
            font.pixelSize: decadeLabel.minimumPixelSize
            font.weight: decadeLabel.font.weight
            font.italic: decadeLabel.font.italic
            font.letterSpacing: decadeLabel.font.letterSpacing
            font.kerning: decadeLabel.font.kerning
        }
    }

    component RailToggle: Rectangle {
        id: toggle
        property string name: ""
        property string tip: ""
        property alias text: toggleLabel.text
        property bool lit: hovered
        property bool bold: true
        readonly property bool hovered: toggleMouse.containsMouse
        signal clicked()
        Layout.fillHeight: true
        radius: Math.min(4, theme.radius)
        color: hovered ? theme.colors.selection : theme.colors.lighter_background
        border.width: 1
        border.color: theme.colors.selection
        Accessible.role: Accessible.Button
        Accessible.name: name
        ToolTip.visible: hovered
        ToolTip.delay: 350
        ToolTip.text: tip

        Label {
            id: toggleLabel
            anchors.centerIn: parent
            width: parent.width - 6
            horizontalAlignment: Text.AlignHCenter
            elide: Text.ElideRight
            fontSizeMode: Text.HorizontalFit
            minimumPixelSize: 8
            font.pixelSize: root.yearLabelPx
            font.bold: toggle.bold
            color: toggle.lit ? theme.accent : theme.colors.muted
        }

        MouseArea {
            id: toggleMouse
            anchors.fill: parent
            hoverEnabled: true
            onClicked: toggle.clicked()
        }
    }

    // Subtle divider along the inner edge of the rail
    Rectangle {
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        width: 1
        color: theme.colors.selection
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
        color: theme.background

        // Tracks pointer exit cleanly so the expanded year collapses when leaving the rail.
        HoverHandler {
            readonly property bool left: !hovered && !root.dragging // a drag can end beside the rail
            onLeftChanged: {
                if (left && !root.isHeatmap) { // a drag along the other style ends here too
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
            RailToggle {
                objectName: "timelineStyleToggle"
                visible: root.hasYears
                Layout.fillWidth: true
                Layout.fillHeight: false
                Layout.preferredHeight: 22
                Layout.maximumHeight: 22
                name: qsTr("Show timeline as a grid")
                tip: qsTr("Show timeline as a grid (T)")
                text: qsTr("Grid")
                onClicked: root.toggleStyleRequested()
            }

            // Flat years view when all populated years fit comfortably in the rail.
            ColumnLayout {
                id: fisheyeYearsCol
                visible: root.hasYears && !root.decadeCollapsed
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
                    spacing: root.decadeSpacing

                    readonly property int activeYearMinH: root.decadeCount > 6 ? 10 : 13
                    // Active box chrome: top+bottom padding (4) + header (13) + header-to-years gap (1) = 18 px.
                    readonly property real activeBoxChrome: 18
                    readonly property real otherDecadesFloor: Math.max(0, root.decadeCount - 1) * root.collapsedDecadeMinH + root.totalDecadeSpacing
                    readonly property real activeOtherYearsFloor: Math.max(0, root.activeDecadeYears - 1) * (activeYearMinH + 1)
                    readonly property real availableForExpandedYear: Math.floor(height - otherDecadesFloor - activeOtherYearsFloor - activeBoxChrome)
                    readonly property bool canExpandYearInline: availableForExpandedYear >= root.minimumExpandedYearHeight
                    readonly property bool activeHasExpandedYear: canExpandYearInline
                                                                  && root.expandedYear > 0
                                                                  && root.granularity !== "years"
                                                                  && Math.floor(root.expandedYear / 10) * 10 === root.activeDecade
                    readonly property real activeExpandedMonthH: Math.max(root.minimumExpandedYearHeight, Math.min(184, availableForExpandedYear))
                    readonly property real activeRestMinH: activeBoxChrome + root.activeDecadeYears * activeYearMinH + Math.max(0, root.activeDecadeYears - 1)
                    readonly property real activeExpandedTotalH: activeBoxChrome + activeOtherYearsFloor + activeExpandedMonthH
                    readonly property real activeTargetH: activeHasExpandedYear
                        ? activeExpandedTotalH
                        : Math.max(activeRestMinH, Math.min(Math.floor((height - otherDecadesFloor) * 0.85), Math.floor(height * 0.50), activeBoxChrome + root.activeDecadeYears * 24))
                    readonly property real collapsedTargetH: Math.max(
                        root.collapsedDecadeMinH,
                        Math.floor((height - activeTargetH - root.totalDecadeSpacing) / root.otherDecadeCount)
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
                                : root.collapsedDecadeMinH
                            Layout.preferredHeight: isActiveDecade
                                ? fisheyeDecadesCol.activeTargetH
                                : fisheyeDecadesCol.collapsedTargetH

                            // Active decade: unpacked inline as individual RibbonYearBand rows
                            Rectangle {
                                id: activeDecadeBox
                                visible: decadeSlot.isActiveDecade
                                anchors.fill: parent
                                radius: Math.min(6, theme.radius + 1)
                                color: theme.colors.lighter_background
                                border.width: 1
                                border.color: Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, 0.5)
                                clip: true

                                ColumnLayout {
                                    anchors.fill: parent
                                    anchors.margins: 2
                                    spacing: 1

                                    // Decade group header (clicking or keyboard activates top of decade)
                                    DecadeHeader {
                                        objectName: "timelineDecadeHeader_" + decadeSlot.decadeValue
                                        slot: decadeSlot
                                        band: collapsedDecadeBand

                                        Rectangle {
                                            anchors.left: parent.left
                                            anchors.right: parent.right
                                            anchors.bottom: parent.bottom
                                            height: 1
                                            color: theme.colors.selection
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
                            DecadeBand {
                                id: collapsedDecadeBand
                                objectName: "timelineDecade_" + decadeSlot.decadeValue
                                slot: decadeSlot
                                radius: Math.min(5, theme.radius)
                                clip: true
                                color: lit ? theme.colors.lighter_background : "transparent"
                                border.color: activeFocus ? theme.accent : theme.colors.selection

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

                                        DecadeLabel {
                                            band: collapsedDecadeBand
                                            font.pixelSize: 10
                                            minimumPixelSize: 8
                                            Layout.fillWidth: true
                                        }

                                        Rectangle {
                                            Layout.preferredWidth: Math.max(4, Math.round(collapsedDecadeBand.share * 16))
                                            Layout.preferredHeight: 4
                                            radius: 2
                                            color: theme.accent
                                            opacity: collapsedDecadeBand.lit ? 0.9 : 0.45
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
                                                color: populated ? theme.accent : theme.colors.selection
                                                opacity: populated ? 0.6 : 0.35
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            StopsBelow { shown: !root.isHeatmap }

            Item { // without years, the stops are at the top
                visible: !root.hasYears
                Layout.fillHeight: true
            }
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
        color: theme.background
        border.width: (!root.heatmapPinned && expanded) ? 1 : 0
        border.color: theme.accent

        HoverHandler {
            readonly property bool left: !hovered && !root.dragging
            onHoveredChanged: root.heatmapPeekHovered = hovered
            onLeftChanged: if (left && root.isHeatmap) root.hideCallout()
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

                RailToggle {
                    objectName: "heatmapStyleToggle"
                    Layout.fillWidth: true
                    name: qsTr("Show timeline as a ribbon")
                    tip: qsTr("Show timeline as a ribbon (T)")
                    text: heatmapPanel.expanded ? qsTr("Ribbon") : "≡"
                    onClicked: root.toggleStyleRequested()
                }

                RailToggle {
                    objectName: "heatmapPinToggle"
                    visible: heatmapPanel.expanded
                    Layout.preferredWidth: 58
                    border.color: root.heatmapPinned ? theme.accent : theme.colors.selection
                    name: root.heatmapPinned ? qsTr("Hide timeline when not in use") : qsTr("Keep timeline open")
                    tip: name
                    text: root.heatmapPinned ? qsTr("Pinned") : qsTr("Peek")
                    lit: root.heatmapPinned
                    bold: root.heatmapPinned
                    onClicked: root.toggleHeatmapPinnedRequested()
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
                            color: theme.colors.muted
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
                    readonly property real minimumRestingHeight: activeMinH + Math.max(0, root.decadeCount - 1) * root.collapsedDecadeMinH + root.totalDecadeSpacing
                    spacing: root.decadeSpacing

                    // Derive the budget from the rail, never from the layout sized by these hints.
                    readonly property real availableHeight: Math.max(0, root.height - 42 - root.belowReserve - (heatmapPanel.expanded ? 18 : 0))
                    readonly property int activeRowMinH: root.decadeCount > 6 ? 10 : 12
                    readonly property real activeMinH: 18 + root.activeDecadeYears * activeRowMinH + Math.max(0, root.activeDecadeYears - 1)
                    readonly property real activeTargetH: Math.max(
                        activeMinH,
                        Math.min(Math.floor(availableHeight * 0.56), 20 + root.activeDecadeYears * 22)
                    )
                    readonly property real collapsedTargetH: Math.max(
                        root.collapsedDecadeMinH,
                        Math.floor((availableHeight - activeTargetH - root.totalDecadeSpacing) / root.otherDecadeCount)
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
                            Layout.minimumHeight: isActiveDecade ? hmDecadesCol.activeMinH : root.collapsedDecadeMinH
                            Layout.preferredHeight: isActiveDecade
                                ? hmDecadesCol.activeTargetH
                                : hmDecadesCol.collapsedTargetH

                            // Active decade unpacked into Year x Month rows
                            Rectangle {
                                id: hmActiveDecadeBox
                                visible: hmDecadeSlot.isActiveDecade
                                anchors.fill: parent
                                radius: Math.min(5, theme.radius)
                                color: theme.colors.lighter_background
                                border.width: 1
                                border.color: Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, 0.45)
                                clip: true

                                ColumnLayout {
                                    anchors.fill: parent
                                    anchors.margins: 2
                                    spacing: 1

                                    DecadeHeader {
                                        objectName: "heatmapDecadeHeader_" + hmDecadeSlot.decadeValue
                                        slot: hmDecadeSlot
                                        band: hmCollapsedDecadeRow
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
                            DecadeBand {
                                id: hmCollapsedDecadeRow
                                objectName: "heatmapDecade_" + hmDecadeSlot.decadeValue
                                slot: hmDecadeSlot
                                radius: Math.min(4, theme.radius)
                                color: lit ? theme.colors.selection : theme.colors.lighter_background
                                border.color: theme.accent

                                RowLayout {
                                    anchors.fill: parent
                                    anchors.leftMargin: 3
                                    anchors.rightMargin: 3
                                    spacing: 4

                                    DecadeLabel {
                                        band: hmCollapsedDecadeRow
                                        Layout.preferredWidth: root.hmYearColW
                                        font.pixelSize: root.yearLabelPx
                                        minimumPixelSize: 7
                                    }

                                    // Compact sparkline when Auto-Peek is collapsed
                                    Rectangle {
                                        visible: !heatmapPanel.expanded
                                        Layout.preferredWidth: Math.max(4, Math.round(hmCollapsedDecadeRow.share * 10))
                                        Layout.preferredHeight: 4
                                        radius: 2
                                        color: theme.accent
                                        opacity: hmCollapsedDecadeRow.lit ? 0.95 : 0.55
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
                                                       ? Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, intensity)
                                                       : theme.colors.selection
                                                opacity: hasPhotos ? 1.0 : 0.24
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            StopsBelow { shown: root.isHeatmap }
        }
    }

    // Floating date + photo-count preview pill anchored beside the rail
    Rectangle {
        objectName: "timelineCallout"
        visible: root.calloutVisible
        z: 30
        anchors.right: parent.left
        anchors.rightMargin: root.isHeatmap && !root.heatmapPinned && root.heatmapPeekHovered
                             ? (heatmapPanel.width - root.restingWidth + 10) : 10
        y: Math.round(root.calloutY - height / 2)
        width: calloutCol.implicitWidth + 22
        height: calloutCol.implicitHeight + 12
        radius: Math.min(8, theme.radius + 2)
        color: theme.colors.lighter_background
        border.width: 1
        border.color: theme.accent

        ColumnLayout {
            id: calloutCol
            anchors.centerIn: parent
            spacing: 1

            Label {
                text: root.calloutDate
                font.pixelSize: 12
                font.bold: true
                color: theme.foreground
            }
            Label {
                text: root.calloutMeta
                font.pixelSize: 10
                font.bold: true
                color: theme.accent
            }
        }
    }
}

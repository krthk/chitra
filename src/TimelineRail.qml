pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// Right-edge all-in-one-page timeline navigator.
// Fits every year in the catalog vertically with zero rail scrolling, and lets the user
// switch between Elastic Fisheye Ribbon (default) and 2D Year x Month Heatmap Matrix.
Item {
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

    signal jumpToYearMonthRequested(int year, int month, string label)
    signal jumpToYearRequested(int year)
    signal toggleStyleRequested()
    signal toggleHeatmapPinnedRequested()

    readonly property bool isHeatmap: timelineStyle === "heatmap"
    readonly property int restingWidth: isHeatmap ? (heatmapPinned ? 178 : 58) : 76
    width: restingWidth

    property int expandedYear: -1
    property bool fisheyeDragging: false
    property bool heatmapDragging: false
    property bool heatmapPeekHovered: false

    // Floating callout state (shown on hover/scrub beside the rail)
    property bool calloutVisible: false
    property real calloutY: 0
    property string calloutDate: ""
    property string calloutMeta: ""

    onTimelineStyleChanged: {
        expandedYear = -1
        calloutVisible = false
        fisheyeDragging = false
        heatmapDragging = false
    }
    onGranularityChanged: {
        if (granularity === "years")
            expandedYear = -1
    }

    function showCallout(item, dateText, count) {
        const _lang = root.languageKey
        const mapped = item.mapToItem(root, 0, item.height / 2)
        calloutY = Math.max(26, Math.min(root.height - 26, mapped.y))
        calloutDate = dateText
        calloutMeta = count > 0 ? qsTr("%Ln photos", "", count) : qsTr("No photos")
        calloutVisible = true
    }

    function hideCallout() {
        calloutVisible = false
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
            id: fisheyeHover
            onHoveredChanged: {
                if (!hovered && !root.fisheyeDragging) {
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
                    return qsTr("Switch to 2D heatmap timeline")
                }

                Label {
                    anchors.centerIn: parent
                    text: {
                        const _lang = root.languageKey
                        return qsTr("Grid")
                    }
                    font.pixelSize: 10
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
                    return qsTr("Switch to 2D heatmap timeline (T)")
                }
            }

            // All years stacked vertically to fit 100% of the rail height (zero scrolling)
            ColumnLayout {
                id: fisheyeYearsCol
                Layout.fillWidth: true
                Layout.fillHeight: true
                spacing: 2

                // Height each year gets when none is expanded.
                readonly property int yearCount: root.yearBuckets ? root.yearBuckets.length : 0
                readonly property real restingBandHeight: yearCount > 0
                    ? (height - spacing * (yearCount - 1)) / yearCount : 0

                Repeater {
                    // Only the visible style builds its per-year delegates (~10 MB at 300k).
                    model: root.isHeatmap ? [] : root.yearBuckets

                    delegate: Rectangle {
                        id: yearBand
                        required property var modelData
                        required property int index

                        readonly property int yearValue: Number(modelData.year || 0)
                        readonly property bool isActiveYear: yearValue === root.activeYear
                        readonly property bool isExpanded: root.expandedYear === yearValue && root.granularity !== "years"
                        // Never shorter than the resting band: in a library spanning only a few
                        // years, shrinking the hovered year would slide it out from under a still
                        // cursor, expand the neighbour instead, and flicker between the two.
                        readonly property real expandedHeight: Math.max(
                            fisheyeYearsCol.restingBandHeight,
                            Math.min(204, Math.max(128, Math.floor(fisheyeYearsCol.height * 0.44))))
                        readonly property int barMaxW: 18
                        readonly property int barW: Math.max(4, Math.round((Number(modelData.count || 0) / Math.max(1, Number(modelData.maxYearCount || 1))) * barMaxW))

                        objectName: "timelineYear_" + yearValue
                        Layout.fillWidth: true
                        Layout.fillHeight: !isExpanded
                        Layout.minimumHeight: isExpanded ? expandedHeight : 14
                        Layout.preferredHeight: isExpanded ? expandedHeight : -1
                        radius: Math.min(5, root.themeObj.radius)
                        clip: true
                        color: isExpanded
                               ? (root.themeObj.colors.lighter_background || root.themeObj.colors.selection)
                               : (isActiveYear ? root.themeObj.colors.selection : "transparent")
                        border.width: isExpanded ? 1 : 0
                        border.color: root.themeObj.accent

                        Accessible.role: Accessible.Button
                        Accessible.name: String(modelData.yearLabel || "")

                        // Hovering anywhere on the year band locks expansion with hysteresis
                        HoverHandler {
                            onHoveredChanged: {
                                if (hovered) {
                                    if (root.granularity === "years") {
                                        root.showCallout(yearBand, String(yearBand.modelData.yearLabel), Number(yearBand.modelData.count || 0))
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
                            anchors.topMargin: yearBand.isExpanded ? 3 : 0
                            anchors.bottomMargin: yearBand.isExpanded ? 3 : 0
                            spacing: 1

                            // Year label + volume bar header
                            Item {
                                Layout.fillWidth: true
                                Layout.fillHeight: !yearBand.isExpanded
                                Layout.preferredHeight: yearBand.isExpanded ? 16 : -1

                                RowLayout {
                                    anchors.fill: parent
                                    spacing: 3

                                    Label {
                                        text: String(yearBand.modelData.yearLabel || "")
                                        font.pixelSize: 10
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
                                        if (root.granularity === "years") {
                                            root.showCallout(yearBand, String(yearBand.modelData.yearLabel), Number(yearBand.modelData.count || 0))
                                        } else {
                                            root.expandedYear = yearBand.yearValue
                                        }
                                    }
                                    onClicked: {
                                        if (root.granularity !== "years")
                                            root.expandedYear = yearBand.yearValue
                                        root.jumpToYearRequested(yearBand.yearValue)
                                    }
                                }
                            }

                            // Unfolded 12 months (newest first: Dec -> Jan) when expanded
                            ColumnLayout {
                                visible: yearBand.isExpanded
                                Layout.fillWidth: true
                                Layout.fillHeight: true
                                spacing: 1

                                Repeater {
                                    model: yearBand.isExpanded ? 12 : 0

                                    delegate: Rectangle {
                                        id: feMonthRow
                                        required property int index
                                        readonly property var mData: yearBand.modelData.months[11 - index]
                                        readonly property bool isActiveMonth: Number(mData.year) === root.activeYear
                                                                              && Number(mData.month) === root.activeMonth
                                        readonly property bool hasPhotos: Boolean(mData.hasPhotos)
                                        readonly property int pipW: hasPhotos
                                            ? Math.max(3, Math.round((Number(mData.count || 0) / Math.max(1, Number(yearBand.modelData.maxMonthCount || 1))) * 18))
                                            : 0

                                        objectName: "timelineMonth_" + mData.year + "_" + mData.month
                                        Layout.fillWidth: true
                                        Layout.fillHeight: true
                                        Layout.minimumHeight: 8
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
                                            onEntered: {
                                                root.showCallout(feMonthRow, String(feMonthRow.mData.fullLabel || feMonthRow.mData.label), Number(feMonthRow.mData.count || 0))
                                                if (root.fisheyeDragging)
                                                    root.jumpToYearMonthRequested(Number(feMonthRow.mData.year), Number(feMonthRow.mData.month), String(feMonthRow.mData.label))
                                            }
                                            onPressed: {
                                                // Emitted before dragging starts: the press is the jump, the drag scrubs.
                                                root.jumpToYearMonthRequested(Number(feMonthRow.mData.year), Number(feMonthRow.mData.month), String(feMonthRow.mData.label))
                                                root.fisheyeDragging = true
                                            }
                                            onReleased: root.fisheyeDragging = false
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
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
        width: expanded ? (root.heatmapPinned ? 177 : 184) : 57
        z: expanded && !root.heatmapPinned ? 15 : 1
        color: root.themeObj.background
        border.width: (!root.heatmapPinned && expanded) ? 1 : 0
        border.color: root.themeObj.accent

        HoverHandler {
            onHoveredChanged: {
                root.heatmapPeekHovered = hovered
                if (!hovered && !root.heatmapDragging)
                    root.hideCallout()
            }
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
                        return qsTr("Switch to fisheye timeline")
                    }

                    Label {
                        anchors.centerIn: parent
                        text: {
                            const _lang = root.languageKey
                            return heatmapPanel.expanded ? qsTr("Ribbon") : "≡"
                        }
                        font.pixelSize: 10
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
                        return qsTr("Switch to fisheye ribbon timeline (T)")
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
                        return root.heatmapPinned ? qsTr("Auto-hide heatmap") : qsTr("Pin heatmap")
                    }

                    Label {
                        anchors.centerIn: parent
                        text: {
                            const _lang = root.languageKey
                            return root.heatmapPinned ? qsTr("Pinned") : qsTr("Peek")
                        }
                        font.pixelSize: 10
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

                Item { Layout.preferredWidth: 32 }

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
                            font.pixelSize: 9
                            font.bold: true
                            color: root.themeObj.colors.muted || root.themeObj.foreground
                        }
                    }
                }
            }

            // All years x 12 months grid fitting 100% of the height (zero scrolling)
            ColumnLayout {
                Layout.fillWidth: true
                Layout.fillHeight: true
                spacing: 2

                Repeater {
                    model: root.isHeatmap ? root.yearBuckets : []

                    delegate: Rectangle {
                        id: hmYearRow
                        required property var modelData
                        readonly property int yearValue: Number(modelData.year || 0)
                        readonly property bool isActiveYear: yearValue === root.activeYear

                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        Layout.minimumHeight: 12
                        radius: Math.min(3, root.themeObj.radius)
                        color: isActiveYear ? Qt.rgba(root.themeObj.accent.r, root.themeObj.accent.g, root.themeObj.accent.b, 0.12) : "transparent"

                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: 2
                            anchors.rightMargin: 2
                            spacing: 4

                            // Year button
                            Item {
                                objectName: "heatmapYear_" + hmYearRow.yearValue
                                Layout.preferredWidth: 30
                                Layout.fillHeight: true

                                Accessible.role: Accessible.Button
                                Accessible.name: String(hmYearRow.modelData.yearLabel || "")

                                Label {
                                    anchors.verticalCenter: parent.verticalCenter
                                    anchors.left: parent.left
                                    text: String(hmYearRow.modelData.yearLabel || "")
                                    font.pixelSize: 10
                                    font.bold: hmYearRow.isActiveYear
                                    color: (hmYearMouse.containsMouse || hmYearRow.isActiveYear)
                                           ? root.themeObj.accent
                                           : (root.themeObj.colors.muted || root.themeObj.foreground)
                                }

                                MouseArea {
                                    id: hmYearMouse
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    onEntered: root.showCallout(hmYearRow, String(hmYearRow.modelData.yearLabel), Number(hmYearRow.modelData.count || 0))
                                    onClicked: root.jumpToYearRequested(hmYearRow.yearValue)
                                }
                            }

                            // Compact sparkline when Auto-Peek is collapsed
                            Rectangle {
                                visible: !heatmapPanel.expanded
                                Layout.preferredWidth: Math.max(4, Math.round((Number(hmYearRow.modelData.count || 0) / Math.max(1, Number(hmYearRow.modelData.maxYearCount || 1))) * 14))
                                Layout.preferredHeight: 4
                                radius: 2
                                color: root.themeObj.accent
                                opacity: hmYearRow.isActiveYear ? 1.0 : 0.55
                            }

                            // 12 Month heatmap cells (Jan..Dec)
                            RowLayout {
                                visible: heatmapPanel.expanded
                                Layout.fillWidth: true
                                Layout.fillHeight: true
                                spacing: 2

                                Repeater {
                                    model: hmYearRow.modelData.months

                                    delegate: Rectangle {
                                        id: hmCell
                                        required property var modelData
                                        readonly property bool hasPhotos: Boolean(modelData.hasPhotos)
                                        readonly property bool isActiveMonth: Number(modelData.year) === root.activeYear
                                                                              && Number(modelData.month) === root.activeMonth
                                        readonly property real intensity: hasPhotos
                                            ? (0.24 + 0.76 * Math.pow(Number(modelData.count || 0) / Math.max(1, Number(hmYearRow.modelData.maxMonthCount || 1)), 0.7))
                                            : 0.0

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
                                            onEntered: {
                                                root.showCallout(hmCell, String(hmCell.modelData.fullLabel || hmCell.modelData.label), Number(hmCell.modelData.count || 0))
                                                if (root.heatmapDragging && hmCell.hasPhotos)
                                                    root.jumpToYearMonthRequested(Number(hmCell.modelData.year), Number(hmCell.modelData.month), String(hmCell.modelData.label))
                                            }
                                            onPressed: {
                                                root.jumpToYearMonthRequested(Number(hmCell.modelData.year), Number(hmCell.modelData.month), String(hmCell.modelData.label))
                                                root.heatmapDragging = true
                                            }
                                            onReleased: root.heatmapDragging = false
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Floating date + photo-count preview pill anchored beside the rail
    Rectangle {
        id: calloutPill
        objectName: "timelineCallout"
        visible: root.calloutVisible
        z: 30
        anchors.right: parent.left
        anchors.rightMargin: root.isHeatmap && !root.heatmapPinned && root.heatmapPeekHovered ? 136 : 10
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

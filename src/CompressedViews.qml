pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// Apple Photos-style compressed Years and Months summary views with smart hero collages.
// Clicking a Year card drills into Months at that year; clicking a Month card drills into
// Days at that month.
Item {
    id: root

    property string granularity: "days"
    property var yearSummaries: []
    property var monthSummaries: []
    property var themeObj: null
    property string languageKey: "en"
    property bool photosOnly: false
    property var backendRef: null
    property real surfaceScale: 1.0

    readonly property color bgColor: themeObj ? themeObj.background : "#1e1e2e"
    readonly property color surfaceColor: themeObj ? (themeObj.colors.lighter_background || themeObj.background) : "#313244"
    readonly property color selectionColor: themeObj ? (themeObj.colors.selection || themeObj.background) : "#45475a"
    readonly property color fgColor: themeObj ? themeObj.foreground : "#cdd6f4"
    readonly property color mutedColor: themeObj ? (themeObj.colors.muted || themeObj.foreground) : "#6c7086"
    readonly property color accentColor: themeObj ? themeObj.accent : "#89b4fa"
    readonly property int cornerRadius: themeObj ? themeObj.radius : 6

    signal openYearRequested(int year)
    signal openMonthRequested(int year, int month)
    signal activeDateChanged(int year, int month, string label)
    signal userScroll()
    signal controlWheelRequested(real sceneX, real sceneY, real angleY, real pixelY, int phase)

    readonly property var monthCardMetrics: backendRef
        ? backendRef.computeMonthCardLayout(Math.max(280, width - 28), Screen.width, Screen.devicePixelRatio)
        : ({ columns: 2, cardWidth: 240, cardHeight: 152, gap: 10 })
    readonly property int monthColumns: Number(monthCardMetrics.columns || 2)
    readonly property int monthCardHeight: Number(monthCardMetrics.cardHeight || 152)
    readonly property int monthGap: Number(monthCardMetrics.gap || 10)

    readonly property var yearCardMetrics: backendRef
        ? backendRef.computeYearCardLayout(Math.max(280, width - 32))
        : ({ columns: 1, cardWidth: 600, cardHeight: 236, gap: 14 })
    readonly property int yearColumns: Number(yearCardMetrics.columns || 1)
    readonly property int yearCardHeight: Number(yearCardMetrics.cardHeight || 236)
    readonly property int yearGap: Number(yearCardMetrics.gap || 14)

    // Preserve visible date when repacking 1<->2 year columns or N month columns,
    // and preserve a requested year when it sits in the second column of a 2-up row.
    property int lastVisibleYear: 0
    property int lastVisibleMonth: 0
    property int pinnedActiveYear: 0
    // Likewise for a requested month (year * 100 + month), which may sit beside others in a row.
    property int pinnedActiveMonth: 0

    // Columns the views were last synced at. A repack resets the list to its top, so a
    // sync during it would report the newest date; skip it and restore the date after.
    property int syncedYearColumns: 0
    property int syncedMonthColumns: 0
    Component.onCompleted: {
        syncedYearColumns = yearColumns
        syncedMonthColumns = monthColumns
    }
    onYearColumnsChanged: Qt.callLater(root.restoreAfterRepack)
    onMonthColumnsChanged: Qt.callLater(root.restoreAfterRepack)

    function restoreAfterRepack() {
        // Only the shown view's own columns matter: the hidden one repacking moves nothing.
        const repacked = granularity === "years" ? syncedYearColumns !== yearColumns
                                                 : syncedMonthColumns !== monthColumns
        syncedYearColumns = yearColumns
        syncedMonthColumns = monthColumns
        if (!repacked || lastVisibleYear <= 0)
            syncActiveFromView()
        else if (granularity === "years")
            scrollToYear(lastVisibleYear)
        else if (granularity === "months" && lastVisibleMonth > 0)
            scrollToYearMonth(lastVisibleYear, lastVisibleMonth)
        else if (granularity === "months")
            scrollToYear(lastVisibleYear)
    }

    // Pack yearSummaries into 1- or 2-column rows on wide displays.
    readonly property var packedYearRows: {
        const list = root.yearSummaries || []
        const cols = Math.max(1, root.yearColumns)
        let rows = []
        for (let i = 0; i < list.length; i += cols)
            rows.push({ years: list.slice(i, i + cols) })
        return rows
    }

    // Pack monthSummaries into year header rows + multi-column card rows (~300 months max -> <1 ms).
    readonly property var packedMonthRows: {
        const list = root.monthSummaries || []
        const cols = root.monthColumns
        let rows = []
        let currentYear = -1
        let batch = []

        function flushBatch() {
            if (batch.length === 0)
                return
            rows.push({
                isHeader: false,
                year: batch[0].year,
                month: batch[0].month,
                yearLabel: batch[0].yearLabel,
                label: batch[0].label,
                fullLabel: batch[0].fullLabel,
                months: batch
            })
            batch = []
        }

        for (let i = 0; i < list.length; ++i) {
            const m = list[i]
            if (m.year !== currentYear) {
                flushBatch()
                currentYear = m.year
                let yTotal = 0
                for (let j = i; j < list.length && list[j].year === currentYear; ++j)
                    yTotal += Number(list[j].count || 0)
                rows.push({
                    isHeader: true,
                    year: m.year,
                    month: m.month,
                    yearLabel: m.yearLabel,
                    count: yTotal,
                    label: m.label,
                    fullLabel: m.fullLabel,
                    months: []
                })
            }
            batch.push(m)
            if (batch.length >= cols)
                flushBatch()
        }
        flushBatch()
        return rows
    }

    function scrollToYear(year) {
        if (granularity === "years") {
            pinnedActiveYear = year
            lastVisibleYear = year
            const rows = root.packedYearRows
            for (let i = 0; i < rows.length; ++i) {
                const ys = rows[i].years || []
                for (let j = 0; j < ys.length; ++j) {
                    if (Number(ys[j].year) === year) {
                        yearsList.positionViewAtIndex(i, ListView.Beginning)
                        syncActiveFromView()
                        return
                    }
                }
            }
        } else if (granularity === "months") {
            pinnedActiveYear = 0
            pinnedActiveMonth = 0
            lastVisibleYear = year
            lastVisibleMonth = 0
            const rows = root.packedMonthRows
            for (let i = 0; i < rows.length; ++i) {
                if (Number(rows[i].year) === year) {
                    monthsList.positionViewAtIndex(i, ListView.Beginning)
                    syncActiveFromView()
                    return
                }
            }
        }
    }

    function scrollToYearMonth(year, month) {
        if (granularity === "years") {
            scrollToYear(year)
            return
        }
        if (granularity === "months") {
            const rows = root.packedMonthRows
            let fallbackRow = -1
            for (let i = 0; i < rows.length; ++i) {
                const r = rows[i]
                if (!r.isHeader) {
                    for (let j = 0; j < r.months.length; ++j) {
                        if (Number(r.months[j].year) === year && Number(r.months[j].month) === month) {
                            pinnedActiveMonth = year * 100 + month
                            monthsList.positionViewAtIndex(i, ListView.Beginning)
                            syncActiveFromView()
                            return
                        }
                    }
                }
                if (fallbackRow < 0 && Number(r.year) === year)
                    fallbackRow = i
            }
            if (fallbackRow >= 0) {
                monthsList.positionViewAtIndex(fallbackRow, ListView.Beginning)
                syncActiveFromView()
            }
        }
    }

    // A ListView returns to its top when it gets a new model array, and every catalog change
    // makes one. Put the row at the top of the viewport back where it was, in the same step, so
    // neither a frame nor the rail shows the newest date. Not for another view's rows, which
    // open at the top, nor for a column change, which restoreAfterRepack() handles.
    property bool replacingRows: false
    function replaceRows(list, rows, repacked) {
        const otherView = Boolean(root.backendRef && root.backendRef.viewLoading)
        let top = -1
        if (!repacked && !otherView && !list.atYBeginning) {
            top = list.indexAt(16, list.contentY)
            if (top < 0) // resting in the gap between two rows
                top = list.indexAt(16, list.contentY + list.spacing + 1)
        }
        const topItem = top >= 0 ? list.itemAtIndex(top) : null
        const offset = topItem ? list.contentY - topItem.y : 0
        // Read now: list.model is a live reference and holds the new rows once they are set.
        const heading = topItem !== null && Boolean(list.model[top].isHeader)
        const date = topItem ? root.rowDates(list.model[top]).newest : 0
        // Months opens on its newest cards, just below their year heading: newer ones show there too.
        const atNewest = top === 1 && offset <= 0 && Boolean(list.model[0].isHeader)
        replacingRows = true
        list.model = rows
        if (topItem && rows.length > 0 && !(atNewest && root.rowDates(rows[1]).newest !== date)) {
            // The row that now holds the row's first card, or the next older one if it is gone.
            let row = rows.findIndex(r => Boolean(r.isHeader) === heading && root.rowDates(r).oldest <= date)
            if (row < 0)
                row = rows.length - 1
            list.positionViewAtIndex(row, ListView.Beginning)
            const item = list.itemAtIndex(row)
            if (item)
                list.contentY = item.y + offset
            list.returnToBounds()
        }
        replacingRows = false
        syncActiveFromView()
    }
    // First and last date in a packed row (cards run newest first); a year heading has only its year.
    function rowDates(row) {
        if (row.isHeader)
            return { newest: Number(row.year), oldest: Number(row.year) }
        const cards = row.years || row.months
        const date = card => Number(card.year) * 100 + Number(card.month || 0)
        return { newest: date(cards[0]), oldest: date(cards[cards.length - 1]) }
    }

    // Row near the top of the viewport. The probe can fall in the spacing between rows,
    // or (after a long jump) on rows the view has not built yet. Look just past a gap;
    // if that misses too, keep the current date and check again once the view has laid
    // out, rather than falling back to row 0, which flashed the newest year on the rail.
    // One retry per miss, never a chain: an empty or zero-height view must not spin.
    function probeIndex(list, isRetry) {
        const y = list.contentY + 24
        let idx = list.indexAt(16, y)
        if (idx < 0)
            idx = list.indexAt(16, y + list.spacing + 1)
        if (idx < 0 && !isRetry)
            Qt.callLater(root.retrySyncActiveFromView)
        return idx
    }
    function retrySyncActiveFromView() {
        syncActiveFromView(true)
    }

    function visibleYearItem(year) {
        const rows = root.packedYearRows
        for (let i = 0; i < rows.length; ++i) {
            const ys = rows[i].years || []
            for (let j = 0; j < ys.length; ++j) {
                if (Number(ys[j].year) !== year)
                    continue
                const del = yearsList.itemAtIndex(i)
                const top = yearsList.contentY
                const visible = del && del.y < top + yearsList.height && del.y + del.height > top
                return visible ? ys[j] : null
            }
        }
        return null
    }

    function visibleMonthItem(key) {
        const rows = root.packedMonthRows
        for (let i = 0; i < rows.length; ++i) {
            const ms = rows[i].isHeader ? [] : (rows[i].months || [])
            for (let j = 0; j < ms.length; ++j) {
                if (Number(ms[j].year) * 100 + Number(ms[j].month) !== key)
                    continue
                const del = monthsList.itemAtIndex(i)
                const top = monthsList.contentY
                const visible = del && del.y < top + monthsList.height && del.y + del.height > top
                return visible ? ms[j] : null
            }
        }
        return null
    }

    function syncActiveFromView(isRetry) {
        if (replacingRows)
            return
        if (granularity === "years" ? syncedYearColumns !== yearColumns : syncedMonthColumns !== monthColumns) {
            Qt.callLater(root.restoreAfterRepack)
            return
        }
        if (granularity === "years" && yearsList.count > 0) {
            const idx = root.probeIndex(yearsList, isRetry === true)
            if (idx < 0)
                return
            const row = root.packedYearRows[idx]
            if (row && row.years && row.years.length > 0) {
                // A requested year stays active while its row is on screen: it may sit
                // in a row's second column, or in a last row the list cannot scroll to the top.
                const pinned = pinnedActiveYear > 0 ? root.visibleYearItem(pinnedActiveYear) : null
                if (!pinned)
                    pinnedActiveYear = 0
                const item = pinned || row.years[0]
                lastVisibleYear = Number(item.year)
                lastVisibleMonth = 12
                root.activeDateChanged(Number(item.year), 12, String(item.yearLabel))
            }
        } else if (granularity === "months" && monthsList.count > 0) {
            const idx = root.probeIndex(monthsList, isRetry === true)
            if (idx < 0)
                return
            const row = root.packedMonthRows[idx]
            if (row) {
                const pinned = pinnedActiveMonth > 0 ? root.visibleMonthItem(pinnedActiveMonth) : null
                if (!pinned)
                    pinnedActiveMonth = 0
                const item = pinned || row
                lastVisibleYear = Number(item.year)
                lastVisibleMonth = Number(item.month)
                root.activeDateChanged(Number(item.year), Number(item.month), String(item.label))
            }
        }
    }

    function stopScroll() {
        yearsWheelScroller.stop()
        monthsWheelScroller.stop()
        yearsList.cancelFlick()
        monthsList.cancelFlick()
    }

    function undoRecentTouchpadScroll(windowMs) {
        if (granularity === "years") {
            yearsWheelScroller.undoRecentTouchpadScroll(windowMs)
            yearsList.cancelFlick()
        } else if (granularity === "months") {
            monthsWheelScroller.undoRecentTouchpadScroll(windowMs)
            monthsList.cancelFlick()
        }
    }

    function focalDateAt(localX, localY) {
        const rtl = Application.layoutDirection === Qt.RightToLeft
        if (granularity === "years" && yearsList.count > 0) {
            const lx = Math.max(0, Math.min(yearsList.width - 1, localX - yearsList.x))
            const ly = yearsList.contentY + Math.max(0, Math.min(yearsList.height - 1, localY - yearsList.y))
            let idx = yearsList.indexAt(16, ly)
            if (idx < 0)
                idx = yearsList.indexAt(16, ly + yearsList.spacing + 1)
            if (idx < 0)
                idx = root.probeIndex(yearsList, true)
            const row = idx >= 0 && idx < root.packedYearRows.length ? root.packedYearRows[idx] : null
            if (row && row.years && row.years.length > 0) {
                const cols = Math.max(1, root.yearColumns)
                const rawCol = Math.floor(lx / Math.max(1, yearsList.width / cols))
                const col = Math.max(0, Math.min(row.years.length - 1, rtl ? (cols - 1 - rawCol) : rawCol))
                return { year: Number(row.years[col].year || 0), month: 0 }
            }
        } else if (granularity === "months" && monthsList.count > 0) {
            const lx = Math.max(0, Math.min(monthsList.width - 1, localX - monthsList.x))
            const ly = monthsList.contentY + Math.max(0, Math.min(monthsList.height - 1, localY - monthsList.y))
            let idx = monthsList.indexAt(16, ly)
            if (idx < 0)
                idx = monthsList.indexAt(16, ly + monthsList.spacing + 1)
            if (idx < 0)
                idx = root.probeIndex(monthsList, true)
            const row = idx >= 0 && idx < root.packedMonthRows.length ? root.packedMonthRows[idx] : null
            if (row) {
                if (!row.isHeader && row.months && row.months.length > 0) {
                    const cols = Math.max(1, root.monthColumns)
                    const rawCol = Math.floor(lx / Math.max(1, monthsList.width / cols))
                    const col = Math.max(0, Math.min(row.months.length - 1, rtl ? (cols - 1 - rawCol) : rawCol))
                    return { year: Number(row.months[col].year || 0), month: Number(row.months[col].month || 0) }
                }
                return { year: Number(row.year || 0), month: Number(row.month || 0) }
            }
        }
        return { year: 0, month: 0 }
    }

    Component {
        id: heroPreviewPixels
        CoverImage {
            objectName: "heroPreview"
            readonly property var host: parent
            readonly property bool hasPreview: status === Image.Ready
                && (implicitWidth > 1 || implicitHeight > 1)
            asynchronous: true
            cache: false
            clip: false // the hero clips
            source: host ? host.previewUrl : ""
            focusX: host ? host.focusX : undefined
            focusY: host ? host.focusY : undefined
        }
    }

    component HeroImage: Rectangle {
        id: heroBox
        property string url: ""
        property string compositeKey: ""
        property var focusX
        property var focusY
        property int retryRev: 0
        property int previewRetryRev: 0
        property bool retryOnError: false
        property bool previewDue: false
        onCompositeKeyChanged: {
            retryRev = 0
            previewRetryRev = 0
            retryOnError = false
            previewDue = false
        }
        onUrlChanged: previewDue = false

        color: root.selectionColor
        clip: true

        Connections {
            target: root.backendRef
            enabled: heroBox.visible && heroBox.compositeKey !== ""
            function onAssetThumbReady(key) {
                if (heroBox.compositeKey === key) {
                    if (heroImg.status === Image.Error || heroImg.status === Image.Null) {
                        heroBox.retryOnError = false
                        heroBox.retryRev += 1
                    } else if (heroImg.status === Image.Loading) {
                        heroBox.retryOnError = true
                    }
                    if (!heroFallback.hasPreview)
                        heroBox.previewRetryRev += 1
                }
            }
        }

        Timer {
            interval: 180
            running: (heroImg.status === Image.Loading || heroImg.status === Image.Error) && !heroBox.previewDue
            onTriggered: heroBox.previewDue = true
        }

        Loader {
            id: heroFallback
            anchors.fill: parent
            readonly property CoverImage previewImage: item as CoverImage
            readonly property var focusX: heroBox.focusX
            readonly property var focusY: heroBox.focusY
            readonly property bool hasPreview: previewImage !== null && previewImage.status === Image.Ready
                && (previewImage.implicitWidth > 1 || previewImage.implicitHeight > 1)
            readonly property string previewUrl: "image://chitra/preview/" + encodeURIComponent(heroBox.compositeKey)
                + "?r=" + encodeURIComponent(heroBox.url) + "&v=" + heroBox.previewRetryRev
            active: heroBox.previewDue && heroBox.compositeKey !== "" && heroImg.status !== Image.Ready
            sourceComponent: heroPreviewPixels
        }

        CoverImage {
            id: heroImg
            anchors.fill: parent
            asynchronous: true
            cache: false
            clip: false // the hero clips
            focusX: heroBox.focusX
            focusY: heroBox.focusY
            source: heroBox.url !== ""
                    ? (heroBox.url + (heroBox.retryRev > 0 ? "&v=" + heroBox.retryRev : ""))
                    : ""
            onStatusChanged: {
                if (status === Image.Error && heroBox.retryOnError) {
                    heroBox.retryOnError = false
                    heroBox.retryRev += 1
                } else if (status === Image.Ready) {
                    heroBox.retryOnError = false
                }
            }
            // Rounded to 64 px so a resize doesn't re-decode on every pixel; no cap, so
            // a wide hero on a HiDPI screen stays sharp.
            sourceSize: Qt.size(
                Math.max(128, Math.ceil((heroBox.width * Screen.devicePixelRatio) / 64) * 64),
                Math.max(128, Math.ceil((heroBox.height * Screen.devicePixelRatio) / 64) * 64)
            )
        }
    }

    // =========================================================================
    // YEARS COMPRESSED VIEW
    // =========================================================================
    ListView {
        id: yearsList
        objectName: "yearsList"
        visible: root.granularity === "years"
        anchors.fill: parent
        anchors.leftMargin: 16
        anchors.rightMargin: 16
        anchors.topMargin: 10
        anchors.bottomMargin: 10
        clip: true
        spacing: root.yearGap
        maximumFlickVelocity: 11000
        flickDeceleration: 2400
        readonly property var rows: root.granularity === "years" ? root.packedYearRows : []
        onRowsChanged: root.replaceRows(yearsList, rows, root.syncedYearColumns !== root.yearColumns)
        onDraggingChanged: if (dragging) root.userScroll()
        onContentYChanged: root.syncActiveFromView()
        onCountChanged: root.syncActiveFromView()
        onMovementStarted: root.pinnedActiveYear = 0

        WheelScroller {
            id: yearsWheelScroller
            flickable: yearsList
            emitControlWheel: true
            // The user scrolling hands the active year back to the view; jumps and repacks
            // position the list directly and keep the pin.
            onUserScroll: {
                root.pinnedActiveYear = 0
                root.userScroll()
            }
            onControlWheel: function(sceneX, sceneY, angleY, pixelY, phase) {
                root.controlWheelRequested(sceneX, sceneY, angleY, pixelY, phase)
            }
        }

        delegate: Item {
            id: yearRowDel
            required property var modelData
            width: ListView.view ? ListView.view.width : 0
            height: root.yearCardHeight

            Row {
                anchors.fill: parent
                spacing: root.yearGap

                Repeater {
                    model: yearRowDel.modelData.years || []

                    delegate: Rectangle {
                        id: yearCard
                        required property var modelData
                        readonly property var heroes: modelData.heroes || []
                        readonly property int yearValue: Number(modelData.year || 0)

                        objectName: "yearCard_" + yearValue
                        width: Math.floor((yearRowDel.width - root.yearGap * (root.yearColumns - 1)) / root.yearColumns)
                        height: root.yearCardHeight
                        radius: Math.min(12, root.cornerRadius)
                        clip: true
                        color: root.surfaceColor
                        border.width: yearMouse.containsMouse ? 2 : 1
                        border.color: yearMouse.containsMouse ? root.accentColor : root.selectionColor

            Accessible.role: Accessible.Button
            Accessible.name: String(modelData.yearLabel || "")

            ColumnLayout {
                anchors.fill: parent
                spacing: 0

                // Hero Mosaic area
                Item {
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    clip: true

                    RowLayout {
                        anchors.fill: parent
                        spacing: 2

                        // Primary wide hero (slot 0)
                        HeroImage {
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            Layout.preferredWidth: yearCard.heroes.length > 1 ? 56 : 100
                            url: yearCard.heroes.length > 0 ? String(yearCard.heroes[0].thumbUrl || "") : ""
                            compositeKey: yearCard.heroes.length > 0 ? String(yearCard.heroes[0].compositeKey || "") : ""
                            focusX: yearCard.heroes.length > 0 ? yearCard.heroes[0].focusX : undefined
                            focusY: yearCard.heroes.length > 0 ? yearCard.heroes[0].focusY : undefined
                        }

                        // Secondary 2x2 highlight mosaic (slots 1..4)
                        GridLayout {
                            visible: yearCard.heroes.length > 1
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            Layout.preferredWidth: 44
                            columns: yearCard.heroes.length > 3 ? 2 : 1
                            rowSpacing: 2
                            columnSpacing: 2

                            Repeater {
                                model: Math.min(4, Math.max(0, yearCard.heroes.length - 1))
                                delegate: HeroImage {
                                    required property int index
                                    readonly property var h: yearCard.heroes[index + 1]
                                    Layout.fillWidth: true
                                    Layout.fillHeight: true
                                    url: String(h.thumbUrl || "")
                                    compositeKey: String(h.compositeKey || "")
                                    focusX: h.focusX
                                    focusY: h.focusY
                                }
                            }
                        }
                    }

                    // Bottom readability scrim + Year title + 12-month density sparkline
                    Rectangle {
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.bottom: parent.bottom
                        height: 92
                        gradient: Gradient {
                            GradientStop { position: 0.0; color: "#00000000" }
                            GradientStop { position: 1.0; color: "#CC0E0E16" }
                        }

                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: 18
                            anchors.rightMargin: 18
                            anchors.bottomMargin: 12
                            spacing: 12

                            ColumnLayout {
                                Layout.alignment: Qt.AlignBottom
                                Layout.fillWidth: true
                                spacing: 2

                                Label {
                                    text: String(yearCard.modelData.yearLabel || "")
                                    font.pixelSize: Math.round(28 + (root.surfaceScale - 1.0) * 12)
                                    font.bold: true
                                    color: "#FFFFFF"
                                }

                                Label {
                                    objectName: "yearCardCount"
                                    Layout.fillWidth: true
                                    elide: Text.ElideRight
                                    text: {
                                        const _lang = root.languageKey
                                        return root.photosOnly ? qsTr("%Ln photos", "", Number(yearCard.modelData.count || 0))
                                                               : qsTr("%Ln items", "", Number(yearCard.modelData.count || 0))
                                    }
                                    font.pixelSize: Math.round(12 + (root.surfaceScale - 1.0) * 3)
                                    color: "#D8FFFFFF"
                                }
                            }

                            // 12-month mini activity sparkline
                            RowLayout {
                                visible: yearCard.width >= 320
                                Layout.alignment: Qt.AlignBottom
                                Layout.preferredHeight: 34
                                spacing: yearCard.width < 400 ? 2 : 3

                                Repeater {
                                    model: yearCard.modelData.monthCounts || []
                                    delegate: Rectangle {
                                        required property var modelData
                                        readonly property int c: Number(modelData || 0)
                                        readonly property int maxM: Math.max(1, Number(yearCard.modelData.maxMonthCount || 1))
                                        Layout.preferredWidth: yearCard.width < 400 ? 5 : 7
                                        Layout.preferredHeight: c > 0 ? Math.max(4, Math.round((c / maxM) * 32)) : 2
                                        Layout.alignment: Qt.AlignBottom
                                        radius: 2
                                        color: c > 0 ? "#E6FFFFFF" : "#44FFFFFF"
                                    }
                                }
                            }
                        }
                    }
                }

                // Card footer bar
                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 34
                    color: root.surfaceColor

                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 16
                        anchors.rightMargin: 16

                        Label {
                            Layout.fillWidth: true
                            Layout.maximumWidth: implicitWidth + 1
                            Layout.minimumWidth: 48
                            elide: Text.ElideRight
                            text: {
                                const _lang = root.languageKey
                                return qsTr("%Ln months with photos", "", Number(yearCard.modelData.activeMonths || 0))
                            }
                            font.pixelSize: Math.round(11 + (root.surfaceScale - 1.0) * 3)
                            color: root.mutedColor
                        }

                        Item { Layout.fillWidth: true }

                        Label {
                            Layout.fillWidth: true
                            Layout.maximumWidth: implicitWidth + 1
                            Layout.minimumWidth: 48
                            elide: Text.ElideRight
                            text: {
                                const _lang = root.languageKey
                                return qsTr("View Months →")
                            }
                            font.pixelSize: Math.round(11 + (root.surfaceScale - 1.0) * 3)
                            font.bold: true
                            color: root.accentColor
                        }
                    }
                }
            }

            MouseArea {
                id: yearMouse
                anchors.fill: parent
                hoverEnabled: true
                onClicked: root.openYearRequested(yearCard.yearValue)
            }
        }
                }
            }
        }
    }

    // =========================================================================
    // MONTHS COMPRESSED VIEW
    // =========================================================================
    ListView {
        id: monthsList
        objectName: "monthsList"
        visible: root.granularity === "months"
        anchors.fill: parent
        anchors.leftMargin: 14
        anchors.rightMargin: 14
        anchors.topMargin: 8
        anchors.bottomMargin: 10
        clip: true
        spacing: root.monthGap
        maximumFlickVelocity: 11000
        flickDeceleration: 2400
        readonly property var rows: root.granularity === "months" ? root.packedMonthRows : []
        onRowsChanged: root.replaceRows(monthsList, rows, root.syncedMonthColumns !== root.monthColumns)
        onDraggingChanged: if (dragging) root.userScroll()
        onContentYChanged: root.syncActiveFromView()
        onCountChanged: root.syncActiveFromView()
        onMovementStarted: root.pinnedActiveMonth = 0

        WheelScroller {
            id: monthsWheelScroller
            flickable: monthsList
            emitControlWheel: true
            onUserScroll: {
                root.pinnedActiveMonth = 0
                root.userScroll()
            }
            onControlWheel: function(sceneX, sceneY, angleY, pixelY, phase) {
                root.controlWheelRequested(sceneX, sceneY, angleY, pixelY, phase)
            }
        }

        delegate: Item {
            id: monthRowDel
            required property var modelData
            readonly property bool isHeader: Boolean(modelData.isHeader)

            width: ListView.view ? ListView.view.width : 0
            height: isHeader ? 38 : (root.monthCardHeight + 2)

            // Year section heading
            RowLayout {
                visible: monthRowDel.isHeader
                anchors.fill: parent
                anchors.topMargin: 8
                spacing: 8

                Label {
                    text: String(monthRowDel.modelData.yearLabel || "")
                    font.pixelSize: Math.round(18 + (root.surfaceScale - 1.0) * 9)
                    font.bold: true
                    color: root.fgColor
                }

                Label {
                    objectName: "monthRowCount_" + monthRowDel.modelData.yearLabel
                    text: {
                        const _lang = root.languageKey
                        return root.photosOnly ? qsTr("%Ln photos", "", Number(monthRowDel.modelData.count || 0))
                                               : qsTr("%Ln items", "", Number(monthRowDel.modelData.count || 0))
                    }
                    font.pixelSize: 12
                    color: root.mutedColor
                }

                Item { Layout.fillWidth: true }
            }

            // Multi-column month summary cards row
            Row {
                visible: !monthRowDel.isHeader
                anchors.fill: parent
                spacing: root.monthGap

                Repeater {
                    model: monthRowDel.isHeader ? [] : monthRowDel.modelData.months

                    delegate: Rectangle {
                        id: monthCard
                        required property var modelData
                        readonly property var heroes: modelData.heroes || []
                        readonly property int cardCols: root.monthColumns

                        objectName: "monthCard_" + modelData.year + "_" + modelData.month
                        width: Math.floor((monthRowDel.width - root.monthGap * (cardCols - 1)) / cardCols)
                        height: root.monthCardHeight
                        radius: Math.min(8, root.cornerRadius)
                        clip: true
                        color: root.surfaceColor
                        border.width: monthMouse.containsMouse ? 2 : 1
                        border.color: monthMouse.containsMouse ? root.accentColor : root.selectionColor

                        Accessible.role: Accessible.Button
                        Accessible.name: String(modelData.fullLabel || modelData.label || "")

                        ColumnLayout {
                            anchors.fill: parent
                            spacing: 0

                            // 3-slot smart hero strip
                            RowLayout {
                                Layout.fillWidth: true
                                Layout.fillHeight: true
                                spacing: 2

                                HeroImage {
                                    Layout.fillWidth: true
                                    Layout.fillHeight: true
                                    Layout.preferredWidth: monthCard.heroes.length > 1 ? 52 : 100
                                    url: monthCard.heroes.length > 0 ? String(monthCard.heroes[0].thumbUrl || "") : ""
                                    compositeKey: monthCard.heroes.length > 0 ? String(monthCard.heroes[0].compositeKey || "") : ""
                                    focusX: monthCard.heroes.length > 0 ? monthCard.heroes[0].focusX : undefined
                                    focusY: monthCard.heroes.length > 0 ? monthCard.heroes[0].focusY : undefined
                                }

                                Repeater {
                                    model: Math.min(2, Math.max(0, monthCard.heroes.length - 1))
                                    delegate: HeroImage {
                                        required property int index
                                        readonly property var h: monthCard.heroes[index + 1]
                                        Layout.fillWidth: true
                                        Layout.fillHeight: true
                                        Layout.preferredWidth: 24
                                        url: String(h.thumbUrl || "")
                                        compositeKey: String(h.compositeKey || "")
                                        focusX: h.focusX
                                        focusY: h.focusY
                                    }
                                }
                            }

                            // Month title + photo count footer
                            RowLayout {
                                Layout.fillWidth: true
                                Layout.preferredHeight: 34
                                Layout.leftMargin: 10
                                Layout.rightMargin: 10
                                spacing: 6

                                Label {
                                    text: String(monthCard.modelData.fullLabel || monthCard.modelData.label || "")
                                    font.pixelSize: Math.round(13 + (root.surfaceScale - 1.0) * 3)
                                    font.bold: true
                                    color: root.fgColor
                                    Layout.fillWidth: true
                                    elide: Text.ElideRight
                                }

                                Label {
                                    objectName: "monthCardCount"
                                    text: {
                                        const _lang = root.languageKey
                                        return root.photosOnly ? qsTr("%Ln photos", "", Number(monthCard.modelData.count || 0))
                                                               : qsTr("%Ln items", "", Number(monthCard.modelData.count || 0))
                                    }
                                    font.pixelSize: Math.round(11 + (root.surfaceScale - 1.0) * 3)
                                    color: root.mutedColor
                                }
                            }
                        }

                        MouseArea {
                            id: monthMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            onClicked: root.openMonthRequested(Number(monthCard.modelData.year), Number(monthCard.modelData.month))
                        }
                    }
                }
            }
        }
    }
}

pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// Apple Photos-style compressed Years and Months summary views with smart hero collages.
// Clicking a Year card drills into Months at that year; clicking a Month card drills into
// Days at that month.
Item {
    id: root

    readonly property string granularity: backend.gridGranularity
    property var yearSummaries: backend.yearSummaries // the tests set both
    property var monthSummaries: backend.monthSummaries
    property bool photosOnly: false
    property real surfaceScale: 1.0

    signal openYearRequested(int year)
    signal openMonthRequested(int year, int month)
    signal activeDateChanged(int year, int month, string label)
    signal userScroll()
    signal controlWheelRequested(real sceneX, real sceneY, real angleY, real pixelY, int phase)

    readonly property var monthCardMetrics:
        backend.computeMonthCardLayout(Math.max(280, width - 28), Screen.width, Screen.devicePixelRatio)
    readonly property int monthColumns: monthCardMetrics.columns
    readonly property int monthCardHeight: monthCardMetrics.cardHeight
    readonly property int monthGap: monthCardMetrics.gap

    readonly property var yearCardMetrics: backend.computeYearCardLayout(Math.max(280, width - 32))
    readonly property int yearColumns: yearCardMetrics.columns
    readonly property int yearCardHeight: yearCardMetrics.cardHeight
    readonly property int yearGap: yearCardMetrics.gap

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
        else if (lastVisibleMonth > 0)
            scrollToYearMonth(lastVisibleYear, lastVisibleMonth)
        else
            scrollToYear(lastVisibleYear)
    }

    // Rows of cards, one or two years beside each other on wide displays.
    readonly property var packedYearRows: {
        const cols = Math.max(1, yearColumns)
        const rows = []
        for (let i = 0; i < yearSummaries.length; i += cols)
            rows.push({ isHeader: false, year: yearSummaries[i].year, cards: yearSummaries.slice(i, i + cols) })
        return rows
    }

    // Year headings, each with rows of its months (~300 months max -> <1 ms).
    readonly property var packedMonthRows: {
        const rows = []
        let heading = null
        let row = null
        for (const m of monthSummaries) {
            if (!heading || heading.year !== m.year) {
                heading = { isHeader: true, year: m.year, month: m.month, yearLabel: m.yearLabel, label: m.label, count: 0 }
                rows.push(heading)
                row = null
            }
            heading.count += m.count
            if (!row || row.cards.length >= monthColumns) {
                row = { isHeader: false, year: m.year, month: m.month, label: m.label, cards: [] }
                rows.push(row)
            }
            row.cards.push(m)
        }
        return rows
    }

    function showRow(list, row) {
        if (row < 0)
            return
        list.positionViewAtIndex(row, ListView.Beginning)
        syncActiveFromView()
    }

    // The row with a card that `matches`, or -1.
    function rowWith(rows, matches): int {
        return rows.findIndex(row => !row.isHeader && row.cards.some(matches))
    }

    function scrollToYear(year) {
        if (granularity === "years") {
            pinnedActiveYear = year
            lastVisibleYear = year
            showRow(yearsList, rowWith(packedYearRows, card => card.year === year))
        } else if (granularity === "months") {
            pinnedActiveYear = 0
            pinnedActiveMonth = 0
            lastVisibleYear = year
            lastVisibleMonth = 0
            showRow(monthsList, packedMonthRows.findIndex(row => row.year === year))
        }
    }

    function scrollToYearMonth(year, month) {
        if (granularity === "years") {
            scrollToYear(year)
        } else if (granularity === "months") {
            let row = rowWith(packedMonthRows, card => card.year === year && card.month === month)
            if (row >= 0)
                pinnedActiveMonth = year * 100 + month
            else
                row = packedMonthRows.findIndex(r => r.year === year)
            showRow(monthsList, row)
        }
    }

    // Shows a date with the middle of its card at the height `y`, as far as the list goes, or at the
    // top without one.
    function scrollToDateAt(year, month, y) {
        if (granularity === "months" && month > 0)
            scrollToYearMonth(year, month)
        else
            scrollToYear(year)
        const list = shownList()
        if (y === undefined || !list)
            return
        let row = rowWith(list.rows, card => card.year === year && (granularity === "years" || card.month === month))
        if (row < 0) // no such month: its year's heading, as above
            row = list.rows.findIndex(r => r.year === year)
        const item = row >= 0 ? list.itemAtIndex(row) : null
        if (item)
            list.wheel.setPosition(item.y + item.height / 2 - (y - list.y))
    }

    // A ListView returns to its top when it gets a new model array, and every catalog change
    // makes one. Put the row at the top of the viewport back where it was, in the same step, so
    // neither a frame nor the rail shows the newest date. Not for another view's rows, which
    // open at the top, nor for a column change, which restoreAfterRepack() handles.
    property bool replacingRows: false
    function replaceRows(list, rows, repacked) {
        let top = -1
        if (!repacked && !backend.viewLoading && !list.atYBeginning)
            top = rowNear(list, list.contentY)
        const topItem = top >= 0 ? list.itemAtIndex(top) : null
        const offset = topItem ? list.contentY - topItem.y : 0
        // Read now: list.model is a live reference and holds the new rows once they are set.
        const heading = topItem !== null && list.model[top].isHeader
        const date = topItem ? root.rowDates(list.model[top]).newest : 0
        // Months opens on its newest cards, just below their year heading: newer ones show there too.
        const atNewest = top === 1 && offset <= 0 && list.model[0].isHeader
        replacingRows = true
        list.model = rows
        if (topItem && rows.length > 0 && !(atNewest && root.rowDates(rows[1]).newest !== date)) {
            // The row that now holds the row's first card, or the next older one if it is gone.
            let row = rows.findIndex(r => r.isHeader === heading && root.rowDates(r).oldest <= date)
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
            return { newest: row.year, oldest: row.year }
        const date = card => card.year * 100 + (card.month || 0)
        return { newest: date(row.cards[0]), oldest: date(row.cards[row.cards.length - 1]) }
    }

    // The row at `y` of the content, or the one below when that is in the gap between two.
    function rowNear(list, y): int {
        const row = list.indexAt(16, y)
        return row >= 0 ? row : list.indexAt(16, y + list.spacing + 1)
    }

    // Row near the top of the viewport. The probe can fall in the spacing between rows,
    // or (after a long jump) on rows the view has not built yet. Look just past a gap;
    // if that misses too, keep the current date and check again once the view has laid
    // out, rather than falling back to row 0, which flashed the newest year on the rail.
    // One retry per miss, never a chain: an empty or zero-height view must not spin.
    function probeIndex(list, isRetry) {
        const idx = rowNear(list, list.contentY + 24)
        if (idx < 0 && !isRetry)
            Qt.callLater(root.retrySyncActiveFromView)
        return idx
    }
    function retrySyncActiveFromView() {
        syncActiveFromView(true)
    }

    // The card that `matches`, while its row is on screen.
    function visibleCard(matches) {
        const list = shownList()
        const row = rowWith(list.rows, matches)
        const item = row >= 0 ? list.itemAtIndex(row) : null
        return item && item.y < list.contentY + list.height && item.y + item.height > list.contentY
            ? list.rows[row].cards.find(matches) : null
    }

    // Not a property: the rows of a view are there before a binding on granularity has followed it.
    function shownList(): CardList {
        return granularity === "years" ? yearsList : granularity === "months" ? monthsList : null
    }

    function syncActiveFromView(isRetry) {
        if (replacingRows)
            return
        const years = granularity === "years"
        if (years ? syncedYearColumns !== yearColumns : syncedMonthColumns !== monthColumns) {
            Qt.callLater(root.restoreAfterRepack)
            return
        }
        const list = shownList()
        const row = list && list.count > 0 ? list.rows[probeIndex(list, isRetry === true)] : undefined
        if (!row)
            return
        // A requested date stays active while its row is on screen: it may sit
        // in a row's second column, or in a last row the list cannot scroll to the top.
        if (years) {
            const pinned = pinnedActiveYear > 0 ? visibleCard(card => card.year === pinnedActiveYear) : null
            if (!pinned)
                pinnedActiveYear = 0
            const item = pinned || row.cards[0]
            lastVisibleYear = item.year
            lastVisibleMonth = 12
            activeDateChanged(item.year, 12, item.yearLabel)
        } else {
            const pinned = pinnedActiveMonth > 0 ? visibleCard(card => card.year * 100 + card.month === pinnedActiveMonth) : null
            if (!pinned)
                pinnedActiveMonth = 0
            const item = pinned || row
            lastVisibleYear = item.year
            lastVisibleMonth = item.month
            activeDateChanged(item.year, item.month, item.label)
        }
    }

    function stopScroll() {
        for (const list of [yearsList, monthsList]) {
            list.wheel.stop()
            list.cancelFlick()
        }
    }

    function undoRecentTouchpadScroll(windowMs) {
        shownList()?.wheel.undoRecentTouchpadScroll(windowMs)
        shownList()?.cancelFlick()
    }

    function focalDateAt(localX, localY) {
        const list = shownList()
        if (list && list.count > 0) {
            const x = Math.max(0, Math.min(list.width - 1, localX - list.x))
            const y = list.contentY + Math.max(0, Math.min(list.height - 1, localY - list.y))
            let idx = rowNear(list, y)
            if (idx < 0)
                idx = probeIndex(list, true)
            const row = list.rows[idx]
            if (row) {
                const cols = Math.max(1, granularity === "years" ? yearColumns : monthColumns)
                const fromLeft = Math.floor(x / Math.max(1, list.width / cols))
                const col = Application.layoutDirection === Qt.RightToLeft ? cols - 1 - fromLeft : fromLeft
                const date = row.isHeader ? row : row.cards[Math.max(0, Math.min(row.cards.length - 1, col))]
                return { year: date.year, month: date.month || 0 }
            }
        }
        return { year: 0, month: 0 }
    }

    function countText(count): string {
        return photosOnly ? qsTr("%Ln photos", "", count) : qsTr("%Ln items", "", count)
    }

    component CardList: ListView {
        id: cardList
        required property var rows
        property alias wheel: wheelScroller
        // The user scrolling hands the active date back to the view; jumps and repacks
        // position the list directly and keep the pin.
        signal taken()
        anchors.fill: parent
        clip: true
        maximumFlickVelocity: 11000
        flickDeceleration: 2400
        onDraggingChanged: if (dragging) root.userScroll()
        onContentYChanged: root.syncActiveFromView()
        onCountChanged: root.syncActiveFromView()
        onMovementStarted: taken()

        WheelScroller {
            id: wheelScroller
            flickable: cardList
            emitControlWheel: true
            onUserScroll: {
                cardList.taken()
                root.userScroll()
            }
            onControlWheel: (sceneX, sceneY, angleY, pixelY, phase) => root.controlWheelRequested(sceneX, sceneY, angleY, pixelY, phase)
        }
    }

    component Card: Rectangle {
        id: card
        signal clicked()
        clip: true
        color: theme.colors.lighter_background
        border.width: cardMouse.containsMouse ? 2 : 1
        border.color: cardMouse.containsMouse ? theme.accent : theme.colors.selection
        Accessible.role: Accessible.Button
        MouseArea {
            id: cardMouse
            anchors.fill: parent
            hoverEnabled: true
            onClicked: card.clicked()
        }
    }

    component HeroImage: Rectangle {
        id: heroBox
        required property var hero // {thumbUrl, compositeKey, focusX, focusY}, or undefined
        readonly property string url: hero?.thumbUrl ?? ""
        readonly property string compositeKey: hero?.compositeKey ?? ""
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

        color: theme.colors.selection
        clip: true

        Connections {
            target: backend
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
            readonly property CoverImage preview: item as CoverImage
            readonly property bool hasPreview: preview !== null && preview.status === Image.Ready
                && (preview.implicitWidth > 1 || preview.implicitHeight > 1)
            active: heroBox.previewDue && heroBox.compositeKey !== "" && heroImg.status !== Image.Ready
            sourceComponent: CoverImage {
                objectName: "heroPreview"
                readonly property bool hasPreview: heroFallback.hasPreview // for the tests
                asynchronous: true
                cache: false
                clip: false // the hero clips
                source: "image://chitra/preview/" + encodeURIComponent(heroBox.compositeKey)
                    + "?r=" + encodeURIComponent(heroBox.url) + "&v=" + heroBox.previewRetryRev
                focusX: heroBox.hero?.focusX
                focusY: heroBox.hero?.focusY
            }
        }

        CoverImage {
            id: heroImg
            anchors.fill: parent
            asynchronous: true
            cache: false
            clip: false // the hero clips
            focusX: heroBox.hero?.focusX
            focusY: heroBox.hero?.focusY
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

    CardList {
        id: yearsList
        objectName: "yearsList"
        visible: root.granularity === "years"
        anchors.leftMargin: 16
        anchors.rightMargin: 16
        anchors.topMargin: 10
        anchors.bottomMargin: 10
        spacing: root.yearGap
        rows: root.granularity === "years" ? root.packedYearRows : []
        onRowsChanged: root.replaceRows(yearsList, rows, root.syncedYearColumns !== root.yearColumns)
        onTaken: root.pinnedActiveYear = 0

        delegate: Item {
            id: yearRowDel
            required property var modelData
            width: ListView.view ? ListView.view.width : 0
            height: root.yearCardHeight

            Row {
                anchors.fill: parent
                spacing: root.yearGap

                Repeater {
                    model: yearRowDel.modelData.cards

                    delegate: Card {
                        id: yearCard
                        required property var modelData
                        readonly property var heroes: modelData.heroes

                        onClicked: root.openYearRequested(modelData.year)
                        objectName: "yearCard_" + modelData.year
                        width: Math.floor((yearRowDel.width - root.yearGap * (root.yearColumns - 1)) / root.yearColumns)
                        height: root.yearCardHeight
                        radius: Math.min(12, theme.radius)

                        Accessible.name: modelData.yearLabel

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
                                        hero: yearCard.heroes[0]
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
                                                hero: yearCard.heroes[index + 1]
                                                Layout.fillWidth: true
                                                Layout.fillHeight: true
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
                                                text: yearCard.modelData.yearLabel
                                                font.pixelSize: Math.round(28 + (root.surfaceScale - 1.0) * 12)
                                                font.bold: true
                                                color: "#FFFFFF"
                                            }

                                            Label {
                                                objectName: "yearCardCount"
                                                Layout.fillWidth: true
                                                elide: Text.ElideRight
                                                text: root.countText(yearCard.modelData.count)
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
                                                model: yearCard.modelData.monthCounts
                                                delegate: Rectangle {
                                                    required property var modelData
                                                    readonly property int c: modelData
                                                    readonly property int maxM: Math.max(1, yearCard.modelData.maxMonthCount)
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
                                color: theme.colors.lighter_background

                                RowLayout {
                                    anchors.fill: parent
                                    anchors.leftMargin: 16
                                    anchors.rightMargin: 16

                                    Label {
                                        Layout.fillWidth: true
                                        Layout.maximumWidth: implicitWidth + 1
                                        Layout.minimumWidth: 48
                                        elide: Text.ElideRight
                                        text: qsTr("%Ln months with photos", "", yearCard.modelData.activeMonths)
                                        font.pixelSize: Math.round(11 + (root.surfaceScale - 1.0) * 3)
                                        color: theme.colors.muted
                                    }

                                    Item { Layout.fillWidth: true }

                                    Label {
                                        Layout.fillWidth: true
                                        Layout.maximumWidth: implicitWidth + 1
                                        Layout.minimumWidth: 48
                                        elide: Text.ElideRight
                                        text: qsTr("View Months →")
                                        font.pixelSize: Math.round(11 + (root.surfaceScale - 1.0) * 3)
                                        font.bold: true
                                        color: theme.accent
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    CardList {
        id: monthsList
        objectName: "monthsList"
        visible: root.granularity === "months"
        anchors.leftMargin: 14
        anchors.rightMargin: 14
        anchors.topMargin: 8
        anchors.bottomMargin: 10
        spacing: root.monthGap
        rows: root.granularity === "months" ? root.packedMonthRows : []
        onRowsChanged: root.replaceRows(monthsList, rows, root.syncedMonthColumns !== root.monthColumns)
        onTaken: root.pinnedActiveMonth = 0

        delegate: Item {
            id: monthRowDel
            required property var modelData
            readonly property bool isHeader: modelData.isHeader

            width: ListView.view ? ListView.view.width : 0
            height: isHeader ? 38 : (root.monthCardHeight + 2)

            // Year section heading
            RowLayout {
                visible: monthRowDel.isHeader
                anchors.fill: parent
                anchors.topMargin: 8
                spacing: 8

                Label {
                    text: monthRowDel.modelData.yearLabel ?? ""
                    font.pixelSize: Math.round(18 + (root.surfaceScale - 1.0) * 9)
                    font.bold: true
                    color: theme.foreground
                }

                Label {
                    objectName: "monthRowCount_" + monthRowDel.modelData.yearLabel
                    text: root.countText(monthRowDel.modelData.count ?? 0)
                    font.pixelSize: 12
                    color: theme.colors.muted
                }

                Item { Layout.fillWidth: true }
            }

            // Multi-column month summary cards row
            Row {
                visible: !monthRowDel.isHeader
                anchors.fill: parent
                spacing: root.monthGap

                Repeater {
                    model: monthRowDel.isHeader ? [] : monthRowDel.modelData.cards

                    delegate: Card {
                        id: monthCard
                        required property var modelData
                        readonly property var heroes: modelData.heroes
                        onClicked: root.openMonthRequested(modelData.year, modelData.month)
                        objectName: "monthCard_" + modelData.year + "_" + modelData.month
                        width: Math.floor((monthRowDel.width - root.monthGap * (root.monthColumns - 1)) / root.monthColumns)
                        height: root.monthCardHeight
                        radius: Math.min(8, theme.radius)

                        Accessible.name: modelData.fullLabel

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
                                    hero: monthCard.heroes[0]
                                }

                                Repeater {
                                    model: Math.min(2, Math.max(0, monthCard.heroes.length - 1))
                                    delegate: HeroImage {
                                        required property int index
                                        hero: monthCard.heroes[index + 1]
                                        Layout.fillWidth: true
                                        Layout.fillHeight: true
                                        Layout.preferredWidth: 24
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
                                    text: monthCard.modelData.fullLabel
                                    font.pixelSize: Math.round(13 + (root.surfaceScale - 1.0) * 3)
                                    font.bold: true
                                    color: theme.foreground
                                    Layout.fillWidth: true
                                    elide: Text.ElideRight
                                }

                                Label {
                                    objectName: "monthCardCount"
                                    text: root.countText(monthCard.modelData.count)
                                    font.pixelSize: Math.round(11 + (root.surfaceScale - 1.0) * 3)
                                    color: theme.colors.muted
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

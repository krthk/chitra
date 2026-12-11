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
    property var backendRef: null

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

    readonly property int monthColumns: Math.max(2, Math.floor(Math.max(280, width - 24) / 250))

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
            const list = root.yearSummaries || []
            for (let i = 0; i < list.length; ++i) {
                if (Number(list[i].year) === year) {
                    yearsList.positionViewAtIndex(i, ListView.Beginning)
                    syncActiveFromView()
                    return
                }
            }
        } else if (granularity === "months") {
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

    function syncActiveFromView(isRetry) {
        if (granularity === "years" && yearsList.count > 0) {
            const idx = root.probeIndex(yearsList, isRetry === true)
            if (idx < 0)
                return
            const item = root.yearSummaries[idx]
            if (item)
                root.activeDateChanged(Number(item.year), 12, String(item.yearLabel))
        } else if (granularity === "months" && monthsList.count > 0) {
            const idx = root.probeIndex(monthsList, isRetry === true)
            if (idx < 0)
                return
            const row = root.packedMonthRows[idx]
            if (row)
                root.activeDateChanged(Number(row.year), Number(row.month), String(row.label))
        }
    }

    Component {
        id: heroPreviewPixels
        Image {
            objectName: "heroPreview"
            readonly property var host: parent
            readonly property bool hasPreview: status === Image.Ready
                && (implicitWidth > 1 || implicitHeight > 1)
            asynchronous: true
            cache: false
            fillMode: Image.PreserveAspectCrop
            source: host ? host.previewUrl : ""
        }
    }

    component HeroImage: Rectangle {
        id: heroBox
        property string url: ""
        property string compositeKey: ""
        property int retryRev: 0
        property int previewRetryRev: 0
        property bool previewDue: false
        onCompositeKeyChanged: {
            retryRev = 0
            previewRetryRev = 0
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
                    if (heroImg.status === Image.Error || heroImg.status === Image.Null)
                        heroBox.retryRev += 1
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
            readonly property Image previewImage: item as Image
            readonly property bool hasPreview: previewImage !== null && previewImage.status === Image.Ready
                && (previewImage.implicitWidth > 1 || previewImage.implicitHeight > 1)
            readonly property string previewUrl: "image://chitra/preview/" + encodeURIComponent(heroBox.compositeKey)
                + "?r=" + encodeURIComponent(heroBox.url) + "&v=" + heroBox.previewRetryRev
            active: heroBox.previewDue && heroBox.compositeKey !== "" && heroImg.status !== Image.Ready
            sourceComponent: heroPreviewPixels
        }

        Image {
            id: heroImg
            anchors.fill: parent
            asynchronous: true
            cache: false
            fillMode: Image.PreserveAspectCrop
            source: heroBox.url !== ""
                    ? (heroBox.url + (heroBox.retryRev > 0 ? "&v=" + heroBox.retryRev : ""))
                    : ""
            sourceSize: Qt.size(
                Math.max(120, Math.ceil(heroBox.width * Screen.devicePixelRatio)),
                Math.max(120, Math.ceil(heroBox.height * Screen.devicePixelRatio))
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
        spacing: 14
        maximumFlickVelocity: 11000
        flickDeceleration: 2400
        model: root.granularity === "years" ? root.yearSummaries : []
        onContentYChanged: root.syncActiveFromView()
        onCountChanged: root.syncActiveFromView()

        WheelScroller {
            flickable: yearsList
        }

        delegate: Rectangle {
            id: yearCard
            required property var modelData
            readonly property var heroes: modelData.heroes || []
            readonly property int yearValue: Number(modelData.year || 0)

            objectName: "yearCard_" + yearValue
            width: ListView.view ? ListView.view.width : 0
            height: 236
            radius: Math.min(12, root.cornerRadius + 4)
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
                                spacing: 2

                                Label {
                                    text: String(yearCard.modelData.yearLabel || "")
                                    font.pixelSize: 28
                                    font.bold: true
                                    color: "#FFFFFF"
                                }

                                Label {
                                    text: {
                                        const _lang = root.languageKey
                                        return qsTr("%Ln photos", "", Number(yearCard.modelData.count || 0))
                                    }
                                    font.pixelSize: 12
                                    color: "#D8FFFFFF"
                                }
                            }

                            Item { Layout.fillWidth: true }

                            // 12-month mini activity sparkline
                            RowLayout {
                                Layout.alignment: Qt.AlignBottom
                                Layout.preferredHeight: 34
                                spacing: 3

                                Repeater {
                                    model: yearCard.modelData.monthCounts || []
                                    delegate: Rectangle {
                                        required property var modelData
                                        readonly property int c: Number(modelData || 0)
                                        readonly property int maxM: Math.max(1, Number(yearCard.modelData.maxMonthCount || 1))
                                        Layout.preferredWidth: 7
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
                            text: {
                                const _lang = root.languageKey
                                return qsTr("%Ln active months", "", Number(yearCard.modelData.activeMonths || 0))
                            }
                            font.pixelSize: 11
                            color: root.mutedColor
                        }

                        Item { Layout.fillWidth: true }

                        Label {
                            text: {
                                const _lang = root.languageKey
                                return qsTr("View months →")
                            }
                            font.pixelSize: 11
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
        spacing: 10
        maximumFlickVelocity: 11000
        flickDeceleration: 2400
        model: root.granularity === "months" ? root.packedMonthRows : []
        onContentYChanged: root.syncActiveFromView()
        onCountChanged: root.syncActiveFromView()

        WheelScroller {
            flickable: monthsList
        }

        delegate: Item {
            id: monthRowDel
            required property var modelData
            readonly property bool isHeader: Boolean(modelData.isHeader)

            width: ListView.view ? ListView.view.width : 0
            height: isHeader ? 38 : 154

            // Year section heading
            RowLayout {
                visible: monthRowDel.isHeader
                anchors.fill: parent
                anchors.topMargin: 8
                spacing: 8

                Label {
                    text: String(monthRowDel.modelData.yearLabel || "")
                    font.pixelSize: 18
                    font.bold: true
                    color: root.fgColor
                }

                Label {
                    text: {
                        const _lang = root.languageKey
                        return qsTr("%Ln photos", "", Number(monthRowDel.modelData.count || 0))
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
                spacing: 10

                Repeater {
                    model: monthRowDel.isHeader ? [] : monthRowDel.modelData.months

                    delegate: Rectangle {
                        id: monthCard
                        required property var modelData
                        readonly property var heroes: modelData.heroes || []
                        readonly property int cardCols: root.monthColumns

                        objectName: "monthCard_" + modelData.year + "_" + modelData.month
                        width: Math.floor((monthRowDel.width - 10 * (cardCols - 1)) / cardCols)
                        height: 152
                        radius: Math.min(8, root.cornerRadius + 2)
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
                                    font.pixelSize: 13
                                    font.bold: true
                                    color: root.fgColor
                                    Layout.fillWidth: true
                                    elide: Text.ElideRight
                                }

                                Label {
                                    text: {
                                        const _lang = root.languageKey
                                        return qsTr("%Ln photos", "", Number(monthCard.modelData.count || 0))
                                    }
                                    font.pixelSize: 11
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

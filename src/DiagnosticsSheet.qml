// The redacted debug log and what the cache holds: the content of the Diagnostics dialog,
// loaded by Main.qml on first open.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ColumnLayout {
    id: root
    objectName: "debugSheet"

    property bool rightToLeft: false
    // The dialog is on screen: its text is built only then.
    property bool shown: false
    property int logHeight: 160

    signal closeRequested()

    function reset() {
        debugLog.forceActiveFocus()
        debugLog.showNewest()
    }

    // Tab, not a click, gives these the focus, so a click leaves no focus ring.
    component DebugButton: SecondaryButton {
        focusPolicy: Qt.TabFocus
        Keys.onReturnPressed: clicked()
        Keys.onEnterPressed: clicked()
    }

    spacing: 6
    LayoutMirroring.enabled: root.rightToLeft
    LayoutMirroring.childrenInherit: true

    Label {
        objectName: "appVersionLabel"
        Layout.fillWidth: true
        font.pixelSize: 12
        color: theme.colors.muted || theme.foreground
        textFormat: Text.PlainText
        text: qsTr("Chitra %1").arg(backend.appVersion)
    }

    Label {
        objectName: "cacheUsageLabel"
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 12
        text: {
            const _lang = translator.language
            if (!root.shown)
                return ""
            const loc = Qt.locale()
            let lines = [qsTr("Using %1 of %2 GB: thumbnails %3 GB, downloaded photos %4 GB")
                .arg(((backend.cacheThumbMb + backend.cacheOriginalsMb) / 1024).toLocaleString(loc, 'f', 1))
                .arg(backend.cacheLimitInForceGb.toLocaleString(loc, 'f', 1))
                .arg((backend.cacheThumbMb / 1024).toLocaleString(loc, 'f', 1))
                .arg((backend.cacheOriginalsMb / 1024).toLocaleString(loc, 'f', 1))]
            if (backend.cacheLowDisk)
                lines.push(qsTr("Disk nearly full: the cache is limited to %1 GB until you free up space")
                    .arg(backend.cacheLimitInForceGb.toLocaleString(loc, 'f', 1)))
            return lines.join("\n")
        }
    }

    // Thumbnail disk use (F0.8c): files on disk, the whole library at today's
    // average size, and how far back the cache limit kept them.
    Label {
        objectName: "thumbnailDiskLabel"
        visible: text !== ""
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 12
        color: theme.colors.muted || theme.foreground
        text: {
            const _lang = translator.language
            if (!root.shown)
                return ""
            const loc = Qt.locale()
            let lines = []
            if (backend.thumbnailFiles > 0)
                lines.push(qsTr("%1 thumbnails saved. Thumbnails for all %2 photos would take about %3 GB.")
                    .arg(backend.thumbnailFiles.toLocaleString(loc, 'f', 0))
                    .arg(Math.max(backend.wholeLibraryCount, backend.thumbnailFiles).toLocaleString(loc, 'f', 0))
                    .arg((backend.thumbnailProjectedMb / 1024).toLocaleString(loc, 'f', 1)))
            if (!isNaN(backend.thumbnailsKeptSince.getTime()))
                lines.push(qsTr("Thumbnails from %1 onward are kept. Older ones download again as you view them.")
                    .arg(translator.formatYearMonth(backend.thumbnailsKeptSince, true)))
            return lines.join("\n")
        }
    }

    Rectangle {
        Layout.fillWidth: true
        Layout.fillHeight: true
        Layout.topMargin: 6
        Layout.preferredHeight: root.logHeight
        Layout.minimumHeight: 60
        radius: Math.min(6, theme.radius)
        color: "transparent"
        border.color: debugLog.activeFocus ? (theme.colors.muted || theme.foreground) : theme.colors.selection

        Flickable {
            id: debugLog
            objectName: "debugLog"
            anchors.fill: parent
            anchors.margins: 8
            contentWidth: width
            contentHeight: debugLogText.implicitHeight
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            activeFocusOnTab: true
            Accessible.role: Accessible.Pane
            Accessible.name: qsTr("Diagnostics")
            ScrollBar.vertical: ScrollBar { id: debugLogBar; policy: ScrollBar.AsNeeded }

            readonly property real maxY: Math.max(0, contentHeight - height)
            // Stays on the newest entry as more arrive, until scrolled away from it.
            property bool atNewest: true
            function showNewest() {
                atNewest = true
                contentY = maxY
            }
            function scrollTo(y: real) {
                contentY = Math.max(0, Math.min(maxY, y))
            }
            // Not maxY: Flickable moves contentY for a shorter content before maxY updates.
            onContentYChanged: atNewest = contentY >= contentHeight - height - 2
            onMaxYChanged: if (atNewest || contentY > maxY) contentY = maxY
            Keys.onUpPressed: scrollTo(contentY - 40)
            Keys.onDownPressed: scrollTo(contentY + 40)
            Keys.onPressed: event => {
                const page = height * 0.9
                if (event.key === Qt.Key_PageUp) scrollTo(contentY - page)
                else if (event.key === Qt.Key_PageDown) scrollTo(contentY + page)
                else if (event.key === Qt.Key_Home) scrollTo(0)
                else if (event.key === Qt.Key_End) scrollTo(maxY)
                else return
                event.accepted = true
            }

            WheelScroller {
                objectName: "debugLogWheelScroller"
                flickable: debugLog
            }

            TextEdit {
                id: debugLogText
                objectName: "debugLogText"
                // Clear of the scroll bar, which is on the left in RTL.
                x: root.rightToLeft ? debugLogBar.width : 0
                width: debugLog.width - debugLogBar.width
                readOnly: true
                selectByMouse: true
                textFormat: TextEdit.PlainText
                wrapMode: TextEdit.Wrap
                font.pixelSize: 11
                color: theme.foreground
                selectionColor: theme.accent
                selectedTextColor: theme.accentForeground
                text: !root.shown
                      ? ""
                      : (backend.debugLogs.length > 0
                         ? backend.debugLogs.join("\n")
                         : qsTr("Nothing logged yet."))
            }
        }
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.topMargin: 8
        spacing: 10

        // Wraps where a language's labels don't fit on one line.
        Flow {
            Layout.fillWidth: true
            spacing: 10

            DebugButton {
                objectName: "copyDiagnosticsButton"
                text: qsTr("Copy Diagnostics")
                onClicked: backend.copyDiagnostics()
            }

            DebugButton {
                objectName: "clearCacheButton"
                // The demo's sample media can't be downloaded again.
                visible: !backend.demoMode
                text: qsTr("Clear Downloaded Photos")
                onClicked: backend.clearOriginalsCache()
            }
        }

        DebugButton {
            objectName: "debugCloseButton"
            Layout.alignment: Qt.AlignBottom
            text: qsTr("Close")
            onClicked: root.closeRequested()
        }
    }
}

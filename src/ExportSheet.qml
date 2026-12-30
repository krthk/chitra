// Export options dialog (JPEG, PNG, TIFF, PDF, Original): loaded lazily by Main.qml when opened.
// Uses only lightweight controls so it adds zero startup modules, follows the live Omarchy theme
// and RTL layout, preserves untrusted names as plain text, and scrolls cleanly at 720x480.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: root
    objectName: "exportSheet"

    property var exporter: null
    property var themeObj: null
    property string languageKey: "en"
    property bool rightToLeft: false

    readonly property color fg: themeObj ? themeObj.foreground : "white"
    readonly property color muted: themeObj ? (themeObj.colors.muted || themeObj.foreground) : "gray"
    readonly property color line: themeObj ? themeObj.colors.selection : "#333"
    readonly property color borderLine: Qt.rgba(fg.r, fg.g, fg.b, 0.22)
    readonly property color accent: themeObj ? themeObj.accent : "#4DA3FF"
    readonly property color accentFg: themeObj ? themeObj.accentForeground : "black"
    readonly property int cornerRadius: themeObj ? themeObj.radius : 8

    readonly property string fmt: exporter ? String(exporter.format) : "jpeg"
    readonly property int totalCount: exporter ? Number(exporter.totalCount) : 0
    readonly property int photoCount: exporter ? Number(exporter.photoCount) : 0
    readonly property int videoCount: exporter ? Number(exporter.videoCount) : 0
    readonly property bool hasOnlyVideos: exporter ? Boolean(exporter.hasOnlyVideos) : false
    readonly property bool isOriginal: fmt === "original"
    readonly property bool isPdf: fmt === "pdf"
    readonly property bool showQuality: fmt === "jpeg" || fmt === "pdf"
    readonly property bool includeMetadata: exporter ? Boolean(exporter.includeMetadata) : true
    readonly property bool includeLocation: exporter ? Boolean(exporter.includeLocation) : true

    function focusDefault() {
        exportConfirmButton.forceActiveFocus(Qt.TabFocusReason)
    }

    // Focus moved by the keyboard scrolls its option into view, as in PreferencesSheet.qml. Not for
    // a click: the options must not move under a pressed mouse button.
    readonly property var focusedItem: Window.activeFocusItem
    onFocusedItemChanged: {
        let parentItem = focusedItem
        while (parentItem && parentItem !== optionsCol)
            parentItem = parentItem.parent
        if (!parentItem || focusedItem.focusReason === Qt.MouseFocusReason)
            return
        const maxY = Math.max(0, optionsFlick.contentHeight - optionsFlick.height)
        const top = focusedItem.mapToItem(optionsCol, 0, 0).y
        const bottom = focusedItem.mapToItem(optionsCol, 0, focusedItem.height).y
        const pad = 8
        if (top - pad < optionsFlick.contentY) {
            optionsWheel.stop()
            optionsFlick.cancelFlick()
            optionsFlick.contentY = Math.max(0, top - pad)
        } else if (bottom + pad > optionsFlick.contentY + optionsFlick.height) {
            optionsWheel.stop()
            optionsFlick.cancelFlick()
            optionsFlick.contentY = Math.min(maxY, bottom + pad - optionsFlick.height)
        }
    }

    implicitHeight: column.implicitHeight
    LayoutMirroring.enabled: root.rightToLeft
    LayoutMirroring.childrenInherit: true

    // Segmented choice chip matching PreferencesSheet.qml (no Material CheckBox/ComboBox).
    component OptionChip: AbstractButton {
        id: chip
        property bool chosen: false
        focusPolicy: Qt.StrongFocus
        implicitHeight: 30
        implicitWidth: chipLabel.implicitWidth + 22
        Accessible.role: Accessible.RadioButton
        Accessible.name: text
        Accessible.checkable: true
        Accessible.checked: chosen
        Keys.onReturnPressed: if (enabled) clicked()
        Keys.onEnterPressed: if (enabled) clicked()
        background: Rectangle {
            radius: Math.min(6, root.cornerRadius)
            color: chip.chosen ? root.accent : (chip.down ? root.line : "transparent")
            opacity: chip.enabled ? (chip.down ? 0.85 : 1) : 0.4
            border.width: chip.activeFocus ? 2 : 1
            border.color: chip.activeFocus ? (chip.chosen ? root.fg : root.accent)
                          : chip.chosen ? root.accent
                          : chip.hovered ? root.muted : root.borderLine
        }
        contentItem: Label {
            id: chipLabel
            text: chip.text
            textFormat: Text.PlainText
            font.pixelSize: 13
            font.bold: chip.chosen
            color: chip.chosen ? root.accentFg : root.fg
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
    }

    // Lightweight on/off switch matching PreferencesSheet.qml.
    component OptionToggle: AbstractButton {
        id: toggle
        property bool on: false
        focusPolicy: Qt.StrongFocus
        implicitWidth: 42
        implicitHeight: 22
        Accessible.role: Accessible.CheckBox
        Accessible.checkable: true
        Accessible.checked: on
        Keys.onReturnPressed: if (enabled) clicked()
        Keys.onEnterPressed: if (enabled) clicked()
        background: Rectangle {
            radius: height / 2
            color: toggle.on ? root.accent : "transparent"
            opacity: toggle.enabled ? 1 : 0.45
            border.width: toggle.activeFocus ? 2 : 1
            border.color: toggle.activeFocus ? root.fg : (toggle.on ? root.accent : root.muted)

            Rectangle {
                width: 14
                height: 14
                radius: 7
                anchors.verticalCenter: parent.verticalCenter
                x: (toggle.on !== root.rightToLeft) ? parent.width - width - 4 : 4
                color: toggle.on ? root.accentFg : root.muted
                Behavior on x { NumberAnimation { duration: 90 } }
            }
        }
    }

    component SectionLabel: Label {
        Layout.fillWidth: true
        font.pixelSize: 12
        font.bold: true
        color: root.muted
        textFormat: Text.PlainText
    }

    ColumnLayout {
        id: column
        anchors.fill: parent
        spacing: 10

        // Header: target summary (untrusted filenames / album titles always PlainText).
        ColumnLayout {
            Layout.fillWidth: true
            spacing: 2

            Label {
                id: headingLabel
                objectName: "exportSheetTitle"
                Layout.fillWidth: true
                font.pixelSize: 15
                font.bold: true
                color: root.fg
                textFormat: Text.PlainText
                elide: Text.ElideRight
                maximumLineCount: 2
                wrapMode: Text.Wrap
                text: {
                    const _lang = root.languageKey
                    if (!root.exporter)
                        return qsTr("Export")
                    const album = String(root.exporter.albumTitle || "")
                    if (album !== "" && root.totalCount > 1)
                        return qsTr("Export “%1”").arg(album)
                    const file = String(root.exporter.singleFilename || "")
                    if (root.totalCount === 1 && file !== "")
                        return qsTr("Export %1").arg(file)
                    return qsTr("Export %Ln Photos", "", root.totalCount)
                }
            }

            Label {
                objectName: "exportSheetSubtitle"
                visible: text !== ""
                Layout.fillWidth: true
                font.pixelSize: 12
                color: root.muted
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                text: {
                    const _lang = root.languageKey
                    if (!root.exporter)
                        return ""
                    if (root.hasOnlyVideos)
                        return qsTr("Videos can only be exported as Original.")
                    if (root.videoCount > 0 && !root.isOriginal)
                        return qsTr("%Ln videos will be skipped. Choose Original to include them.", "", root.videoCount)
                    const album = String(root.exporter.albumTitle || "")
                    if (album !== "" && root.totalCount > 1)
                        return qsTr("%Ln items", "", root.totalCount)
                    return ""
                }
            }
        }

        // Scrollable options body so the dialog always fits 720x480 in long locales.
        Flickable {
            id: optionsFlick
            objectName: "exportOptionsFlick"
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: 40
            Layout.preferredHeight: optionsCol.implicitHeight
            contentWidth: width
            contentHeight: optionsCol.implicitHeight
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            WheelScroller { id: optionsWheel; flickable: optionsFlick }
            ScrollBar.vertical: ScrollBar {
                policy: optionsFlick.contentHeight > optionsFlick.height ? ScrollBar.AsNeeded : ScrollBar.AlwaysOff
            }

            ColumnLayout {
                id: optionsCol
                width: optionsFlick.width - (optionsFlick.contentHeight > optionsFlick.height ? 12 : 0)
                spacing: 10

                // 1. Format
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 6

                    SectionLabel { text: qsTr("Format") }

                    Flow {
                        Layout.fillWidth: true
                        spacing: 6

                        OptionChip {
                            objectName: "exportFormat_jpeg"
                            text: qsTr("JPEG")
                            enabled: !root.hasOnlyVideos
                            chosen: root.fmt === "jpeg"
                            onClicked: if (root.exporter) root.exporter.format = "jpeg"
                        }
                        OptionChip {
                            objectName: "exportFormat_png"
                            text: qsTr("PNG")
                            enabled: !root.hasOnlyVideos
                            chosen: root.fmt === "png"
                            onClicked: if (root.exporter) root.exporter.format = "png"
                        }
                        OptionChip {
                            objectName: "exportFormat_tiff"
                            text: qsTr("TIFF")
                            enabled: !root.hasOnlyVideos
                            chosen: root.fmt === "tiff"
                            onClicked: if (root.exporter) root.exporter.format = "tiff"
                        }
                        OptionChip {
                            objectName: "exportFormat_pdf"
                            text: qsTr("PDF")
                            enabled: !root.hasOnlyVideos
                            chosen: root.fmt === "pdf"
                            onClicked: if (root.exporter) root.exporter.format = "pdf"
                        }
                        OptionChip {
                            objectName: "exportFormat_original"
                            text: qsTr("Original")
                            chosen: root.fmt === "original"
                            onClicked: if (root.exporter) root.exporter.format = "original"
                        }
                    }

                    Label {
                        objectName: "exportOriginalNote"
                        visible: root.isOriginal
                        Layout.fillWidth: true
                        font.pixelSize: 12
                        color: root.muted
                        textFormat: Text.PlainText
                        wrapMode: Text.Wrap
                        text: qsTr("Saves the untouched original file with all its metadata, without iPhone edits.")
                    }
                }

                // 2. Quality (JPEG & PDF)
                ColumnLayout {
                    objectName: "exportQualitySection"
                    visible: root.showQuality
                    Layout.fillWidth: true
                    spacing: 6

                    SectionLabel { text: qsTr("Quality") }

                    Flow {
                        Layout.fillWidth: true
                        spacing: 6

                        OptionChip {
                            objectName: "exportQuality_70"
                            text: qsTr("Small")
                            chosen: root.exporter && root.exporter.jpegQuality <= 75
                            onClicked: if (root.exporter) root.exporter.jpegQuality = 70
                        }
                        OptionChip {
                            objectName: "exportQuality_82"
                            text: qsTr("Medium")
                            chosen: root.exporter && root.exporter.jpegQuality > 75 && root.exporter.jpegQuality <= 86
                            onClicked: if (root.exporter) root.exporter.jpegQuality = 82
                        }
                        OptionChip {
                            objectName: "exportQuality_92"
                            text: qsTr("High")
                            chosen: root.exporter && root.exporter.jpegQuality > 86 && root.exporter.jpegQuality <= 95
                            onClicked: if (root.exporter) root.exporter.jpegQuality = 92
                        }
                        OptionChip {
                            objectName: "exportQuality_98"
                            text: qsTr("Maximum")
                            chosen: root.exporter && root.exporter.jpegQuality > 95
                            onClicked: if (root.exporter) root.exporter.jpegQuality = 98
                        }
                    }
                }

                // 3. Size (all converted formats)
                ColumnLayout {
                    objectName: "exportSizeSection"
                    visible: !root.isOriginal
                    Layout.fillWidth: true
                    spacing: 6

                    SectionLabel { text: qsTr("Size") }

                    Flow {
                        Layout.fillWidth: true
                        spacing: 6

                        OptionChip {
                            objectName: "exportSize_0"
                            text: qsTr("Full Size")
                            chosen: root.exporter && root.exporter.maxEdgePx === 0
                            onClicked: if (root.exporter) root.exporter.maxEdgePx = 0
                        }
                        OptionChip {
                            objectName: "exportSize_2048"
                            text: qsTr("Large (2048 px)")
                            chosen: root.exporter && root.exporter.maxEdgePx === 2048
                            onClicked: if (root.exporter) root.exporter.maxEdgePx = 2048
                        }
                        OptionChip {
                            objectName: "exportSize_1280"
                            text: qsTr("Medium (1280 px)")
                            chosen: root.exporter && root.exporter.maxEdgePx === 1280
                            onClicked: if (root.exporter) root.exporter.maxEdgePx = 1280
                        }
                        OptionChip {
                            objectName: "exportSize_640"
                            text: qsTr("Small (640 px)")
                            chosen: root.exporter && root.exporter.maxEdgePx === 640
                            onClicked: if (root.exporter) root.exporter.maxEdgePx = 640
                        }
                    }
                }

                // 4. PDF layout (PDF only)
                ColumnLayout {
                    objectName: "exportPdfSection"
                    visible: root.isPdf
                    Layout.fillWidth: true
                    spacing: 8

                    SectionLabel { text: qsTr("Page size") }

                    Flow {
                        Layout.fillWidth: true
                        spacing: 6

                        OptionChip {
                            objectName: "exportPdfPage_fit"
                            text: qsTr("Fit to photo")
                            chosen: root.exporter && root.exporter.pdfPageSize === "fit"
                            onClicked: if (root.exporter) root.exporter.pdfPageSize = "fit"
                        }
                        OptionChip {
                            objectName: "exportPdfPage_letter"
                            text: qsTr("Letter")
                            chosen: root.exporter && root.exporter.pdfPageSize === "letter"
                            onClicked: if (root.exporter) root.exporter.pdfPageSize = "letter"
                        }
                        OptionChip {
                            objectName: "exportPdfPage_a4"
                            text: qsTr("A4")
                            chosen: root.exporter && root.exporter.pdfPageSize === "a4"
                            onClicked: if (root.exporter) root.exporter.pdfPageSize = "a4"
                        }
                    }

                    RowLayout {
                        objectName: "exportPdfCombineRow"
                        visible: root.photoCount > 1
                        Layout.fillWidth: true
                        spacing: 12

                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 2
                            Label {
                                Layout.fillWidth: true
                                font.pixelSize: 13
                                color: root.fg
                                textFormat: Text.PlainText
                                wrapMode: Text.Wrap
                                text: qsTr("Combine into one PDF")
                            }
                            Label {
                                Layout.fillWidth: true
                                font.pixelSize: 12
                                color: root.muted
                                textFormat: Text.PlainText
                                wrapMode: Text.Wrap
                                text: qsTr("Creates one multi-page PDF instead of a separate file for each photo.")
                            }
                        }

                        OptionToggle {
                            objectName: "exportPdfCombineToggle"
                            on: root.exporter ? Boolean(root.exporter.combinePdf) : true
                            Accessible.name: qsTr("Combine into one PDF")
                            onClicked: if (root.exporter) root.exporter.combinePdf = !on
                        }
                    }
                }

                // 5. Metadata & Privacy (all converted formats)
                ColumnLayout {
                    objectName: "exportPrivacySection"
                    visible: !root.isOriginal
                    Layout.fillWidth: true
                    spacing: 8

                    Rectangle {
                        Layout.fillWidth: true
                        implicitHeight: 1
                        color: root.borderLine
                    }

                    SectionLabel { text: qsTr("Metadata & privacy") }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 12

                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 2
                            Label {
                                Layout.fillWidth: true
                                font.pixelSize: 13
                                color: root.fg
                                textFormat: Text.PlainText
                                wrapMode: Text.Wrap
                                text: qsTr("Keep photo metadata")
                            }
                            Label {
                                Layout.fillWidth: true
                                font.pixelSize: 12
                                color: root.muted
                                textFormat: Text.PlainText
                                wrapMode: Text.Wrap
                                text: qsTr("Preserves camera details, EXIF, and capture date where supported.")
                            }
                        }

                        OptionToggle {
                            objectName: "exportIncludeMetadataToggle"
                            on: root.includeMetadata
                            Accessible.name: qsTr("Keep photo metadata")
                            onClicked: if (root.exporter) root.exporter.includeMetadata = !root.includeMetadata
                        }
                    }

                    RowLayout {
                        objectName: "exportIncludeLocationRow"
                        visible: !root.isPdf
                        Layout.fillWidth: true
                        spacing: 12

                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 2
                            Label {
                                Layout.fillWidth: true
                                font.pixelSize: 13
                                color: root.includeMetadata ? root.fg : root.muted
                                textFormat: Text.PlainText
                                wrapMode: Text.Wrap
                                text: qsTr("Include location")
                            }
                            Label {
                                Layout.fillWidth: true
                                font.pixelSize: 12
                                color: root.muted
                                textFormat: Text.PlainText
                                wrapMode: Text.Wrap
                                text: qsTr("Turn off to remove GPS coordinates before sharing.")
                            }
                        }

                        OptionToggle {
                            objectName: "exportIncludeLocationToggle"
                            enabled: root.includeMetadata
                            on: root.includeMetadata && root.includeLocation
                            Accessible.name: qsTr("Include location")
                            onClicked: if (root.exporter) root.exporter.includeLocation = !root.includeLocation
                        }
                    }
                }
            }
        }

        // Footer buttons
        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: 4
            spacing: 10

            Item { Layout.fillWidth: true }

            SecondaryButton {
                id: exportCancelButton
                objectName: "exportCancelButton"
                text: qsTr("Cancel")
                focusPolicy: Qt.StrongFocus
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                onClicked: root.exporter?.cancel()
            }

            PrimaryButton {
                id: exportConfirmButton
                objectName: "exportConfirmButton"
                text: qsTr("Export…")
                enabled: root.exporter ? Boolean(root.exporter.canExport) : false
                focusPolicy: Qt.StrongFocus
                Keys.onReturnPressed: if (enabled) clicked()
                Keys.onEnterPressed: if (enabled) clicked()
                onClicked: root.exporter?.confirm()
            }
        }
    }
}

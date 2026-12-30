// Export options dialog (JPEG, PNG, TIFF, PDF, Original): loaded lazily by Main.qml when opened.
// Uses only lightweight controls so it adds zero startup modules, and scrolls cleanly at 720x480.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: root
    objectName: "exportSheet"

    readonly property var exporter: backend.exporter
    readonly property color borderLine: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.22)
    readonly property bool isOriginal: exporter.format === "original"
    readonly property bool isPdf: exporter.format === "pdf"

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
        const top = focusedItem.mapToItem(optionsCol, 0, 0).y - 8
        const bottom = focusedItem.mapToItem(optionsCol, 0, focusedItem.height).y + 8
        const y = top < optionsFlick.contentY ? top : Math.max(optionsFlick.contentY, bottom - optionsFlick.height)
        if (y !== optionsFlick.contentY) {
            optionsWheel.stop()
            optionsFlick.cancelFlick()
            optionsFlick.contentY = Math.max(0, Math.min(optionsFlick.contentHeight - optionsFlick.height, y))
        }
    }

    implicitHeight: column.implicitHeight

    component SectionLabel: Label {
        Layout.fillWidth: true
        font.pixelSize: 12
        font.bold: true
        color: theme.colors.muted
        textFormat: Text.PlainText
    }

    // One setting's options, {value, text}, side by side.
    component Choices: Flow {
        id: choices
        property string setting: ""
        property string namePrefix: ""
        property var options: []
        property var current: root.exporter[setting]
        Layout.fillWidth: true
        spacing: 6

        Repeater {
            model: choices.options
            SheetChoice {
                required property var modelData
                objectName: choices.namePrefix + "_" + modelData.value
                text: modelData.text
                font.pixelSize: 13 // so the sizes fit in one row
                font.bold: chosen
                enabled: !modelData.disabled
                chosen: choices.current === modelData.value
                onClicked: root.exporter[choices.setting] = modelData.value
            }
        }
    }

    component ToggleRow: RowLayout {
        id: toggleRow
        property alias toggle: toggle
        property string title: ""
        property string detail: ""
        signal toggled()
        Layout.fillWidth: true
        spacing: 12

        ColumnLayout {
            Layout.fillWidth: true
            spacing: 2
            SheetText {
                color: toggle.enabled ? theme.foreground : theme.colors.muted
                text: toggleRow.title
            }
            SheetText {
                font.pixelSize: 12
                color: theme.colors.muted
                text: toggleRow.detail
            }
        }

        SheetToggle {
            id: toggle
            Accessible.name: toggleRow.title
            onClicked: toggleRow.toggled()
        }
    }

    ColumnLayout {
        id: column
        anchors.fill: parent
        spacing: 10

        ColumnLayout {
            Layout.fillWidth: true
            spacing: 2

            SheetText {
                objectName: "exportSheetTitle"
                font.pixelSize: 15
                font.bold: true
                elide: Text.ElideRight
                maximumLineCount: 2
                text: {
                    if (root.exporter.albumTitle !== "" && root.exporter.totalCount > 1)
                        return qsTr("Export “%1”").arg(root.exporter.albumTitle)
                    if (root.exporter.totalCount === 1 && root.exporter.singleFilename !== "")
                        return qsTr("Export %1").arg(root.exporter.singleFilename)
                    return qsTr("Export %Ln Photos", "", root.exporter.totalCount)
                }
            }

            SheetText {
                objectName: "exportSheetSubtitle"
                visible: text !== ""
                font.pixelSize: 12
                color: theme.colors.muted
                text: {
                    if (root.exporter.hasOnlyVideos)
                        return qsTr("Videos can only be exported as Original.")
                    if (root.exporter.videoCount > 0 && !root.isOriginal)
                        return qsTr("%Ln videos will be skipped. Choose Original to include them.", "", root.exporter.videoCount)
                    if (root.exporter.albumTitle !== "" && root.exporter.totalCount > 1)
                        return qsTr("%Ln items", "", root.exporter.totalCount)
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

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 6

                    SectionLabel { text: qsTr("Format") }
                    Choices {
                        setting: "format"
                        namePrefix: "exportFormat"
                        options: [
                            { value: "jpeg", text: qsTr("JPEG"), disabled: root.exporter.hasOnlyVideos },
                            { value: "png", text: qsTr("PNG"), disabled: root.exporter.hasOnlyVideos },
                            { value: "tiff", text: qsTr("TIFF"), disabled: root.exporter.hasOnlyVideos },
                            { value: "pdf", text: qsTr("PDF"), disabled: root.exporter.hasOnlyVideos },
                            { value: "original", text: qsTr("Original") }
                        ]
                    }
                    SheetText {
                        objectName: "exportOriginalNote"
                        visible: root.isOriginal
                        font.pixelSize: 12
                        color: theme.colors.muted
                        text: qsTr("Saves the untouched original file with all its metadata, without iPhone edits.")
                    }
                }

                ColumnLayout {
                    objectName: "exportQualitySection"
                    visible: root.isPdf || root.exporter.format === "jpeg"
                    Layout.fillWidth: true
                    spacing: 6

                    SectionLabel { text: qsTr("Quality") }
                    Choices {
                        setting: "jpegQuality"
                        namePrefix: "exportQuality"
                        current: root.exporter.jpegQuality <= 75 ? 70 : root.exporter.jpegQuality <= 86 ? 82
                                 : root.exporter.jpegQuality <= 95 ? 92 : 98
                        options: [
                            { value: 70, text: qsTr("Small") },
                            { value: 82, text: qsTr("Medium") },
                            { value: 92, text: qsTr("High") },
                            { value: 98, text: qsTr("Maximum") }
                        ]
                    }
                }

                ColumnLayout {
                    objectName: "exportSizeSection"
                    visible: !root.isOriginal
                    Layout.fillWidth: true
                    spacing: 6

                    SectionLabel { text: qsTr("Size") }
                    Choices {
                        setting: "maxEdgePx"
                        namePrefix: "exportSize"
                        options: [
                            { value: 0, text: qsTr("Full Size") },
                            { value: 2048, text: qsTr("Large (2048 px)") },
                            { value: 1280, text: qsTr("Medium (1280 px)") },
                            { value: 640, text: qsTr("Small (640 px)") }
                        ]
                    }
                }

                ColumnLayout {
                    objectName: "exportPdfSection"
                    visible: root.isPdf
                    Layout.fillWidth: true
                    spacing: 8

                    SectionLabel { text: qsTr("Page size") }
                    Choices {
                        setting: "pdfPageSize"
                        namePrefix: "exportPdfPage"
                        options: [
                            { value: "fit", text: qsTr("Fit to photo") },
                            { value: "letter", text: qsTr("Letter") },
                            { value: "a4", text: qsTr("A4") }
                        ]
                    }
                    ToggleRow {
                        objectName: "exportPdfCombineRow"
                        visible: root.exporter.photoCount > 1
                        title: qsTr("Combine into one PDF")
                        detail: qsTr("Creates one multi-page PDF instead of a separate file for each photo.")
                        toggle.objectName: "exportPdfCombineToggle"
                        toggle.on: root.exporter.combinePdf
                        onToggled: root.exporter.combinePdf = !root.exporter.combinePdf
                    }
                }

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
                    ToggleRow {
                        title: qsTr("Keep photo metadata")
                        detail: qsTr("Preserves camera details, EXIF, and capture date where supported.")
                        toggle.objectName: "exportIncludeMetadataToggle"
                        toggle.on: root.exporter.includeMetadata
                        onToggled: root.exporter.includeMetadata = !root.exporter.includeMetadata
                    }
                    ToggleRow {
                        objectName: "exportIncludeLocationRow"
                        visible: !root.isPdf
                        title: qsTr("Include location")
                        detail: qsTr("Turn off to remove GPS coordinates before sharing.")
                        toggle.objectName: "exportIncludeLocationToggle"
                        toggle.enabled: root.exporter.includeMetadata
                        toggle.on: root.exporter.includeMetadata && root.exporter.includeLocation
                        onToggled: root.exporter.includeLocation = !root.exporter.includeLocation
                    }
                }
            }
        }

        SheetButtonRow {
            SecondaryButton {
                objectName: "exportCancelButton"
                text: qsTr("Cancel")
                onClicked: root.exporter.cancel()
            }

            PrimaryButton {
                id: exportConfirmButton
                objectName: "exportConfirmButton"
                text: qsTr("Export…")
                enabled: root.exporter.canExport
                onClicked: root.exporter.confirm()
            }
        }
    }
}

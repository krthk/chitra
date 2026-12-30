// A dialog in the window. Its content, `source`, loads on first open, so it costs nothing until then.

import QtQuick
import QtQuick.Controls

Dialog {
    id: dialog
    property url source
    property string loaderName: ""
    property bool keepsSheet: true // else the sheet exists only while the dialog is open
    property bool everOpened: false
    readonly property var sheet: (contentItem as Loader)?.item ?? null
    signal sheetLoaded()

    anchors.centerIn: Overlay.overlay
    modal: true
    onAboutToShow: everOpened = true
    Overlay.modal: Rectangle { color: theme.light ? "#44000000" : "#AA000000" }
    background: Rectangle {
        color: theme.background
        border.color: theme.colors.selection
        radius: theme.radius
    }
    contentItem: Loader {
        objectName: dialog.loaderName
        active: dialog.keepsSheet ? dialog.everOpened : dialog.visible
        source: dialog.source
        LayoutMirroring.enabled: Application.layoutDirection === Qt.RightToLeft
        LayoutMirroring.childrenInherit: true
        onLoaded: dialog.sheetLoaded()
    }
}

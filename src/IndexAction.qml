// What a search without photos and People offer when the image index is missing or covers a part of
// the library (#467): the button that opens the sheet, or how far the run has come and Stop.

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

RowLayout {
    id: root

    property var backendRef: null
    property var themeObj: null
    property string languageKey: "en"
    property string namePrefix: ""
    property bool setup: false // else: more photos
    signal requested()

    // The demo's sample library is as it is.
    readonly property bool possible: Boolean(backendRef) && !backendRef.demoMode
    readonly property bool running: Boolean(backendRef && backendRef.indexRunning)
    spacing: 12

    Label {
        objectName: root.namePrefix + "IndexStatus"
        visible: root.running
        Layout.fillWidth: true
        Layout.maximumWidth: implicitWidth + 1
        wrapMode: Text.Wrap
        textFormat: Text.PlainText
        text: root.running ? root.backendRef.indexJob.statusText : ""
        font.pixelSize: 13
        color: root.themeObj ? root.themeObj.foreground : "white"
    }
    AbstractButton {
        id: button
        objectName: root.namePrefix + "IndexButton"
        enabled: !root.running || !root.backendRef.indexJob.stopping
        focusPolicy: Qt.TabFocus
        implicitHeight: 34
        implicitWidth: label.implicitWidth + 28
        text: {
            const _lang = root.languageKey
            return root.running ? qsTr("Stop") : root.setup ? qsTr("Set up search…") : qsTr("Look at more photos…")
        }
        Accessible.role: Accessible.Button
        Accessible.name: text
        Keys.onReturnPressed: event => { if (!event.isAutoRepeat) clicked() }
        Keys.onEnterPressed: event => { if (!event.isAutoRepeat) clicked() }
        onClicked: {
            if (root.running)
                root.backendRef.indexJob.stop()
            else
                root.requested()
        }
        background: Rectangle {
            radius: Math.min(6, root.themeObj ? root.themeObj.radius : 6)
            color: button.down ? (root.themeObj ? root.themeObj.colors.selection : "#333") : "transparent"
            border.width: 1
            border.color: !root.themeObj ? "#333" : button.activeFocus ? root.themeObj.accent
                          : button.hovered ? (root.themeObj.colors.muted || root.themeObj.foreground) : root.themeObj.colors.selection
        }
        contentItem: Label {
            id: label
            text: button.text
            textFormat: Text.PlainText
            opacity: button.enabled ? 1 : 0.5
            color: root.themeObj ? root.themeObj.foreground : "white"
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
    }
}

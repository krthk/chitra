// What a search without photos and People offer when the image index is missing or covers a part of
// the library (#467): how far the run has come and Stop, or the button that starts one: by opening the
// sheet or, when search gets ready by itself (#481), only after it had to stop.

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
    readonly property var auto: backendRef ? backendRef.autoIndex : null
    readonly property bool automatic: Boolean(auto) && auto.state !== "off"
    readonly property bool possible: Boolean(backendRef) && !backendRef.demoMode
                                     && (!automatic || running || ["stopped", "battery", "failed"].includes(auto.state))
    readonly property bool running: Boolean(backendRef) && (backendRef.indexRunning || auto.state === "working")
    spacing: 12

    Label {
        objectName: root.namePrefix + "IndexStatus"
        visible: root.running
        Layout.fillWidth: true
        Layout.maximumWidth: implicitWidth + 1
        wrapMode: Text.Wrap
        textFormat: Text.PlainText
        text: {
            const _lang = root.languageKey
            return !root.running ? "" : root.backendRef.indexRunning ? root.backendRef.indexJob.statusText : qsTr("Getting search ready…")
        }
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
            if (!root.running && root.automatic)
                return root.auto.state === "failed" ? qsTr("Try again") : qsTr("Continue")
            return root.running ? qsTr("Stop") : root.setup ? qsTr("Set up search…") : qsTr("Look at more photos…")
        }
        Accessible.role: Accessible.Button
        Accessible.name: text
        Keys.onReturnPressed: event => { if (!event.isAutoRepeat) clicked() }
        Keys.onEnterPressed: event => { if (!event.isAutoRepeat) clicked() }
        onClicked: {
            if (root.running && root.auto.state === "working")
                root.auto.stop()
            else if (root.running)
                root.backendRef.indexJob.stop()
            else if (root.automatic)
                root.auto.resume()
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

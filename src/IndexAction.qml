// What a search without photos and People offer when the image index is missing or covers a part of
// the library (#467): how far the run has come and Stop, or the button that starts one: by opening the
// sheet or, when search gets ready by itself (#481), only where that doesn't go on.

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
    property bool needed: false // what is on screen can't do without it
    signal requested()

    // The demo's sample library is as it is.
    readonly property var auto: backendRef ? backendRef.autoIndex : null
    readonly property bool automatic: Boolean(auto) && auto.state !== "off"
    // AutoIndex.waitingFor, where it rests.
    readonly property string waitingFor: automatic && auto.state === "idle" ? auto.waitingFor : ""
    readonly property bool possible: Boolean(backendRef) && !backendRef.demoMode
                                     && (!automatic || running || ["stopped", "battery", "failed"].includes(auto.state)
                                         || ["setting", "room", "downloads"].includes(waitingFor)
                                         || (needed && auto.state === "idle" && waitingFor === ""))
    // Why it doesn't go on by itself; "" while it does, or when nothing is left for it.
    readonly property string why: {
        const _lang = root.languageKey
        switch (!automatic ? "" : waitingFor !== "" ? waitingFor : auto.state) {
        case "stopped": return qsTr("Indexing paused")
        case "battery": return qsTr("Indexing paused, battery is low")
        case "failed": return auto.failure || qsTr("Install uv to search photos")
        case "photos": return qsTr("No photos here yet. They’ll be indexed as they arrive.")
        case "offline": return qsTr("Indexing paused while offline")
        case "setting": return qsTr("Some photos aren’t indexed. Automatic downloads are off.")
        case "room": return qsTr("Indexing paused, cache is full")
        case "downloads": return qsTr("Some photos aren’t indexed yet")
        case "terminal": return qsTr("Indexing is running in a terminal")
        default: return ""
        }
    }
    readonly property bool goesOn: automatic && ["stopped", "battery"].includes(auto.state)
    // Through resume(), without the sheet.
    readonly property bool resumes: automatic && (auto.state !== "idle" || waitingFor === "downloads")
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
            return !root.running ? "" : root.backendRef.indexRunning ? root.backendRef.indexJob.statusText : qsTr("Indexing…")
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
            if (!root.running && root.resumes)
                return root.goesOn ? qsTr("Resume Indexing") : qsTr("Retry Indexing")
            return root.running ? qsTr("Stop") : root.setup ? qsTr("Index Photos…") : qsTr("Index More Photos…")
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
            else if (root.resumes)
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

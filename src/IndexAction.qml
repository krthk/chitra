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
        case "stopped": return auto.downloadsPhotos ? qsTr("Search setup is paused until you next open Chitra.")
                                                   : qsTr("Search setup is paused.") // nothing is downloaded at the next start
        case "battery": return qsTr("Search setup is paused on battery. It continues at the next sync after you plug in.")
        case "failed": return auto.failure || qsTr("Search needs a free tool called uv. Install it with your package manager.")
        case "photos": return qsTr("No photos here yet. They’ll be scanned as they arrive.")
        case "offline": return qsTr("The remaining photos will be scanned when iCloud is back.")
        case "setting": return qsTr("Some photos aren’t downloaded, and automatic downloads for search are off.")
        case "room": return qsTr("Not enough cache space to finish preparing search. Raise the cache limit in Preferences.")
        case "downloads": return qsTr("Some photos for search couldn’t be downloaded. Chitra will try again later.")
        case "terminal": return qsTr("Search is already being prepared from a terminal.")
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
            return !root.running ? "" : root.backendRef.indexRunning ? root.backendRef.indexJob.statusText : qsTr("Preparing search…")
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
                return root.goesOn ? qsTr("Continue") : qsTr("Retry")
            return root.running ? qsTr("Stop") : root.setup ? qsTr("Set Up Search…") : qsTr("Scan More Photos…")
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

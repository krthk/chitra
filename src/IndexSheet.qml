// Asks before search is set up, or more photos are looked at (#467): what happens, what is
// downloaded and how much, and where it runs. The content of a small in-window dialog, loaded by
// Main.qml on first open. What it says is backend.indexJob.plan, and only Start starts it.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: root
    objectName: "indexSheet"

    property var backendRef: null
    property var themeObj: null
    property string languageKey: "en"
    property bool rightToLeft: false
    property string kind: "faces"

    signal closeRequested()

    readonly property color fg: themeObj ? themeObj.foreground : "white"
    readonly property color muted: themeObj ? (themeObj.colors.muted || themeObj.foreground) : "gray"
    readonly property color line: themeObj ? themeObj.colors.selection : "#333"
    readonly property color accent: themeObj ? themeObj.accent : "#4DA3FF"
    readonly property color warning: themeObj
        ? (themeObj.light ? Qt.darker(themeObj.colors.yellow || themeObj.accent, 1.7) : themeObj.colors.yellow || themeObj.accent)
        : "orange"
    readonly property int cornerRadius: themeObj ? themeObj.radius : 8

    readonly property var plan: backendRef ? backendRef.indexJob.plan : ({})
    readonly property bool ready: Boolean(plan.ready)
    readonly property string problem: plan.problem || ""
    readonly property bool setup: Boolean(plan.setup)
    readonly property int fetch: plan.fetch || 0
    readonly property bool connected: Boolean(backendRef) && ["authenticated", "resuming"].includes(backendRef.authState)
    readonly property bool nothing: ready && problem === "" && !setup && fetch === 0 && !plan.local
    readonly property bool canStart: ready && problem === "" && !nothing && (fetch === 0 || connected || Boolean(plan.local))

    // One paragraph each: {name, text, warns}.
    readonly property var paragraphs: {
        const _lang = root.languageKey
        if (!ready)
            return [{ name: "Checking", text: qsTr("Checking what is needed…") }]
        if (problem === "no-uv")
            return [{ name: "Problem", text: qsTr("Chitra looks at your photos with a tool called uv, which isn’t installed. Install it with your package manager, then search again.") }]
        if (problem !== "")
            return [{ name: "Problem", text: qsTr("Looking at your photos didn’t work. The log says why.") }]
        if (nothing)
            return [{ name: "Nothing", text: qsTr("Chitra has looked at every photo it can.") }]
        if (!setup && fetch > 0 && !connected && !plan.local) // nothing it could do now
            return [{ name: "Offline", text: qsTr("Chitra looked at the photos on this computer, but iCloud is offline or signed out."), warns: true }]
        const out = []
        const graphicsCard = () => {
            if (plan.gpu === "yes" && plan.gpuDownload > 0)
                out.push({ name: "Gpu", text: qsTr("It uses your NVIDIA graphics card. What that needs is downloaded if it isn’t here yet, up to %1.").arg(sized(plan.gpuDownload)) })
        }
        if (setup) {
            out.push({ name: "What", text: qsTr("Chitra looks at each photo once, so that you can search by what is in it, by the text in it and by the people you named.") })
            if (plan.download > 0)
                out.push({ name: "Download", text: (plan.atMost ? qsTr("First it downloads what it needs for that, up to %1.")
                                                                : qsTr("First it downloads what it needs for that, about %1.")).arg(sized(plan.download)) })
            if (plan.gpu === "unknown")
                out.push({ name: "Gpu", text: qsTr("If this computer has an NVIDIA graphics card that can help, it uses it and downloads another %1. Otherwise the processor does the work, which takes longer.").arg(sized(plan.gpuDownload)) })
            else if (plan.gpu === "no")
                out.push({ name: "Gpu", text: qsTr("The processor does the work, which can take a while in a large library.") })
            graphicsCard()
        } else {
            if (plan.local)
                out.push({ name: "What", text: qsTr("Chitra looks at the photos on this computer that it hasn’t looked at yet.") })
            // What is on this computer can be looked at all the same.
            const skipped = fetch > 0 && !connected
            if (skipped)
                out.push({ name: "Offline", text: qsTr("It downloads no photos this time, because iCloud is offline or signed out."), warns: true })
            else if (fetch > 0 && root.kind === "text")
                out.push({ name: "Fetch", text: qsTr("It downloads screen-size images of %Ln photos that seem to have text in them from iCloud, a few MB each, and reads them.", "", fetch) })
            else if (fetch > 0)
                out.push({ name: "Fetch", text: qsTr("It downloads thumbnails of %Ln photos from iCloud, about %1, and looks for faces in them.", "", fetch).arg(sized(plan.fetchBytes)) })
            graphicsCard()
            if (plan.left > 0 && !skipped)
                out.push({ name: "Left", text: qsTr("%Ln more are left for another time.", "", plan.left) })
        }
        out.push({ name: "Private", text: qsTr("This happens on this computer, and nothing leaves it.") })
        out.push({ name: "Stop", text: qsTr("You can go on using Chitra, and stop at any time: what is done is kept. The cloud at the top shows how far it is.") })
        return out
    }

    function sized(bytes) {
        return Qt.locale().formattedDataSize(bytes, bytes < 1e9 ? 0 : 1, Locale.DataSizeSIFormat)
    }
    function reset() {
        scroller.contentY = 0
        root.forceActiveFocus(Qt.TabFocusReason)
        placeFocus()
    }
    // On Start as soon as it can be pressed, unless the user went to Cancel meanwhile; on Cancel when
    // Start can't be; on neither while that isn't known.
    function placeFocus() {
        if (!visible || cancelButton.activeFocus)
            return
        const target = canStart ? startButton : ready ? cancelButton : root
        target.forceActiveFocus(Qt.TabFocusReason)
    }
    function begin() {
        if (root.canStart && root.backendRef.indexJob.start())
            root.closeRequested()
    }
    onReadyChanged: Qt.callLater(placeFocus)
    onCanStartChanged: Qt.callLater(placeFocus)

    implicitHeight: column.implicitHeight + 18 + buttons.implicitHeight
    LayoutMirroring.enabled: rightToLeft
    LayoutMirroring.childrenInherit: true

    // Drawn like Main.qml's SecondaryButton and PrimaryButton.
    component SheetButton: AbstractButton {
        id: sheetButton
        property bool primary: false
        focusPolicy: Qt.StrongFocus
        implicitHeight: 34
        implicitWidth: buttonLabel.implicitWidth + 28
        Accessible.role: Accessible.Button
        Accessible.name: text
        Keys.onReturnPressed: event => { if (!event.isAutoRepeat) clicked() }
        Keys.onEnterPressed: event => { if (!event.isAutoRepeat) clicked() }
        background: Rectangle {
            radius: Math.min(6, root.cornerRadius)
            color: sheetButton.primary ? root.accent : (sheetButton.down ? root.line : "transparent")
            opacity: sheetButton.down ? 0.85 : 1
            border.width: sheetButton.primary ? (sheetButton.activeFocus ? 2 : 0) : 1
            border.color: sheetButton.primary ? root.fg
                          : sheetButton.activeFocus ? root.accent : sheetButton.hovered ? root.muted : root.line
        }
        contentItem: Label {
            id: buttonLabel
            text: sheetButton.text
            color: sheetButton.primary ? (root.themeObj ? root.themeObj.accentForeground : "black") : root.fg
            textFormat: Text.PlainText
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
    }

    Flickable {
        id: scroller
        anchors { left: parent.left; right: parent.right; top: parent.top; bottom: buttons.top; bottomMargin: 18 }
        contentWidth: width
        contentHeight: column.implicitHeight
        boundsBehavior: Flickable.StopAtBounds
        interactive: contentHeight > height
        clip: interactive
        WheelScroller { flickable: scroller }

        ColumnLayout {
            id: column
            width: scroller.width
            spacing: 12
            Repeater {
                model: root.paragraphs
                Label {
                    required property var modelData
                    objectName: "indexSheet" + modelData.name
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    font.pixelSize: 13
                    text: modelData.text
                    color: modelData.warns ? root.warning : root.fg
                }
            }
        }
    }

    // Below the scroller, so a long language in a small window never hides them.
    RowLayout {
        id: buttons
        anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
        spacing: 10
        Item { Layout.fillWidth: true }
        SheetButton {
            id: cancelButton
            objectName: "indexCancelButton"
            text: startButton.visible ? qsTr("Cancel") : qsTr("Close")
            onClicked: root.closeRequested()
        }
        // There from the start, so that nothing moves; it can be pressed once the sheet says what it does.
        SheetButton {
            id: startButton
            objectName: "indexStartButton"
            visible: !root.ready || (root.problem === "" && !root.nothing)
            primary: true
            enabled: root.canStart
            opacity: enabled ? 1 : 0.5
            text: qsTr("Start")
            Accessible.description: root.canStart ? "" : root.ready ? qsTr("iCloud is offline or signed out.") : qsTr("Checking what is needed…")
            onClicked: root.begin()
        }
    }
}

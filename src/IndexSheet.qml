// Asks before search is set up, or more photos are looked at (#467): what happens, what is
// downloaded and how much, and where it runs. The content of a small in-window dialog, loaded by
// Main.qml on first open. What it says is backend.indexJob.plan, and only Start starts it.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts

Item {
    id: root
    objectName: "indexSheet"

    property string kind: "faces"

    signal closeRequested()

    readonly property color warning: theme.light ? Qt.darker(theme.colors.yellow, 1.7) : theme.colors.yellow

    readonly property var plan: backend.indexJob.plan
    readonly property bool ready: Boolean(plan.ready)
    readonly property string problem: plan.problem || ""
    readonly property bool setup: Boolean(plan.setup)
    readonly property int fetch: plan.fetch || 0
    readonly property bool connected: ["authenticated", "resuming"].includes(backend.authState)
    readonly property bool nothing: ready && problem === "" && !setup && fetch === 0 && !plan.local
    readonly property bool canStart: ready && problem === "" && !nothing && (fetch === 0 || connected || Boolean(plan.local))

    // One paragraph each: {name, text, warns}.
    readonly property var paragraphs: {
        if (!ready)
            return [{ name: "Checking", text: qsTr("Checking what’s needed…") }]
        if (problem === "no-uv")
            return [{ name: "Problem", text: qsTr("Chitra indexes your photos with uv, a free tool that isn’t installed yet. Install it with your package manager, then try again.") }]
        if (problem !== "")
            return [{ name: "Problem", text: qsTr("Couldn’t index your photos. See Diagnostics for details.") }]
        if (nothing)
            return [{ name: "Nothing", text: qsTr("All available photos are indexed.") }]
        if (!setup && fetch > 0 && !connected && !plan.local) // nothing it could do now
            return [{ name: "Offline", text: qsTr("The photos on this computer are indexed. The rest need iCloud, which is offline or signed out."), warns: true }]
        const out = []
        const graphicsCard = () => {
            if (plan.gpu === "yes" && plan.gpuDownload > 0)
                out.push({ name: "Gpu", text: qsTr("Downloads up to %1 more to use your NVIDIA graphics card.").arg(sized(plan.gpuDownload)) })
        }
        if (setup) {
            out.push({ name: "What", text: qsTr("Chitra indexes your photos so you can search by what’s in them, their text and the people you’ve named.") })
            if (plan.download > 0)
                out.push({ name: "Download", text: (plan.atMost ? qsTr("Downloads up to %1 first.")
                                                                : qsTr("Downloads about %1 first.")).arg(sized(plan.download)) })
            if (plan.gpu === "unknown")
                out.push({ name: "Gpu", text: qsTr("With a supported NVIDIA graphics card, it’s faster and downloads another %1.").arg(sized(plan.gpuDownload)) })
            else if (plan.gpu === "no")
                out.push({ name: "Gpu", text: qsTr("This can take a while in a large library.") })
            graphicsCard()
        } else {
            if (plan.local && !(plan.onlyLast && plan.others))
                out.push({ name: "What", text: qsTr("Chitra indexes the new photos on this computer.") })
            if (plan.others)
                out.push({ name: "Rest", text: qsTr("Chitra reads the text in the rest of your photos on this computer. This can take hours.") })
            // What is on this computer can be looked at all the same.
            const skipped = fetch > 0 && !connected
            if (skipped)
                out.push({ name: "Offline", text: qsTr("No photos are downloaded this time, because iCloud is offline or signed out."), warns: true })
            else if (fetch > 0 && root.kind === "text")
                out.push({ name: "Fetch", text: qsTr("Downloads larger versions of %Ln photos from iCloud, a few MB each, to read their text.", "", fetch) })
            else if (fetch > 0)
                out.push({ name: "Fetch", text: qsTr("Downloads thumbnails of %Ln photos from iCloud, about %1, to find faces.", "", fetch).arg(sized(plan.fetchBytes)) })
            graphicsCard()
            if (plan.left > 0 && !skipped)
                out.push({ name: "Left", text: qsTr("%Ln more are left for another time.", "", plan.left) })
        }
        out.push({ name: "Private", text: qsTr("Your photos stay on this computer. You can stop at any time and continue later.") })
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
        if (root.canStart && backend.indexJob.start())
            root.closeRequested()
    }
    onReadyChanged: Qt.callLater(placeFocus)
    onCanStartChanged: Qt.callLater(placeFocus)

    implicitHeight: column.implicitHeight + 18 + buttons.implicitHeight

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
                SheetText {
                    required property var modelData
                    objectName: "indexSheet" + modelData.name
                    text: modelData.text
                    color: modelData.warns ? root.warning : theme.foreground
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
        SecondaryButton {
            id: cancelButton
            objectName: "indexCancelButton"
            tall: true
            text: startButton.visible ? qsTr("Cancel") : qsTr("Close")
            onClicked: root.closeRequested()
        }
        // There from the start, so that nothing moves; it can be pressed once the sheet says what it does.
        PrimaryButton {
            id: startButton
            objectName: "indexStartButton"
            tall: true
            visible: !root.ready || (root.problem === "" && !root.nothing)
            enabled: root.canStart
            opacity: enabled ? 1 : 0.5
            text: qsTr("Start")
            Accessible.description: root.canStart ? "" : root.ready ? qsTr("iCloud is offline or signed out.") : qsTr("Checking what’s needed…")
            onClicked: root.begin()
        }
    }
}

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: status
    objectName: "syncHeader"
    property string authMessage: ""
    signal authenticationRequested()
    implicitHeight: body.implicitHeight

    readonly property bool needsAttention: ["needs_login", "session_expired", "needs_2fa", "adp_blocked"].includes(backend.authState)
    readonly property bool working: backend.syncBusy && backend.syncPhase !== "scanning"
    readonly property string coreState: needsAttention ? "attention"
        : backend.authState === "offline" ? "unreachable"
        : backend.authState === "resuming" ? "syncing"
        : backend.syncPaused ? (working ? "syncing" : "paused")
        : working ? "syncing" : "connected"
    readonly property color stateColor: coreState === "attention"
        ? (theme.light ? Qt.darker(theme.colors.yellow || theme.accent, 1.7) : theme.colors.yellow || theme.accent)
        : coreState === "syncing" ? theme.accent : theme.foreground
    readonly property string statusText: {
        const _lang = translator.language
        if (needsAttention) {
            if (backend.authState === "session_expired") return qsTr("iCloud session expired")
            if (backend.authState === "needs_2fa") return qsTr("Verification required")
            if (backend.authState === "adp_blocked") return qsTr("iCloud access blocked")
            return qsTr("Sign in to iCloud")
        }
        if (coreState === "unreachable") return qsTr("Can’t reach iCloud")
        if (backend.authState === "resuming") return qsTr("Connecting to iCloud…")
        if (backend.syncPaused) return working ? qsTr("Pausing library updates…") : qsTr("Library updates paused")
        if (backend.syncPhase === "crawl")
            return backend.syncTotal > 0
                ? qsTr("Syncing %1 / %2").arg(backend.syncSynced.toLocaleString(Qt.locale(), 'f', 0)).arg(backend.syncTotal.toLocaleString(Qt.locale(), 'f', 0))
                : qsTr("Syncing library…")
        if (backend.syncPhase === "changes") return qsTr("Checking for new photos…")
        if (backend.syncPhase === "albums") return qsTr("Syncing albums…")
        return qsTr("iCloud connected")
    }
    readonly property string pauseExplanation: backend.syncPaused
        ? qsTr("Library updates stay paused until you resume, including after restarting Chitra.")
        : qsTr("Chitra checks for changes when you return to the app or press R.")
    readonly property string attentionActionText: backend.authState === "adp_blocked" ? qsTr("Retry")
        : backend.authState === "needs_2fa" ? qsTr("Enter Code") : qsTr("Sign in to iCloud")
    readonly property bool controlFocused: quickAction.activeFocus || statusButton.activeFocus || attentionAction.activeFocus
    readonly property bool detailsOpen: details.opened
    function coreLabel(state) {
        const _lang = translator.language
        switch (state) {
        case "attention": return qsTr("iCloud needs attention")
        case "unreachable": return qsTr("Can’t reach iCloud")
        case "paused": return qsTr("Library updates paused")
        case "syncing": return qsTr("iCloud activity")
        default: return qsTr("iCloud connected")
        }
    }
    property bool ready: false
    Component.onCompleted: ready = true
    onVisibleChanged: if (!visible) details.close()
    onCoreStateChanged: {
        // Progress counts change frequently. Announce only the five core-state transitions.
        if (ready) statusButton.Accessible.announce(coreLabel(coreState), Accessible.Polite)
    }

    component ActionButton: Button {
        id: control
        implicitHeight: 34
        leftPadding: 8
        rightPadding: 8
        topPadding: 0
        bottomPadding: 0
        focusPolicy: Qt.StrongFocus
        font.pixelSize: 12
        Keys.onReturnPressed: control.clicked()
        Keys.onEnterPressed: control.clicked()
        background: Rectangle {
            radius: Math.min(5, theme.radius)
            color: control.down ? theme.colors.selection : "transparent"
            border.width: 1
            border.color: control.activeFocus ? theme.accent : control.hovered ? theme.foreground : theme.colors.selection
        }
        contentItem: Label {
            textFormat: Text.PlainText
            text: control.text
            font: control.font
            color: theme.foreground
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideRight
        }
    }

    ColumnLayout {
        id: body
        width: parent.width
        spacing: 10
        RowLayout {
            id: headerRow
            Layout.fillWidth: true
            spacing: 6
            Label {
                text: "Chitra"
                font.pixelSize: 18
                font.bold: true
                Layout.fillWidth: true
                Layout.minimumWidth: implicitWidth
            }
            ActionButton {
                id: quickAction
                objectName: "syncPauseButton"
                visible: !status.needsAttention && (backend.authState !== "resuming" || backend.syncPaused)
                text: status.coreState === "unreachable" ? qsTr("Retry") : backend.syncPaused ? qsTr("Resume") : qsTr("Pause")
                Accessible.name: status.coreState === "unreachable" ? qsTr("Retry iCloud connection") : backend.syncPaused ? qsTr("Resume sync") : qsTr("Pause sync")
                Accessible.description: qsTr("Photos and videos still download while library updates are paused.")
                ToolTip.visible: hovered
                ToolTip.delay: 400
                ToolTip.text: Accessible.name + (status.coreState === "unreachable" ? "" : " (Shift+R)") + "\n" + Accessible.description
                onClicked: status.coreState === "unreachable" ? backend.retryAuth() : backend.toggleSyncPaused()
            }
            ActionButton {
                id: statusButton
                objectName: "syncStatusButton"
                Layout.preferredWidth: 32
                Layout.minimumWidth: 32
                Layout.maximumWidth: 32
                leftPadding: 0
                rightPadding: 0
                Accessible.name: qsTr("iCloud status: %1").arg(status.coreLabel(status.coreState))
                Accessible.description: qsTr("Show sync details")
                ToolTip.visible: hovered
                ToolTip.delay: 400
                ToolTip.text: status.statusText + "\n" + qsTr("Show sync details")
                onClicked: details.opened ? details.close() : details.open()
                contentItem: Item {
                    SyncIcon {
                        objectName: "syncStateIcon"
                        anchors.centerIn: parent
                        width: 19
                        height: 19
                        kind: status.coreState
                        color: status.stateColor
                        animate: status.coreState === "syncing" && status.Window.active && status.visible
                    }
                }
            }
        }

        Rectangle {
            id: attention
            objectName: "syncAttention"
            visible: status.needsAttention
            Layout.fillWidth: true
            implicitHeight: attentionColumn.implicitHeight + 24
            color: theme.colors.lighter_background || theme.background
            radius: Math.min(6, theme.radius)
            border.color: status.stateColor
            ColumnLayout {
                id: attentionColumn
                anchors.fill: parent
                anchors.margins: 12
                spacing: 8
                Label {
                    textFormat: Text.PlainText
                    text: status.statusText
                    Layout.fillWidth: true
                    font.pixelSize: 12
                    font.bold: true
                    color: theme.foreground
                    wrapMode: Text.Wrap
                }
                Label {
                    textFormat: Text.PlainText
                    text: status.authMessage
                    Layout.fillWidth: true
                    font.pixelSize: 12
                    color: theme.foreground
                    wrapMode: Text.Wrap
                }
                ActionButton {
                    id: attentionAction
                    objectName: "syncAttentionAction"
                    Layout.fillWidth: true
                    text: status.attentionActionText
                    onClicked: status.authenticationRequested()
                    background: Rectangle {
                        color: attentionAction.down ? Qt.darker(theme.accent, 1.1) : theme.accent
                        radius: Math.min(5, theme.radius)
                        border.width: attentionAction.activeFocus ? 2 : 0
                        border.color: theme.foreground
                    }
                    contentItem: Label {
                        text: attentionAction.text
                        font: attentionAction.font
                        color: theme.accentForeground
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                        wrapMode: Text.Wrap
                    }
                }
            }
        }

    }

    Popup {
        id: details
        parent: status
        x: status.LayoutMirroring.enabled ? status.width - width : 0
        objectName: "syncDetailsPopup"
        y: headerRow.height + 6
        width: Math.min(300, Overlay.overlay ? Overlay.overlay.width - 24 : 300)
        padding: 16
        focus: true
        modal: false
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        property Item focusAfterClose: statusButton
        function closeToAction() {
            focusAfterClose = quickAction.visible ? quickAction : attentionAction
            close()
        }
        onOpened: {
            focusAfterClose = statusButton
            contentItem.forceActiveFocus(Qt.PopupFocusReason)
        }
        onClosed: if (status.visible && focusAfterClose.visible) focusAfterClose.forceActiveFocus(Qt.PopupFocusReason)
        background: Rectangle {
            color: theme.colors.lighter_background || theme.background
            border.color: theme.foreground
            radius: Math.min(8, theme.radius)
        }
        contentItem: ColumnLayout {
            focus: true
            Keys.onTabPressed: details.closeToAction()
            Keys.onBacktabPressed: details.closeToAction()
            spacing: 12
            Label {
                text: qsTr("iCloud sync")
                color: theme.foreground
                font.pixelSize: 13
                font.bold: true
            }
            Label {
                objectName: "syncStatusLabel"
                textFormat: Text.PlainText
                text: status.statusText
                Layout.fillWidth: true
                color: theme.foreground
                font.pixelSize: 13
                wrapMode: Text.Wrap
            }
            Label {
                textFormat: Text.PlainText
                text: status.needsAttention ? status.authMessage : status.pauseExplanation
                Layout.fillWidth: true
                color: theme.foreground
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
            Label {
                text: qsTr("Photos already on this computer remain available. Photos and videos still download while library updates are paused.")
                Layout.fillWidth: true
                color: theme.foreground
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
            Label {
                text: status.needsAttention ? qsTr("Use the action above Library to reconnect.")
                    : status.coreState === "unreachable" ? qsTr("Use Retry in the header to reconnect.")
                    : backend.syncPaused ? qsTr("Use Resume in the header to continue library updates.")
                    : qsTr("Shift+R pauses or resumes library updates.")
                Layout.fillWidth: true
                color: theme.foreground
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
        }
    }
}

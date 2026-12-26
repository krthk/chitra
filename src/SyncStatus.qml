import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: status
    objectName: "syncHeader"
    property string authMessage: ""
    signal authenticationRequested()
    signal signOutRequested()
    signal libraryRemovalRequested()
    signal applicationMenuRequested(bool fromKeyboard)
    property bool applicationMenuOpen: false
    readonly property Item applicationMenuButton: appMenuButton
    implicitHeight: body.implicitHeight

    readonly property bool needsAttention: ["needs_login", "session_expired", "needs_2fa", "adp_blocked", "account_mismatch", "sidecar_missing", "library_not_lockable", "already_open"].includes(backend.authState)
    // Syncing only: uploads run beside them and never hold up Sync Now or a pause.
    // The other work goes on without them, in the background and maybe for hours (#483).
    readonly property bool working: backend.syncBusy && backend.syncPhase !== "scanning"
    readonly property bool posting: Boolean(backend.albumPicker && backend.albumPicker.posting)
    readonly property string coreState: needsAttention ? "attention"
        : backend.authState === "offline" ? "unreachable"
        : backend.authState === "resuming" || backend.authState === "signing_in" || backend.authState === "verifying_2fa" || backend.authState === "clearing_library" ? "syncing"
        : backend.syncPaused ? (working || backend.uploads.uploading || posting ? "syncing" : "paused")
        : working || backend.uploads.uploading || posting ? "syncing"
        : indexText !== "" || backgroundText !== "" ? "background" : "connected"
    readonly property color stateColor: coreState === "attention"
        ? (theme.light ? Qt.darker(theme.colors.yellow || theme.accent, 1.7) : theme.colors.yellow || theme.accent)
        : coreState === "syncing" || coreState === "background" ? theme.accent : theme.foreground
    readonly property string statusText: {
        const _lang = translator.language
        if (needsAttention) {
            if (backend.authState === "session_expired") return qsTr("iCloud sign-in expired")
            if (backend.authState === "needs_2fa") return qsTr("Verification required")
            if (backend.authState === "adp_blocked") return qsTr("iCloud access blocked")
            if (backend.authState === "account_mismatch") return qsTr("Different Apple Account")
            if (["sidecar_missing", "library_not_lockable", "already_open"].includes(backend.authState)) return qsTr("iCloud sync unavailable")
            return qsTr("Sign in to iCloud")
        }
        if (coreState === "unreachable") return qsTr("Can’t reach iCloud")
        if (backend.authState === "resuming") return qsTr("Connecting to iCloud…")
        if (backend.authState === "signing_in") return qsTr("Signing in to iCloud…")
        if (backend.authState === "verifying_2fa") return qsTr("Verifying code…")
        if (backend.authState === "clearing_library") return qsTr("Removing the library from this computer…")
        if (backend.syncPaused) return working ? qsTr("Pausing sync…") : qsTr("Sync paused")
        if (backend.syncPhase === "crawl")
            return backend.syncTotal > 0
                ? qsTr("Syncing %1 of %2").arg(backend.syncSynced.toLocaleString(Qt.locale(), 'f', 0)).arg(backend.syncTotal.toLocaleString(Qt.locale(), 'f', 0))
                : qsTr("Syncing library…")
        if (backend.syncPhase === "changes") return qsTr("Checking for new photos…")
        if (backend.syncPhase === "albums") return qsTr("Syncing albums…")
        if (posting) return postText
        if (backend.uploads.uploading) return backend.uploads.statusText
        if (syncFailed) return qsTr("Couldn’t finish syncing")
        return indexText || backgroundText || connectedText
    }
    // The last sync couldn't read everything, and the next one tries again: said here, and nowhere else (#335).
    readonly property bool syncFailed: backend.syncOutcome === "failed" && backend.authState === "authenticated"
    readonly property string connectedText: {
        const _lang = translator.language
        return backend.syncOutcome === "ok" ? qsTr("Up to date") : qsTr("iCloud connected")
    }
    // As the menu opens: nothing keeps it current, and it is only a glance.
    function checkedAgo(): string {
        if (isNaN(backend.syncedAt.getTime()))
            return ""
        const minutes = Math.floor((Date.now() - backend.syncedAt.getTime()) / 60000)
        return minutes < 1 ? qsTr("Checked just now")
            : minutes < 60 ? qsTr("Checked %Ln minutes ago", "", minutes)
            : minutes < 48 * 60 ? qsTr("Checked %Ln hours ago", "", Math.floor(minutes / 60))
            : qsTr("Checked %Ln days ago", "", Math.floor(minutes / 1440))
    }
    // Photos on their way to a Shared Album (#632).
    readonly property string postText: {
        const _lang = translator.language
        if (!posting) return ""
        const picker = backend.albumPicker
        const count = n => n.toLocaleString(Qt.locale(), 'f', 0)
        return picker.postTotal > 0
            ? qsTr("Posting %1 of %2 to “%3”…").arg(count(Math.min(picker.postDone + 1, picker.postTotal))).arg(count(picker.postTotal)).arg(picker.postTitle)
            : qsTr("Posting to “%1”…").arg(picker.postTitle)
    }
    // Shared Library photos that a later sync adds to albums (#686).
    readonly property string waitingText: {
        const _lang = translator.language
        const count = backend.waitingAlbumAdds
        if (count <= 0) return ""
        return backend.waitingAlbumTitle !== ""
            ? qsTr("%Ln photos waiting to be added to “%1”", "", count).arg(backend.waitingAlbumTitle)
            : qsTr("%Ln photos waiting to be added to albums", "", count)
    }
    readonly property string indexText: {
        const _lang = translator.language
        return backend.indexRunning ? backend.indexJob.statusText
            : backend.autoIndex.state === "working" ? qsTr("Preparing search…") : "" // between two steps
    }
    readonly property string indexLeft: {
        const _lang = translator.language
        return indexText !== "" && backend.autoIndex.left > 0
            ? qsTr("%Ln photos to download for search", "", backend.autoIndex.left) : ""
    }
    // Why search doesn't get ready by itself.
    readonly property string indexHeld: {
        const _lang = translator.language
        switch (backend.autoIndex.state) {
        case "stopped": return backend.autoIndex.downloadsPhotos ? qsTr("Search setup is paused until you next open Chitra.")
                                                                  : qsTr("Search setup is paused.") // nothing is downloaded at the next start
        case "battery": return qsTr("Search setup is paused on battery. It continues at the next sync after you plug in.")
        case "failed": return backend.autoIndex.failure || qsTr("Search needs a free tool called uv. Install it with your package manager.")
        case "working": return ""
        }
        switch (backend.autoIndex.waitingFor) { // as in IndexAction; the setting is the user's own choice
        case "offline": return qsTr("Search setup continues when iCloud is back.")
        case "room": return qsTr("Not enough cache space to finish preparing search. Raise the cache limit in Preferences.")
        case "downloads": return qsTr("Some photos for search couldn’t be downloaded. Chitra will try again later.")
        default: return ""
        }
    }
    readonly property string indexTime: backend.indexRunning ? backend.indexJob.timeLeft : ""
    readonly property string backgroundText: {
        const _lang = translator.language
        const count = n => n.toLocaleString(Qt.locale(), 'f', 0)
        switch (backend.backgroundPhase) {
        case "media_types": return qsTr("Updating photo details: %1 of %2").arg(count(backend.backgroundDone)).arg(count(backend.backgroundTotal))
        case "details": return qsTr("Updating photo details: %1 of %2").arg(count(backend.backgroundDone)).arg(count(backend.backgroundTotal))
        case "people":
        case "faces": return qsTr("Syncing people…") // the faces somebody confirmed in photos
        default: return ""
        }
    }
    // Under the headline, in the menu's order: the time stays next to what it is about.
    readonly property var otherLines: [statusText === indexText ? indexTime : "", postText, waitingText, backend.uploads.statusText,
                                       indexText, statusText !== indexText ? indexTime : "", indexLeft, indexHeld, backgroundText]
        .filter(line => line !== "" && line !== statusText)
    readonly property string detailText: needsAttention ? authMessage
        : coreState === "unreachable" ? qsTr("Photos on this computer are still available.")
        : backend.authState === "clearing_library" ? ""
        : backend.syncPaused ? qsTr("New photos and changes won’t appear until you resume.")
        : syncFailed && !working ? qsTr("Chitra will try again at the next sync.")
        : ""
    // Only a full crawl lasts long enough to be worth pausing from the header. Quick checks on
    // every focus would make the button flash, so they leave pausing to the details popup.
    readonly property bool offersPause: coreState === "syncing" && backend.syncPhase === "crawl" && !backend.syncPaused
    readonly property string attentionActionText: backend.authState === "adp_blocked" || backend.authState === "already_open" ? qsTr("Retry")
        : backend.authState === "needs_2fa" ? qsTr("Enter Code")
        : backend.authState === "account_mismatch" ? qsTr("Choose…")
        : backend.authState === "sidecar_missing" || backend.authState === "library_not_lockable" ? qsTr("Diagnostics")
        : qsTr("Sign in to iCloud")
    readonly property bool controlFocused: appMenuButton.activeFocus || quickAction.activeFocus || statusButton.activeFocus || attentionAction.activeFocus
    readonly property bool detailsOpen: details.opened
    // Not only while connected: an expired session, or one iCloud can't be reached for, ends too.
    readonly property bool canSignOut: backend.authState === "authenticated"
        || (backend.appleId !== "" && ["session_expired", "offline", "needs_2fa", "adp_blocked"].includes(backend.authState))
    function coreLabel(state) {
        const _lang = translator.language
        switch (state) {
        case "attention": return qsTr("iCloud needs attention")
        case "unreachable": return qsTr("Can’t reach iCloud")
        case "paused": return qsTr("Sync paused")
        case "syncing": return qsTr("Syncing with iCloud")
        case "background": return qsTr("Working in the background")
        default: return syncFailed ? qsTr("Couldn’t finish syncing") : connectedText
        }
    }
    property bool ready: false
    Component.onCompleted: ready = true
    onVisibleChanged: if (!visible) details.close()
    onCoreStateChanged: {
        // Progress counts change frequently. Announce only the core-state transitions.
        if (ready) statusButton.Accessible.announce(coreLabel(coreState), Accessible.Polite)
    }

    component ActionButton: Button {
        id: control
        implicitHeight: 34
        leftPadding: 8
        rightPadding: 8
        topPadding: 0
        bottomPadding: 0
        focusPolicy: Qt.TabFocus // A mouse click leaves the keyboard with the photos.
        font.pixelSize: 12
        Keys.onReturnPressed: control.clicked()
        Keys.onEnterPressed: control.clicked()
        background: Rectangle {
            radius: Math.min(5, theme.radius)
            color: control.down || control.hovered ? theme.colors.selection : "transparent"
            border.width: control.activeFocus ? 1 : 0
            border.color: theme.accent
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
            spacing: 2
            AbstractButton {
                id: appMenuButton
                objectName: "applicationMenuButton"
                // As wide as its label, with the label where the sidebar's other text starts.
                Layout.leftMargin: -leftPadding
                Layout.minimumWidth: implicitWidth
                implicitWidth: brandContent.implicitWidth + leftPadding + rightPadding
                implicitHeight: 34
                leftPadding: 6
                rightPadding: 6
                focusPolicy: Qt.TabFocus
                hoverEnabled: true
                down: pressed || status.applicationMenuOpen
                Accessible.name: qsTr("Chitra menu")
                Accessible.expandable: true
                Accessible.expanded: status.applicationMenuOpen
                Accessible.description: qsTr("Open application menu")
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                Keys.onShortcutOverride: event => {
                    if (event.key === Qt.Key_Down)
                        event.accepted = true
                }
                Keys.onDownPressed: status.applicationMenuRequested(true)
                onClicked: status.applicationMenuRequested(activeFocus)
                background: Rectangle {
                    radius: Math.min(5, theme.radius)
                    color: appMenuButton.down || appMenuButton.hovered ? theme.colors.selection : "transparent"
                    border.width: appMenuButton.activeFocus ? 1 : 0
                    border.color: theme.accent
                }
                contentItem: RowLayout {
                    id: brandContent
                    spacing: 6
                    Label {
                        objectName: "appBrandLabel"
                        text: "Chitra"
                        textFormat: Text.PlainText
                        font.pixelSize: 18
                        font.bold: true
                    }
                    Label {
                        text: "\u25be"
                        font.pixelSize: 12
                        Accessible.ignored: true
                    }
                }
            }
            Item { Layout.fillWidth: true }
            ActionButton {
                id: quickAction
                objectName: "syncPauseButton"
                visible: !backend.demoMode && !status.needsAttention && (status.coreState === "unreachable" || backend.syncPaused || status.offersPause)
                // Hidden items keep the keyboard focus, so hand it to the neighbour that stays.
                onVisibleChanged: if (!visible && activeFocus && statusButton.visible) statusButton.forceActiveFocus(Qt.TabFocusReason)
                // A long translation is cut off rather than pushing the cloud out of the sidebar.
                Layout.fillWidth: true
                Layout.minimumWidth: 32
                Layout.maximumWidth: Layout.preferredWidth
                Layout.preferredWidth: status.offersPause ? 32 : implicitWidth
                text: status.coreState === "unreachable" ? qsTr("Retry") : backend.syncPaused ? qsTr("Resume") : ""
                Accessible.name: status.coreState === "unreachable" ? qsTr("Retry iCloud connection") : backend.syncPaused ? qsTr("Resume Sync") : qsTr("Pause Sync")
                Accessible.description: status.coreState === "unreachable" ? qsTr("Photos on this computer are still available.") : qsTr("Photos you open can still download.")
                ToolTip.visible: hovered
                ToolTip.delay: 400
                ToolTip.text: Accessible.name + (status.coreState === "unreachable" ? "" : " (Shift+R)") + "\n" + Accessible.description
                onClicked: status.coreState === "unreachable" ? backend.retryAuth() : backend.toggleSyncPaused()
                SyncIcon {
                    anchors.centerIn: parent
                    visible: status.offersPause
                    width: 16
                    height: 16
                    kind: "pause"
                }
            }
            ActionButton {
                id: statusButton
                visible: !backend.demoMode
                objectName: "syncStatusButton"
                Layout.preferredWidth: 32
                Layout.minimumWidth: 32
                Layout.maximumWidth: 32
                leftPadding: 0
                rightPadding: 0
                down: pressed || details.opened
                Accessible.name: qsTr("iCloud status: %1").arg(status.coreLabel(status.coreState))
                Accessible.description: [status.statusText, ...status.otherLines, qsTr("Show account and sync details")]
                    .filter(line => line !== status.coreLabel(status.coreState)).join("\n")
                ToolTip { // its own, as the attached one shows an album's title as HTML
                    id: statusTip
                    objectName: "syncStatusTip"
                    visible: statusButton.hovered && !details.opened // the menu says it, and the tooltip would cover it
                    delay: 400
                    text: status.statusText // the rest is in the menu
                    Binding { target: statusTip.contentItem; property: "textFormat"; value: Text.PlainText }
                }
                onClicked: details.opened ? details.close() : details.open()
                contentItem: Item {
                    SyncIcon {
                        objectName: "syncStateIcon"
                        anchors.centerIn: parent
                        width: 19
                        height: 19
                        kind: status.coreState === "background" ? "syncing" : status.coreState
                        color: status.stateColor
                        // Turning keeps the whole window drawing, so only for what ends soon.
                        animate: status.coreState === "syncing" && status.Window.active && status.visible
                    }
                }
            }
        }

    }

    component MenuAction: ActionButton {
        id: action
        property string shortcut: ""
        property bool prominent: false
        Layout.fillWidth: true
        implicitHeight: Math.max(34, contentItem.implicitHeight + topPadding + bottomPadding)
        Accessible.name: text
        Keys.onTabPressed: details.moveFocus(1, false)
        Keys.onBacktabPressed: details.moveFocus(-1, false)
        // Gone while it has the focus (the last waiting photo added, posting done): the next one takes it.
        onVisibleChanged: if (!visible && activeFocus) details.focusAction(0)
        background: Rectangle {
            radius: Math.min(5, theme.radius)
            color: action.prominent ? (action.down ? Qt.darker(theme.accent, 1.1) : theme.accent)
                : action.down || action.hovered ? theme.colors.selection : "transparent"
            border.width: action.activeFocus ? 1 : 0
            border.color: action.prominent ? theme.foreground : theme.accent
        }
        contentItem: RowLayout {
            spacing: 8
            opacity: action.enabled ? 1 : 0.5
            Label {
                objectName: action.objectName + "Label"
                Layout.fillWidth: true
                textFormat: Text.PlainText
                text: action.text
                font: action.font
                color: action.prominent ? theme.accentForeground : theme.foreground
                wrapMode: Text.Wrap
            }
            Label {
                objectName: action.objectName + "Shortcut"
                visible: text !== ""
                text: action.shortcut
                color: action.prominent ? theme.accentForeground : theme.foreground
                opacity: 0.75
                font.pixelSize: 11
            }
        }
    }

    Popup {
        id: details
        parent: statusButton
        objectName: "syncDetailsPopup"
        // As wide as the header, so it drops over the sidebar and never over photos.
        x: status.LayoutMirroring.enabled ? 0 : statusButton.width - width
        y: statusButton.height + 6
        width: status.width
        padding: 12
        focus: true
        modal: false
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutsideParent
        property bool fromKeyboard: false
        property var afterClose: null // what the chosen action opens, once this is out of the way
        function closeThen(action) {
            afterClose = action
            close()
        }
        function actions() {
            // In the order the popup shows them.
            return [stopPostingAction, cancelWaitingAddsAction, uploadRetryAction, uploadDiscardAction, indexStopAction, indexResumeAction, attentionAction, refreshAction, updatesAction,
                    signOutAction, removeLibraryAction]
                .filter(action => action.visible && action.enabled)
        }
        function focusAction(index) {
            const items = actions()
            if (items.length > 0)
                items[(index + items.length) % items.length].forceActiveFocus(Qt.TabFocusReason)
        }
        function moveFocus(step, wrap) {
            const items = actions()
            const index = items.findIndex(action => action.activeFocus) + step
            if (!wrap && (index < 0 || index >= items.length))
                closeToStatus()
            else
                focusAction(index)
        }
        function closeToStatus() {
            fromKeyboard = true
            close()
        }
        onAboutToShow: fromKeyboard = statusButton.activeFocus
        onOpened: {
            if (fromKeyboard)
                focusAction(0)
            else
                contentItem.forceActiveFocus(Qt.PopupFocusReason)
        }
        onClosed: {
            if (fromKeyboard && statusButton.visible)
                statusButton.forceActiveFocus(Qt.PopupFocusReason)
            const action = afterClose
            afterClose = null
            if (action)
                action()
        }
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.muted || theme.foreground
            radius: Math.min(8, theme.radius)
        }
        contentItem: ColumnLayout {
            focus: true
            // Popups live in the window overlay, outside the mirrored sidebar.
            LayoutMirroring.enabled: status.LayoutMirroring.enabled
            LayoutMirroring.childrenInherit: true
            Keys.onTabPressed: details.moveFocus(1, false)
            Keys.onBacktabPressed: details.moveFocus(-1, false)
            Keys.onDownPressed: details.moveFocus(1, true)
            Keys.onUpPressed: details.moveFocus(-1, true)
            Keys.onShortcutOverride: event => {
                if (event.key === Qt.Key_Home || event.key === Qt.Key_End
                    || (event.key === Qt.Key_R && !(event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier))))
                    event.accepted = true
            }
            Keys.onPressed: event => {
                if (event.key === Qt.Key_Home || event.key === Qt.Key_End) {
                    details.focusAction(event.key === Qt.Key_Home ? 0 : -1)
                    event.accepted = true
                } else if (event.key === Qt.Key_R && !(event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier))) {
                    details.close()
                    if (event.modifiers & Qt.ShiftModifier)
                        backend.toggleSyncPaused()
                    else
                        backend.refreshNow()
                    event.accepted = true
                }
            }
            spacing: 8
            Label {
                objectName: "syncStatusLabel"
                textFormat: Text.PlainText
                text: status.statusText
                Layout.fillWidth: true
                color: theme.foreground
                font.pixelSize: 13
                font.bold: true
                wrapMode: Text.Wrap
            }
            Label {
                objectName: "syncTimeLabel"
                visible: text !== "" && status.statusText === status.indexText
                textFormat: Text.PlainText
                text: status.indexTime
                Layout.fillWidth: true
                color: theme.foreground
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
            Label {
                objectName: "syncCheckedLabel"
                visible: text !== "" && backend.syncOutcome === "ok" && status.statusText === status.connectedText
                textFormat: Text.PlainText
                text: {
                    const _lang = translator.language
                    return details.opened || details.visible ? status.checkedAgo() : ""
                }
                Layout.fillWidth: true
                color: theme.colors.muted || theme.foreground
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
            Label {
                objectName: "syncAccountLabel"
                visible: status.canSignOut && text !== ""
                textFormat: Text.PlainText
                text: backend.appleId
                Layout.fillWidth: true
                color: theme.colors.muted || theme.foreground
                font.pixelSize: 12
                wrapMode: Text.WrapAnywhere
            }
            Label {
                objectName: "syncDetailLabel"
                textFormat: Text.PlainText
                visible: text !== ""
                text: status.detailText
                Layout.fillWidth: true
                color: theme.foreground
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
            Label {
                objectName: "postStatusLabel"
                visible: text !== "" && text !== status.statusText
                textFormat: Text.PlainText
                text: status.postText
                Layout.fillWidth: true
                color: theme.foreground
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
            MenuAction {
                id: stopPostingAction
                objectName: "stopPostingAction"
                visible: status.posting
                enabled: status.posting && !backend.albumPicker.stopping
                text: status.posting && backend.albumPicker.stopping ? qsTr("Stopping…") : qsTr("Stop Posting")
                onClicked: {
                    details.close()
                    backend.albumPicker.stopPosting()
                }
            }
            Label {
                objectName: "waitingAddsLabel"
                visible: text !== ""
                textFormat: Text.PlainText
                text: status.waitingText
                Layout.fillWidth: true
                color: theme.foreground
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
            MenuAction {
                id: cancelWaitingAddsAction
                objectName: "cancelWaitingAddsAction"
                visible: status.waitingText !== ""
                text: qsTr("Cancel Adding")
                Accessible.description: status.waitingText
                onClicked: {
                    details.close()
                    backend.cancelWaitingAlbumAdds()
                }
            }
            // Files on their way to iCloud (F3.7): why they wait, and what failed (Q29).
            Label {
                objectName: "uploadStatusLabel"
                visible: text !== "" && text !== status.statusText
                textFormat: Text.PlainText
                text: backend.uploads.statusText
                Layout.fillWidth: true
                color: theme.foreground
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
            Label {
                objectName: "uploadFailedLabel"
                visible: backend.uploads.failedCount > 0
                textFormat: Text.PlainText
                text: qsTr("%Ln files couldn’t be uploaded", "", backend.uploads.failedCount)
                Layout.fillWidth: true
                color: theme.colors.red || theme.foreground
                font.pixelSize: 12
                font.bold: true
                wrapMode: Text.Wrap
            }
            Repeater {
                model: backend.uploads.failed.slice(0, 5)
                delegate: Label {
                    required property var modelData
                    objectName: "uploadFailedItem"
                    textFormat: Text.PlainText
                    text: modelData.name + " — " + modelData.reason
                    Layout.fillWidth: true
                    color: theme.foreground
                    font.pixelSize: 11
                    elide: Text.ElideMiddle
                }
            }
            MenuAction {
                id: uploadRetryAction
                objectName: "uploadRetryAction"
                visible: backend.uploads.failedCount > 0
                enabled: backend.canUpload
                text: qsTr("Retry Failed Uploads")
                onClicked: {
                    details.close()
                    backend.uploads.retry([])
                }
            }
            MenuAction {
                id: uploadDiscardAction
                objectName: "uploadDiscardAction"
                visible: backend.uploads.failedCount > 0
                text: qsTr("Discard Failed Uploads")
                onClicked: {
                    details.close()
                    backend.uploads.discard([])
                }
            }
            Label {
                objectName: "indexStatusLabel"
                visible: text !== "" && text !== status.statusText
                textFormat: Text.PlainText
                text: status.indexText
                Layout.fillWidth: true
                color: theme.foreground
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
            Label {
                objectName: "indexTimeLabel"
                visible: text !== "" && status.statusText !== status.indexText
                textFormat: Text.PlainText
                text: status.indexTime
                Layout.fillWidth: true
                color: theme.colors.muted || theme.foreground
                font.pixelSize: 11
                wrapMode: Text.Wrap
            }
            Label {
                objectName: "indexLeftLabel"
                visible: text !== ""
                textFormat: Text.PlainText
                text: status.indexLeft
                Layout.fillWidth: true
                color: theme.colors.muted || theme.foreground
                font.pixelSize: 11
                wrapMode: Text.Wrap
            }
            MenuAction {
                id: indexStopAction
                objectName: "indexStopAction"
                visible: status.indexText !== ""
                enabled: status.indexText !== "" && !(backend.indexRunning && backend.indexJob.stopping)
                text: qsTr("Stop Preparing Search")
                onClicked: {
                    details.close()
                    if (backend.autoIndex.state === "working")
                        backend.autoIndex.stop()
                    else
                        backend.indexJob.stop()
                }
            }
            Label {
                objectName: "indexHeldLabel"
                visible: text !== ""
                textFormat: Text.PlainText
                text: status.indexHeld
                Layout.fillWidth: true
                color: theme.foreground
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
            MenuAction {
                id: indexResumeAction
                objectName: "indexResumeAction"
                readonly property bool goesOn: ["stopped", "battery"].includes(backend.autoIndex.state)
                visible: status.indexHeld !== "" && (backend.autoIndex.state !== "idle" || backend.autoIndex.waitingFor === "downloads")
                text: goesOn ? qsTr("Continue") : qsTr("Retry")
                onClicked: {
                    details.close()
                    backend.autoIndex.resume()
                }
            }
            Label {
                objectName: "backgroundStatusLabel"
                visible: text !== "" && text !== status.statusText
                textFormat: Text.PlainText
                text: status.backgroundText
                Layout.fillWidth: true
                color: theme.foreground
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
            MenuAction {
                id: attentionAction
                objectName: "syncAttentionAction"
                visible: status.needsAttention || status.coreState === "unreachable"
                prominent: true
                text: status.coreState === "unreachable" ? qsTr("Retry") : status.attentionActionText
                onClicked: {
                    if (status.needsAttention) {
                        details.closeThen(status.authenticationRequested)
                    } else {
                        details.close()
                        backend.retryAuth()
                    }
                }
            }
            MenuAction {
                id: refreshAction
                objectName: "syncRefreshAction"
                visible: !status.needsAttention && status.coreState !== "unreachable" && !backend.syncPaused
                enabled: backend.authState === "authenticated" && !status.working
                text: qsTr("Sync Now")
                shortcut: "R"
                onClicked: {
                    details.close()
                    backend.refreshNow()
                }
            }
            MenuAction {
                id: updatesAction
                objectName: "syncUpdatesAction"
                visible: !status.needsAttention && status.coreState !== "unreachable"
                enabled: backend.authState !== "clearing_library"
                text: backend.syncPaused ? qsTr("Resume Sync") : qsTr("Pause Sync")
                shortcut: "Shift+R"
                onClicked: {
                    details.close()
                    backend.toggleSyncPaused()
                }
            }
            Label {
                objectName: "syncDownloadNote"
                visible: backend.syncPaused && backend.authState === "authenticated"
                text: qsTr("Photos you open can still download.")
                Layout.fillWidth: true
                color: theme.foreground
                opacity: 0.75
                font.pixelSize: 11
                wrapMode: Text.Wrap
            }
            Rectangle {
                visible: signOutAction.visible || removeLibraryAction.visible
                Layout.fillWidth: true
                implicitHeight: 1
                color: theme.colors.selection
            }
            MenuAction {
                id: signOutAction
                objectName: "signOutAction"
                visible: status.canSignOut
                text: qsTr("Sign Out…")
                onClicked: details.closeThen(status.signOutRequested)
            }
            // For a library an earlier sign-out kept.
            MenuAction {
                id: removeLibraryAction
                objectName: "removeLibraryAction"
                visible: backend.authState === "needs_login" && backend.wholeLibraryCount > 0
                text: qsTr("Remove Library from This Computer…")
                onClicked: details.closeThen(status.libraryRemovalRequested)
            }
        }
    }
}

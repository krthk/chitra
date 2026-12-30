// Sign out of iCloud, or (removeOnly) remove the library an earlier sign-out kept: the content
// of a small in-window dialog, loaded by Main.qml on first open so it costs nothing until then.
// Keeping the library is always the default, so Return never deletes anything by itself.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: root
    objectName: "signOutSheet"

    property bool removeOnly: false
    property bool removeChosen: false

    signal closeRequested()

    // Yellow text needs darkening on a light theme, as in SyncStatus.qml.
    readonly property color warning: theme.light ? Qt.darker(theme.colors.yellow, 1.7) : theme.colors.yellow

    readonly property int photos: backend.wholeLibraryCount
    readonly property int waiting: backend.uploads.pendingCount
    readonly property int cancelled: waiting + backend.uploads.failedCount
    readonly property int pasted: backend.uploads.pastedCount
    // What removing frees, or "" while that isn't measured or isn't worth naming.
    readonly property string size: {
        const _lang = translator.language
        const mb = backend.cacheThumbMb + backend.cacheOriginalsMb
        return mb >= 1 ? Qt.locale().formattedDataSize(mb * 1024 * 1024, 1, Locale.DataSizeTraditionalFormat) : ""
    }

    function reset() {
        removeChosen = false
        scroller.contentY = 0
        if (removeOnly)
            cancelButton.forceActiveFocus(Qt.TabFocusReason)
        else
            keepChoice.forceActiveFocus(Qt.TabFocusReason)
    }

    // Scrolls the answer chosen into view where the dialog is too small for both.
    function showChoice() {
        const target = removeChosen ? removeChoice : keepChoice
        if (removeOnly)
            return
        const top = target.mapToItem(column, 0, 0).y
        scroller.contentY = Math.max(0, Math.min(scroller.contentY, top), top + target.height - scroller.height)
    }

    function confirm() {
        const remove = root.removeOnly || root.removeChosen
        root.closeRequested()
        backend.signOut(remove)
    }

    implicitHeight: column.implicitHeight + 18 + buttons.implicitHeight

    // One of the two answers: a radio button with what it means.
    component Choice: AbstractButton {
        id: choice
        property bool chosen: false
        property string detail: ""
        property list<string> warnings: []
        Layout.fillWidth: true
        // One Tab stop for the pair, as for any radio group.
        focusPolicy: chosen ? Qt.StrongFocus : Qt.ClickFocus
        padding: 12
        Accessible.role: Accessible.RadioButton
        Accessible.name: text
        Accessible.description: [detail].concat(warnings).join(" ")
        Accessible.checkable: true
        Accessible.checked: chosen
        Keys.onReturnPressed: root.confirm()
        Keys.onEnterPressed: root.confirm()
        background: Rectangle {
            radius: Math.min(5, theme.radius)
            color: choice.chosen ? Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, 0.1) : "transparent"
            border.width: choice.chosen && choice.activeFocus ? 2 : 1
            border.color: choice.chosen ? theme.accent : choice.hovered ? theme.colors.muted : theme.colors.selection
        }
        contentItem: RowLayout {
            spacing: 10
            Rectangle {
                Layout.alignment: Qt.AlignTop
                implicitWidth: 16
                implicitHeight: 16
                radius: 8
                color: "transparent"
                border.width: choice.chosen ? 2 : 1
                border.color: choice.chosen ? theme.accent : theme.colors.muted
                Rectangle {
                    anchors.centerIn: parent
                    visible: choice.chosen
                    width: 8
                    height: 8
                    radius: 4
                    color: theme.accent
                }
            }
            ColumnLayout {
                spacing: 2
                SheetText { text: choice.text; font.bold: true }
                SheetText { text: choice.detail; color: theme.colors.muted }
                Repeater {
                    model: choice.warnings
                    SheetText {
                        required property string modelData
                        text: modelData
                        color: root.warning
                    }
                }
            }
        }
    }

    readonly property list<string> removeWarnings: {
        const lines = []
        if (cancelled > 0)
            lines.push(qsTr("%Ln photos waiting to upload will be canceled.", "", cancelled))
        if (pasted > 0)
            lines.push(qsTr("%Ln were pasted into Chitra and may have no other copy.", "", pasted))
        return lines
    }

    Flickable {
        id: scroller
        objectName: "signOutScroller"
        anchors { left: parent.left; right: parent.right; top: parent.top; bottom: buttons.top; bottomMargin: 18 }
        contentWidth: width
        contentHeight: column.implicitHeight
        boundsBehavior: Flickable.StopAtBounds
        interactive: contentHeight > height
        clip: interactive
        WheelScroller { flickable: scroller }
        // The window was resized, or a size measured late made an answer longer.
        onHeightChanged: Qt.callLater(root.showChoice)

        ColumnLayout {
            id: column
            width: scroller.width
            onHeightChanged: Qt.callLater(root.showChoice)
            spacing: 14

            SheetText {
                objectName: "signOutIntro"
                visible: !root.removeOnly
                text: qsTr("Chitra will stop syncing on this computer. Your photos stay in iCloud and on your other devices.")
            }
            SheetText {
                objectName: "removeLibraryIntro"
                visible: root.removeOnly
                text: root.size !== ""
                      ? qsTr("This frees %1. Your photos stay in iCloud, and signing in again downloads the library.").arg(root.size)
                      : qsTr("Your photos stay in iCloud, and signing in again downloads the library.")
            }
            Repeater {
                model: root.removeOnly ? root.removeWarnings : []
                SheetText {
                    required property string modelData
                    text: modelData
                    color: root.warning
                }
            }

            ColumnLayout {
                visible: !root.removeOnly
                spacing: 8
                Keys.onUpPressed: choose(false)
                Keys.onDownPressed: choose(true)
                function choose(remove: bool) {
                    root.removeChosen = remove
                    const target = remove ? removeChoice : keepChoice
                    target.forceActiveFocus(Qt.TabFocusReason)
                    root.showChoice()
                }

                SheetText { text: qsTr("The library on this computer") }
                Choice {
                    id: keepChoice
                    objectName: "keepLibraryChoice"
                    chosen: !root.removeChosen
                    text: qsTr("Keep it")
                    detail: qsTr("Browse %Ln photos offline. Anyone who uses your account on this computer can still see them.", "", root.photos)
                    warnings: root.waiting > 0
                              ? [qsTr("%Ln photos waiting to upload will continue when you sign in again.", "", root.waiting)] : []
                    onClicked: root.removeChosen = false
                }
                Choice {
                    id: removeChoice
                    objectName: "removeLibraryChoice"
                    chosen: root.removeChosen
                    text: qsTr("Remove it")
                    detail: root.size !== ""
                            ? qsTr("Frees %1. Signing in again downloads the library from iCloud.").arg(root.size)
                            : qsTr("Signing in again downloads the library from iCloud.")
                    warnings: root.removeWarnings
                    onClicked: root.removeChosen = true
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
        // Removing is the plain button in red, and Cancel the default, as when deleting a photo.
        SecondaryButton {
            objectName: "removeLibraryButton"
            tall: true
            visible: root.removeOnly
            text: qsTr("Remove")
            textColor: theme.colors.red
            onClicked: root.confirm()
        }
        SecondaryButton {
            id: cancelButton
            objectName: "signOutCancelButton"
            tall: true
            highlighted: root.removeOnly
            text: qsTr("Cancel")
            onClicked: root.closeRequested()
        }
        PrimaryButton {
            objectName: "signOutConfirmButton"
            tall: true
            visible: !root.removeOnly
            text: root.removeChosen ? qsTr("Sign Out and Remove") : qsTr("Sign Out")
            onClicked: root.confirm()
        }
    }
}

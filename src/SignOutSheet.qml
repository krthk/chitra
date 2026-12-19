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

    property var backendRef: null
    property var themeObj: null
    property string languageKey: "en"
    property bool rightToLeft: false
    property bool removeOnly: false
    property bool removeChosen: false

    signal closeRequested()

    readonly property color fg: themeObj ? themeObj.foreground : "white"
    readonly property color muted: themeObj ? (themeObj.colors.muted || themeObj.foreground) : "gray"
    readonly property color line: themeObj ? themeObj.colors.selection : "#333"
    readonly property color accent: themeObj ? themeObj.accent : "#4DA3FF"
    readonly property color danger: themeObj ? (themeObj.colors.red || themeObj.accent) : "red"
    // Yellow text needs darkening on a light theme, as in SyncStatus.qml.
    readonly property color warning: themeObj
        ? (themeObj.light ? Qt.darker(themeObj.colors.yellow || themeObj.accent, 1.7) : themeObj.colors.yellow || themeObj.accent)
        : "orange"
    readonly property int cornerRadius: themeObj ? themeObj.radius : 8

    readonly property int photos: backendRef ? backendRef.wholeLibraryCount : 0
    readonly property int waiting: backendRef ? backendRef.uploads.pendingCount : 0
    readonly property int cancelled: backendRef ? waiting + backendRef.uploads.failedCount : 0
    readonly property int pasted: backendRef ? backendRef.uploads.pastedCount : 0
    // What removing frees, or "" while that isn't measured or isn't worth naming.
    readonly property string size: {
        const _lang = root.languageKey
        const mb = backendRef ? backendRef.cacheThumbMb + backendRef.cacheOriginalsMb : 0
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
        if (removeOnly || !target.activeFocus)
            return
        const top = target.mapToItem(column, 0, 0).y
        scroller.contentY = Math.max(0, Math.min(scroller.contentY, top), top + target.height - scroller.height)
    }

    function confirm() {
        const remove = root.removeOnly || root.removeChosen
        root.closeRequested()
        root.backendRef.signOut(remove)
    }

    implicitHeight: column.implicitHeight + 18 + buttons.implicitHeight
    LayoutMirroring.enabled: rightToLeft
    LayoutMirroring.childrenInherit: true

    component Line: Label {
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 13
        color: root.fg
        textFormat: Text.PlainText
    }

    // Drawn like Main.qml's SecondaryButton and PrimaryButton.
    component SheetButton: AbstractButton {
        id: sheetButton
        property bool primary: false
        property color textColor: primary ? (root.themeObj ? root.themeObj.accentForeground : "black") : root.fg
        focusPolicy: Qt.StrongFocus
        implicitHeight: 34
        implicitWidth: buttonLabel.implicitWidth + 28
        Accessible.role: Accessible.Button
        Accessible.name: text
        Keys.onReturnPressed: clicked()
        Keys.onEnterPressed: clicked()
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
            color: sheetButton.textColor
            textFormat: Text.PlainText
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
    }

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
            radius: Math.min(5, root.cornerRadius)
            color: choice.chosen ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.1) : "transparent"
            border.width: choice.chosen && choice.activeFocus ? 2 : 1
            border.color: choice.chosen ? root.accent : choice.hovered ? root.muted : root.line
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
                border.color: choice.chosen ? root.accent : root.muted
                Rectangle {
                    anchors.centerIn: parent
                    visible: choice.chosen
                    width: 8
                    height: 8
                    radius: 4
                    color: root.accent
                }
            }
            ColumnLayout {
                spacing: 2
                Line { text: choice.text; font.bold: true }
                Line { text: choice.detail; color: root.muted }
                Repeater {
                    model: choice.warnings
                    Line {
                        required property string modelData
                        text: modelData
                        color: root.warning
                    }
                }
            }
        }
    }

    readonly property list<string> removeWarnings: {
        const _lang = root.languageKey
        const lines = []
        if (cancelled > 0)
            lines.push(qsTr("%Ln photos waiting to upload will be cancelled.", "", cancelled))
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

            Line {
                objectName: "signOutIntro"
                visible: !root.removeOnly
                text: qsTr("Chitra will stop updating on this computer. Your photos stay in iCloud and on your other devices.")
            }
            Line {
                objectName: "removeLibraryIntro"
                visible: root.removeOnly
                text: root.size !== ""
                      ? qsTr("This frees %1. Your photos stay in iCloud, and signing in again downloads the library.").arg(root.size)
                      : qsTr("Your photos stay in iCloud, and signing in again downloads the library.")
            }
            Repeater {
                model: root.removeOnly ? root.removeWarnings : []
                Line {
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

                Line { text: qsTr("The library on this computer") }
                Choice {
                    id: keepChoice
                    objectName: "keepLibraryChoice"
                    chosen: !root.removeChosen
                    text: qsTr("Keep it")
                    detail: qsTr("Browse %Ln photos offline. Anyone using this computer account can still see them.", "", root.photos)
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
        SheetButton {
            objectName: "removeLibraryButton"
            visible: root.removeOnly
            text: qsTr("Remove")
            textColor: root.danger
            onClicked: root.confirm()
        }
        SheetButton {
            id: cancelButton
            objectName: "signOutCancelButton"
            primary: root.removeOnly
            text: qsTr("Cancel")
            onClicked: root.closeRequested()
        }
        SheetButton {
            objectName: "signOutConfirmButton"
            visible: !root.removeOnly
            primary: true
            text: root.removeChosen ? qsTr("Sign Out and Remove") : qsTr("Sign Out")
            onClicked: root.confirm()
        }
    }
}

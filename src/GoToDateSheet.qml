// Go to date (Ctrl+G, #41): the content of a small in-window box, loaded by Main.qml on
// first open so it costs nothing until then. As you type it reads back the date it
// understood (backend.describeDate); Return goes to the first photo on or after it.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: root
    objectName: "goToDateSheet"

    property var backendRef: null
    property var themeObj: null
    property string languageKey: "en"
    property bool rightToLeft: false

    signal closeRequested()
    signal went() // jumped: Main.qml closes the box and focuses the grid

    readonly property color fg: themeObj ? themeObj.foreground : "white"
    readonly property color muted: themeObj ? (themeObj.colors.muted || themeObj.foreground) : "gray"
    readonly property color line: themeObj ? themeObj.colors.selection : "#333"
    readonly property color accent: themeObj ? themeObj.accent : "#4DA3FF"
    readonly property color errorColor: themeObj ? (themeObj.colors.red || themeObj.accent) : "red"
    readonly property int cornerRadius: themeObj ? themeObj.radius : 8

    // {valid, error, text}: month names and formats follow the language.
    readonly property var reading: {
        const _lang = root.languageKey
        return backendRef ? backendRef.describeDate(field.text) : { valid: false, error: false, text: "" }
    }

    // The last date stays, selected, so typing replaces it and Return goes there again.
    function focusField() {
        field.selectAll()
        field.forceActiveFocus()
    }

    function go() {
        if (root.backendRef && root.backendRef.goToDate(field.text))
            root.went()
    }

    implicitWidth: 380
    implicitHeight: column.implicitHeight
    LayoutMirroring.enabled: rightToLeft
    LayoutMirroring.childrenInherit: true

    // Only while shown: armed when hidden, it would clash with Main.qml's opener (#278).
    Shortcut {
        sequence: "Ctrl+G"
        enabled: root.visible
        onActivated: root.closeRequested()
    }

    // Drawn like Main.qml's SecondaryButton and PrimaryButton.
    component SheetButton: AbstractButton {
        id: sheetButton
        property bool primary: false
        focusPolicy: Qt.StrongFocus
        implicitHeight: 34
        implicitWidth: buttonLabel.implicitWidth + 24
        Accessible.role: Accessible.Button
        Accessible.name: text
        Keys.onReturnPressed: clicked()
        Keys.onEnterPressed: clicked()
        background: Rectangle {
            radius: Math.min(6, root.cornerRadius)
            color: sheetButton.primary ? root.accent : (sheetButton.down ? root.line : "transparent")
            opacity: sheetButton.enabled ? (sheetButton.down ? 0.85 : 1) : 0.5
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

    ColumnLayout {
        id: column
        anchors.left: parent.left
        anchors.right: parent.right
        spacing: 10

        TextField {
            id: field
            objectName: "goToDateField"
            Layout.fillWidth: true
            selectByMouse: true
            Accessible.name: qsTr("Date")
            Accessible.description: hint.text
            onAccepted: root.go()
        }

        Label {
            id: hint
            objectName: "goToDateHint"
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            font.pixelSize: 12
            textFormat: Text.PlainText
            color: root.reading.error ? root.errorColor : root.reading.valid ? root.fg : root.muted
            text: root.reading.text
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: 4
            spacing: 10
            Item { Layout.fillWidth: true }
            SheetButton {
                objectName: "goToDateCancelButton"
                text: qsTr("Cancel")
                onClicked: root.closeRequested()
            }
            SheetButton {
                objectName: "goToDateButton"
                primary: true
                text: qsTr("Go")
                enabled: root.reading.valid && !!root.backendRef && !root.backendRef.viewLoading
                onClicked: root.go()
            }
        }
    }
}

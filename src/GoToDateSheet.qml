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

    signal closeRequested()
    signal went() // jumped: Main.qml closes the box and focuses the grid

    // {valid, error, text}: month names and formats follow the language.
    readonly property var reading: {
        const _lang = translator.language
        return backend.describeDate(field.text)
    }

    // The last date stays, selected, so typing replaces it and Return goes there again.
    function focusField() {
        field.selectAll()
        field.forceActiveFocus()
    }

    function go() {
        if (backend.goToDate(field.text))
            root.went()
    }

    implicitWidth: 380
    implicitHeight: column.implicitHeight

    // Only while shown: armed when hidden, it would clash with Main.qml's opener (#278).
    Shortcut {
        sequence: "Ctrl+G"
        enabled: root.visible
        onActivated: root.closeRequested()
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

        SheetText {
            id: hint
            objectName: "goToDateHint"
            font.pixelSize: 12
            color: root.reading.error ? theme.colors.red : root.reading.valid ? theme.foreground : theme.colors.muted
            text: root.reading.text
        }

        SheetButtonRow {
            SecondaryButton {
                objectName: "goToDateCancelButton"
                tall: true
                text: qsTr("Cancel")
                onClicked: root.closeRequested()
            }
            PrimaryButton {
                objectName: "goToDateButton"
                tall: true
                text: qsTr("Go")
                enabled: root.reading.valid && !backend.viewLoading
                opacity: enabled ? 1 : 0.5
                onClicked: root.go()
            }
        }
    }
}

// The verification code of the two-factor dialog, loaded by Main.qml on first open.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ColumnLayout {
    id: root
    objectName: "twoFactorSheet"

    property bool showingEmptyCodeError: false
    property bool showingBackendError: false
    readonly property string validationError: showingEmptyCodeError
        ? qsTr("Enter the 6-digit verification code.")
        : (showingBackendError ? backend.errorMessage : "")

    signal submitted()
    signal cancelled()

    function submitIfValid() {
        showingBackendError = false
        showingEmptyCodeError = codeField.text.trim() === ""
        if (!showingEmptyCodeError)
            submitted()
    }
    function reset() {
        clear()
        showingBackendError = backend.errorMessage !== ""
        codeField.forceActiveFocus()
    }
    function clear() {
        codeField.text = ""
        showingEmptyCodeError = false
        showingBackendError = false
    }
    function verify() {
        if (codeField.text.trim() !== "")
            backend.submit2FA(codeField.text.trim())
    }

    spacing: 12

    SheetText {
        text: qsTr("Enter the 6-digit verification code sent to your trusted Apple device.")
    }

    TextField {
        id: codeField
        objectName: "twoFactorCodeField"
        Layout.fillWidth: true
        inputMethodHints: Qt.ImhSensitiveData // never recorded (diagnostics.record)
        placeholderText: qsTr("6-digit code")
        onTextEdited: {
            root.showingEmptyCodeError = false
            root.showingBackendError = false
        }
        onAccepted: root.submitIfValid()
    }

    SheetText {
        visible: root.validationError !== ""
        font.pixelSize: 12
        color: theme.colors.red
        text: root.validationError
    }

    SheetButtonRow {
        SecondaryButton {
            objectName: "twoFactorCancelButton"
            text: qsTr("Cancel")
            onClicked: root.cancelled()
        }
        PrimaryButton {
            objectName: "twoFactorSubmitButton"
            text: qsTr("Verify")
            onClicked: root.submitIfValid()
        }
    }
}

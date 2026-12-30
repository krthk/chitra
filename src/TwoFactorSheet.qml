// The verification code of the two-factor dialog, loaded by Main.qml on first open.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ColumnLayout {
    id: root
    objectName: "twoFactorSheet"

    property bool rightToLeft: false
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
    LayoutMirroring.enabled: root.rightToLeft
    LayoutMirroring.childrenInherit: true

    Label {
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 13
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

    Label {
        visible: root.validationError !== ""
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 12
        color: theme.colors.red || theme.accent
        textFormat: Text.PlainText
        text: root.validationError
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.topMargin: 4
        spacing: 10
        Item { Layout.fillWidth: true }
        SecondaryButton {
            objectName: "twoFactorCancelButton"
            text: qsTr("Cancel")
            focusPolicy: Qt.StrongFocus
            onClicked: root.cancelled()
        }
        PrimaryButton {
            objectName: "twoFactorSubmitButton"
            text: qsTr("Verify")
            focusPolicy: Qt.StrongFocus
            onClicked: root.submitIfValid()
        }
    }
}

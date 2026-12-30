// The Apple Account fields of the sign-in dialog, loaded by Main.qml on first open.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ColumnLayout {
    id: root
    objectName: "signInSheet"

    property string validationError: ""

    signal submitted()
    signal cancelled()

    function submitIfValid() {
        if (appleIdField.text.trim() === "" || passwordField.text === "") {
            validationError = qsTr("Enter your Apple Account email and password.")
            return
        }
        validationError = ""
        submitted()
    }
    function reset() {
        clear()
        appleIdField.text = backend.appleId
        if (appleIdField.text === "")
            appleIdField.forceActiveFocus()
        else
            passwordField.forceActiveFocus()
    }
    function clear() {
        passwordField.text = ""
        validationError = ""
    }
    function signIn() {
        if (appleIdField.text.trim() !== "" && passwordField.text !== "")
            backend.signIn(appleIdField.text.trim(), passwordField.text)
        passwordField.text = ""
    }

    spacing: 12

    SheetText {
        font.pixelSize: 12
        color: theme.colors.muted
        text: qsTr("Your sign-in goes directly to Apple. Chitra never saves your password or collects usage data.")
    }

    TextField {
        id: appleIdField
        objectName: "appleIdField"
        Layout.fillWidth: true
        placeholderText: qsTr("Apple Account (email)")
        onTextEdited: root.validationError = ""
        onAccepted: passwordField.forceActiveFocus()
    }

    TextField {
        id: passwordField
        objectName: "passwordField"
        Layout.fillWidth: true
        placeholderText: qsTr("Password")
        echoMode: TextInput.Password
        onTextEdited: root.validationError = ""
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
            objectName: "signInCancelButton"
            text: qsTr("Cancel")
            onClicked: root.cancelled()
        }
        PrimaryButton {
            objectName: "signInSubmitButton"
            text: qsTr("Sign In")
            onClicked: root.submitIfValid()
        }
    }
}

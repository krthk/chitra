// The Apple Account fields of the sign-in dialog, loaded by Main.qml on first open.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ColumnLayout {
    id: root
    objectName: "signInSheet"

    property bool rightToLeft: false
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
    LayoutMirroring.enabled: root.rightToLeft
    LayoutMirroring.childrenInherit: true

    Label {
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: 12
        color: theme.colors.muted || theme.foreground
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
            objectName: "signInCancelButton"
            text: qsTr("Cancel")
            focusPolicy: Qt.StrongFocus
            onClicked: root.cancelled()
        }
        PrimaryButton {
            objectName: "signInSubmitButton"
            text: qsTr("Sign In")
            focusPolicy: Qt.StrongFocus
            onClicked: root.submitIfValid()
        }
    }
}

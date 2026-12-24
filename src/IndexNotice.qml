// Said once, above the photos, when Chitra gets search ready by itself for the first time (#481):
// what it does, what it downloads, and how to stop it or turn it off. Loaded by Main.qml.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Rectangle {
    id: root

    property var auto: null // AutoIndex
    property var themeObj: null
    property string languageKey: "en"
    readonly property bool controlFocused: stopButton.activeFocus || preferencesButton.activeFocus || dismissButton.activeFocus
    signal preferencesRequested()
    signal focusReleased()

    readonly property color fg: themeObj ? themeObj.foreground : "white"
    readonly property string message: {
        const _lang = root.languageKey
        if (!auto)
            return ""
        const lines = [qsTr("Chitra is getting search ready, so that you can find photos by what is in them. This happens on this computer, and nothing leaves it.")]
        if (auto.softwareBytes > 0)
            lines.push(qsTr("First it downloads what it needs for that, up to %1.").arg(sized(auto.softwareBytes)))
        if (auto.gpuBytes > 0)
            lines.push(qsTr("With an NVIDIA graphics card, that is up to %1 more.").arg(sized(auto.gpuBytes)))
        // indexworker.h has the sizes
        if (auto.downloadsPhotos && auto.textKnown && auto.photoBytes >= 0) {
            if (auto.photoBytes > 0)
                lines.push(qsTr("Then it downloads photos from iCloud that aren’t here, to find faces and read text: about %1 in all.").arg(sized(auto.photoBytes)))
        } else if (auto.downloadsPhotos && auto.photoBytes > 0) {
            lines.push(qsTr("Then it downloads photos from iCloud that aren’t here: about %1 to find faces in, and larger copies to read text in, a few MB each. How many of those isn’t known yet.").arg(sized(auto.photoBytes)))
        } else if (auto.downloadsPhotos) {
            lines.push(qsTr("Then it downloads photos from iCloud that aren’t here: small copies to find faces in, about %1 each, and larger copies to read text in, a few MB each. How many isn’t known yet.").arg(sized(1e5)))
        }
        return lines.join(" ")
    }

    function sized(bytes) {
        return Qt.locale().formattedDataSize(bytes, bytes < 1e9 ? 0 : 1, Locale.DataSizeSIFormat)
    }

    implicitHeight: content.implicitHeight + 16
    color: themeObj ? (themeObj.colors.lighter_background || themeObj.colors.selection) : "#222"
    Accessible.role: Accessible.AlertMessage
    Accessible.name: message
    // A button that goes with the notice must not keep the keyboard.
    Component.onDestruction: if (controlFocused) focusReleased()

    component NoticeButton: AbstractButton {
        id: button
        focusPolicy: Qt.TabFocus
        implicitHeight: 32
        implicitWidth: buttonLabel.implicitWidth + 24
        Accessible.role: Accessible.Button
        Accessible.name: text
        Keys.onReturnPressed: event => { if (!event.isAutoRepeat) clicked() }
        Keys.onEnterPressed: event => { if (!event.isAutoRepeat) clicked() }
        background: Rectangle {
            radius: Math.min(6, root.themeObj ? root.themeObj.radius : 6)
            color: button.down || button.hovered ? (root.themeObj ? root.themeObj.colors.selection : "#333") : "transparent"
            border.width: 1
            border.color: !root.themeObj ? "#333" : button.activeFocus ? root.themeObj.accent : (root.themeObj.colors.muted || root.fg)
        }
        contentItem: Label {
            id: buttonLabel
            text: button.text
            textFormat: Text.PlainText
            font.pixelSize: 13
            color: root.fg
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
    }

    GridLayout {
        id: content
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
        anchors.leftMargin: 16
        anchors.rightMargin: 16
        columns: root.width < 760 ? 1 : 2
        columnSpacing: 12
        rowSpacing: 8

        Label {
            objectName: "indexNoticeText"
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            textFormat: Text.PlainText
            font.pixelSize: 13
            color: root.fg
            text: root.message
        }
        RowLayout {
            Layout.alignment: Qt.AlignRight
            spacing: 8

            NoticeButton {
                id: stopButton
                objectName: "indexNoticeStop"
                text: qsTr("Stop")
                onClicked: root.auto.stop()
            }
            NoticeButton {
                id: preferencesButton
                objectName: "indexNoticePreferences"
                text: qsTr("Preferences…")
                onClicked: root.preferencesRequested()
            }
            NoticeButton {
                id: dismissButton
                objectName: "indexNoticeDismiss"
                text: qsTr("Dismiss")
                onClicked: root.auto.dismissIntroduction()
            }
        }
    }
}

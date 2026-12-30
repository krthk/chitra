// A paragraph of a dialog. Names from the library or another app stay plain text.

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Label {
    Layout.fillWidth: true
    Layout.minimumHeight: implicitHeight // the pictures or the list beside it give way, not the text
    wrapMode: Text.Wrap
    font.pixelSize: 13
    textFormat: Text.PlainText
}

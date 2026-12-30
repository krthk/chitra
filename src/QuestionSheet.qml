// The paragraphs and the two buttons of a dialog that asks before something is removed.

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts

ColumnLayout {
    id: root

    default property alias paragraphs: lines.data
    property alias confirmButton: confirm
    property alias cancelButton: cancel
    property string announcement: ""

    signal confirmed()
    signal cancelled()

    // Cancel has the focus, so Return never removes anything by itself.
    function focusDefault() {
        cancel.forceActiveFocus(Qt.TabFocusReason)
        cancel.Accessible.announce(root.announcement, Accessible.Assertive)
    }

    spacing: 12

    ColumnLayout {
        id: lines
        spacing: 12
    }

    SheetButtonRow {
        SecondaryButton {
            id: confirm
            onClicked: root.confirmed()
            onDoubleClicked: {} // it can come up under a double click on what asked
        }

        PrimaryButton {
            id: cancel
            text: qsTr("Cancel")
            onClicked: root.cancelled()
        }
    }
}

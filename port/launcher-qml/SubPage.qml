import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// the frame of a page that opens from Tweak: a title with a way back, its content, and one line that says how it goes
Item {
    id: sub
    property string title
    property string hint: ""
    property alias message: note.text
    default property alias content: body.data
    signal back()
    ColumnLayout {
        anchors.fill: parent
        spacing: 0
        Item {
            id: head
            Layout.fillWidth: true
            implicitHeight: 44
            activeFocusOnTab: true
            readonly property bool deckBack: true
            readonly property Item ringItem: mark      // the controller's ring goes round the words, not the whole line
            function press() { sub.back() }
            Keys.onReturnPressed: sub.back()
            Accessible.role: Accessible.Button; Accessible.name: "Back"
            Rectangle { id: mark; width: row.implicitWidth + 20; height: 36; x: -10; anchors.verticalCenter: parent.verticalCenter; radius: 8; color: mouse.containsMouse ? Theme.raised : "transparent"
                        border.color: head.activeFocus ? Theme.accent : "transparent" }
            Row { id: row; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                  Text { text: "‹"; color: Theme.dim; font.pixelSize: 22; anchors.verticalCenter: parent.verticalCenter }
                  Text { text: sub.title; color: Theme.text; font.pixelSize: 16; font.weight: Font.Medium; anchors.verticalCenter: parent.verticalCenter } }
            MouseArea { id: mouse; width: row.implicitWidth + 10; height: parent.height; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: sub.back() }
        }
        Text { visible: sub.hint !== ""; Layout.fillWidth: true; Layout.bottomMargin: 10; text: sub.hint; color: Theme.dim; font.pixelSize: 12; wrapMode: Text.Wrap; lineHeight: 1.2 }
        ColumnLayout { id: body; Layout.fillWidth: true; Layout.fillHeight: true; spacing: 0 }
        Text { id: note; visible: text !== ""; Layout.fillWidth: true; topPadding: 10; color: Theme.accent; font.pixelSize: 12; wrapMode: Text.Wrap; lineHeight: 1.2 }
    }
}

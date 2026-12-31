import QtQuick
import QtQuick.Layouts

// a line of a list: words on the left, whatever belongs to it on the right
Item {
    id: lr
    property string title
    property string detail: ""
    property bool on: false
    default property alias content: right.data
    Layout.fillWidth: true
    implicitHeight: 44
    Column {
        anchors.left: parent.left; anchors.right: right.left; anchors.rightMargin: 12; anchors.verticalCenter: parent.verticalCenter
        spacing: 1
        Text { text: lr.title; color: lr.on ? Theme.accent : Theme.text; font.pixelSize: 13; width: parent.width; elide: Text.ElideRight }
        Text { visible: lr.detail !== ""; text: lr.detail; color: Theme.dim; font.pixelSize: 11; width: parent.width; elide: Text.ElideRight }
    }
    Row { id: right; anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 8 }
    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: Theme.line }
}

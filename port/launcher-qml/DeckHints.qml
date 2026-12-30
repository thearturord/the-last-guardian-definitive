import QtQuick

// the line at the bottom of the Deck's window: what each button does at this moment. A finger on one does the same
Rectangle {
    id: bar
    property var hints: []          // [[button, what it does, the action a touch sends]]
    signal pressed(string action)
    implicitHeight: 56
    color: Theme.bg
    Rectangle { width: parent.width; height: 1; color: Theme.line }
    Row {
        x: 36; height: parent.height; spacing: 34
        Repeater {
            model: bar.hints
            delegate: Item {
                id: hint
                required property var modelData
                width: row.implicitWidth; height: bar.height
                Row {
                    id: row
                    anchors.verticalCenter: parent.verticalCenter; spacing: 10
                    DeckKey { key: hint.modelData[0]; anchors.verticalCenter: parent.verticalCenter }
                    Text { text: hint.modelData[1]; color: Theme.dim; font.pixelSize: 17; anchors.verticalCenter: parent.verticalCenter }
                }
                MouseArea { anchors.fill: parent; enabled: hint.modelData[2] !== ""; onClicked: bar.pressed(hint.modelData[2]) }
            }
        }
    }
}

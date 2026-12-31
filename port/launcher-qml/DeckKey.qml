import QtQuick

// a button of the Steam Deck as it looks on the device: a round letter, a shoulder key, or the menu key
Rectangle {
    id: k
    property string key: "A"
    property bool dark: false        // on the light Play button
    readonly property bool round: key.length === 1
    implicitWidth: round ? 28 : Math.max(40, t.implicitWidth + 16)
    implicitHeight: 28
    radius: round ? 14 : 7
    color: dark ? Theme.bg : "transparent"
    border.color: dark ? Theme.bg : Theme.dim; border.width: 1.5
    Text { id: t; anchors.centerIn: parent; text: k.key; color: k.dark ? Theme.accent : Theme.text; font.pixelSize: 15; font.weight: Font.DemiBold }
}

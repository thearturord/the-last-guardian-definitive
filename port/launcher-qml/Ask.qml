import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// asked before something is lost
Popup {
    id: ask
    property string question
    property string detail
    property string yes: "Yes"
    property var action: null
    function put(q, d, y, a) { question = q; detail = d; yes = y; action = a; open() }
    modal: true
    anchors.centerIn: Overlay.overlay
    width: 440
    scale: launcher.deck ? 1.35 : 1
    padding: 24
    background: Rectangle { radius: 12; color: Theme.panel; border.color: Theme.line }
    Overlay.modal: Rectangle { color: "#99000000" }
    ColumnLayout {
        anchors.fill: parent
        spacing: 12
        Text { Layout.fillWidth: true; wrapMode: Text.Wrap; text: ask.question; color: Theme.text; font.pixelSize: 16; font.weight: Font.Medium }
        Text { Layout.fillWidth: true; wrapMode: Text.Wrap; text: ask.detail; color: Theme.dim; font.pixelSize: 12; lineHeight: 1.2 }
        RowLayout { Layout.topMargin: 6; Item { Layout.fillWidth: true } Ghost { text: "Cancel"; onClicked: ask.close() } Ghost { text: ask.yes; onClicked: { ask.close(); if (ask.action) ask.action() } } }
    }
}

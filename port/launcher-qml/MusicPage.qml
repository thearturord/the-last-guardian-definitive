import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

SubPage {
    id: page
    title: "Soundtrack"
    hint: tools.music.count > 0 ? tools.music.count + " pieces, " + tools.music.minutes + " minutes, read from your own game." : ""
    message: tools.message
    property var list: []
    readonly property var now: tools.music
    Component.onCompleted: { tools.readMusic(); list = tools.tracks() }
    Connections { target: tools; function onListsChanged() { page.list = tools.tracks() } }
    ListView {
        id: view
        Layout.fillWidth: true; Layout.fillHeight: true
        clip: true; model: page.list; boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
        delegate: Rectangle {
            id: piece
            required property var modelData
            readonly property bool head: modelData.index < 0
            width: view.width - 14; height: head ? 38 : 32; radius: 6
            activeFocusOnTab: !head
            function press() { tools.playTrack(modelData.index) }
            color: head ? "transparent" : page.now.track === modelData.index ? Theme.raised : pieceMouse.containsMouse ? "#1f1f22" : "transparent"
            Text { visible: piece.head; x: 10; anchors.bottom: parent.bottom; anchors.bottomMargin: 6; text: piece.modelData.head; color: Theme.dim; font.pixelSize: 12 }
            Text { x: 10; anchors.verticalCenter: parent.verticalCenter; text: piece.modelData.name; color: page.now.track === piece.modelData.index ? Theme.accent : Theme.text; font.pixelSize: 13; width: parent.width - 80; elide: Text.ElideRight }
            Text { anchors.right: parent.right; anchors.rightMargin: 10; anchors.verticalCenter: parent.verticalCenter; text: piece.modelData.length; color: Theme.dim; font.pixelSize: 12 }
            MouseArea { id: pieceMouse; anchors.fill: parent; enabled: !piece.head; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: tools.playTrack(piece.modelData.index) }
        }
    }
    RowLayout {
        Layout.fillWidth: true; Layout.topMargin: 12; spacing: 10
        Ghost { text: page.now.track < 0 ? "Play" : page.now.paused ? "Go on" : "Pause"; onClicked: page.now.track < 0 ? tools.playTrack(0) : tools.pauseMusic() }
        Ghost { text: "Next"; enabled: page.now.track >= 0; onClicked: tools.playTrack(page.now.track + 1) }
        Slider {
            id: at
            Layout.fillWidth: true; enabled: page.now.track >= 0; from: 0; to: page.now.length
            Binding on value { when: !at.pressed; value: page.now.at }
            onPressedChanged: if (!pressed) tools.seekMusic(value)
            onMoved: if (!pressed) tools.seekMusic(value)      // a key or the controller
            background: Rectangle { x: at.leftPadding; y: at.height / 2 - 2; width: at.availableWidth; height: 4; radius: 2; color: Theme.line; Rectangle { width: at.visualPosition * parent.width; height: 4; radius: 2; color: Theme.accent } }
            handle: Rectangle { x: at.leftPadding + at.visualPosition * (at.availableWidth - width); y: at.height / 2 - 7; width: 14; height: 14; radius: 7; color: Theme.text }
        }
        Text { text: page.now.track >= 0 ? page.now.clock : ""; color: Theme.dim; font.pixelSize: 12 }
    }
    RowLayout {
        Layout.fillWidth: true; Layout.topMargin: 6; spacing: 10
        Text { text: "Volume"; color: Theme.dim; font.pixelSize: 12 }
        Slider {
            id: vol
            Layout.preferredWidth: 160; from: 0; to: 100; value: page.now.volume; onPressedChanged: if (!pressed) tools.setVolume(value); onMoved: if (!pressed) tools.setVolume(value)
            background: Rectangle { x: vol.leftPadding; y: vol.height / 2 - 2; width: vol.availableWidth; height: 4; radius: 2; color: Theme.line; Rectangle { width: vol.visualPosition * parent.width; height: 4; radius: 2; color: Theme.accent } }
            handle: Rectangle { x: vol.leftPadding + vol.visualPosition * (vol.availableWidth - width); y: vol.height / 2 - 7; width: 14; height: 14; radius: 7; color: Theme.text }
        }
        Item { Layout.fillWidth: true }
        Ghost { text: page.now.speakers === "stereo" ? "Speakers: stereo" : "Speakers: 5.1"; onClicked: tools.setSpeakers(page.now.speakers === "stereo" ? "surround" : "stereo") }
    }
}

import QtQuick
import QtQuick.Layouts

// the five presets side by side, under the picture of the start screen
Rectangle {
    id: bar
    property int rev: launcher.revision
    property var presets: rev >= 0 ? launcher.presets() : []
    property string current: rev >= 0 ? launcher.preset() : ""
    color: Theme.panel
    readonly property bool narrow: width < 640     // the smallest window: a third line, so no description is cut off
    implicitHeight: narrow ? 142 : 128
    clip: true
    visible: Layout.preferredHeight > 0     // gone on Tweak and on the pages (not "height": a hidden item gets none from the layout)
    Rectangle { width: parent.width; height: 1; color: Theme.line }
    RowLayout {
        x: 20; y: 18; width: parent.width - 40; height: parent.implicitHeight - 36
        spacing: 8
        Repeater {
            model: bar.presets
            delegate: Rectangle {
                id: card
                required property var modelData
                readonly property bool on: bar.current === modelData.id
                objectName: "preset_" + modelData.id
                Layout.fillWidth: true; Layout.preferredWidth: 1; Layout.fillHeight: true
                radius: 9
                color: on ? Theme.raised : cardMouse.containsMouse ? "#1f1f22" : Theme.bg
                border.color: on || activeFocus ? Theme.accent : Theme.line
                activeFocusOnTab: true
                Behavior on color { ColorAnimation { duration: 120 } }
                Keys.onReturnPressed: launcher.pickPreset(modelData.id)
                Keys.onSpacePressed: launcher.pickPreset(modelData.id)
                Accessible.role: Accessible.RadioButton; Accessible.name: modelData.name; Accessible.checked: on
                Column {
                    x: 11; y: 11; width: parent.width - 20
                    spacing: 3
                    Text { width: parent.width; text: card.modelData.name; color: card.on ? Theme.accent : Theme.text; font.pixelSize: 13; font.weight: Font.Medium; wrapMode: Text.Wrap }
                    Text { width: parent.width; text: card.modelData.what; color: Theme.dim; font.pixelSize: 11; wrapMode: Text.Wrap; maximumLineCount: bar.narrow ? 3 : 2; elide: Text.ElideRight }
                }
                Text { visible: card.modelData.best; x: 11; anchors.bottom: parent.bottom; anchors.bottomMargin: 8; text: "Best for your PC"; color: Theme.free; font.pixelSize: 11 }
                MouseArea { id: cardMouse; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: { launcher.pickPreset(card.modelData.id); card.forceActiveFocus() } }
            }
        }
    }
}

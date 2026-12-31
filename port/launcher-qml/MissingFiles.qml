import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// which files are missing, what they are for, where they belong and how to get them (needs.py missing_parts)
Popup {
    id: win_
    property var parts: { launcher.revision; return visible ? launcher.missingFiles() : [] }
    objectName: "missingFiles"
    modal: true
    anchors.centerIn: Overlay.overlay
    width: 560
    scale: launcher.deck ? 1.3 : 1
    padding: 24
    background: Rectangle { radius: 12; color: Theme.panel; border.color: Theme.line }
    Overlay.modal: Rectangle { color: "#99000000" }
    ColumnLayout {
        anchors.fill: parent
        spacing: 12
        Text { Layout.fillWidth: true; wrapMode: Text.Wrap; color: Theme.text; font.pixelSize: 17; font.weight: Font.Medium
               text: win_.parts.length === 0 ? "Nothing is missing any more" : "Some files are missing" }
        Text { Layout.fillWidth: true; wrapMode: Text.Wrap; color: Theme.dim; font.pixelSize: 12; lineHeight: 1.2
               text: win_.parts.length === 0 ? "All choices can be used now."
                     : "The game runs without them, only these choices stay grey. All of them come with the full download: unpack it again into the same folder. Your saves and settings stay. "
                       + "If a file goes missing again, look whether your virus scanner took it away." }
        Flickable {
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(list.implicitHeight, 300)
            contentHeight: list.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            clip: true
            ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
            ColumnLayout {
                id: list
                width: parent.width - 12
                spacing: 0
                Repeater {
                    model: win_.parts
                    delegate: Item {
                        id: part
                        required property var modelData
                        Layout.fillWidth: true
                        implicitHeight: words.implicitHeight + 20
                        Rectangle { width: parent.width; height: 1; color: Theme.line }
                        Column {
                            id: words
                            y: 10; spacing: 3
                            anchors.left: parent.left; anchors.right: open.visible ? open.left : parent.right; anchors.rightMargin: 12
                            Text { width: parent.width; wrapMode: Text.Wrap; text: part.modelData.name; color: Theme.accent; font.pixelSize: 13; font.weight: Font.Medium }
                            Text { width: parent.width; wrapMode: Text.Wrap; text: part.modelData.what; color: Theme.dim; font.pixelSize: 11 }
                            Text { width: parent.width; wrapMode: Text.Wrap; text: "Missing: " + part.modelData.files.join(", "); color: Theme.text; font.pixelSize: 12 }
                            Text { width: parent.width; wrapMode: Text.WrapAnywhere; text: "Belongs in: " + part.modelData.place; color: Theme.dim; font.pixelSize: 11 }
                            Text { visible: part.modelData.build !== ""; width: parent.width; wrapMode: Text.Wrap; text: "You build the port yourself: run " + part.modelData.build; color: Theme.dim; font.pixelSize: 11 }
                        }
                        Ghost { id: open; visible: !launcher.gameMode; anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: "Open folder"; onClicked: launcher.openPlace(part.modelData.place) }
                    }
                }
            }
        }
        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: 4
            spacing: 8
            Ghost { visible: !launcher.gameMode && win_.parts.length > 0; text: "Download page"; onClicked: launcher.openDownloads() }
            Item { Layout.fillWidth: true }
            Ghost { objectName: "checkFiles"; visible: win_.parts.length > 0; text: "Check again"; onClicked: launcher.checkFiles() }
            Ghost { text: "Close"; onClicked: win_.close() }
        }
    }
}

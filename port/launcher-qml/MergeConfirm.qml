import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// asked before anything moves: the merge changes the player's folders
Popup {
    id: mergeConfirm
    readonly property var offer: launcher.mergeOffer
    modal: true
    anchors.centerIn: Overlay.overlay
    width: 520
    scale: launcher.deck ? 1.35 : 1
    padding: 24
    background: Rectangle { radius: 12; color: Theme.panel; border.color: Theme.line }
    Overlay.modal: Rectangle { color: "#99000000" }
    ColumnLayout {
        anchors.fill: parent
        spacing: 14
        Text { text: "Merge update 01.03 into the game?"; color: Theme.text; font.pixelSize: 17; font.weight: Font.Medium }
        Text {
            Layout.fillWidth: true; wrapMode: Text.Wrap; color: Theme.dim; font.pixelSize: 12; lineHeight: 1.2
            text: !mergeConfirm.offer.found ? "" :
                  "The update's " + mergeConfirm.offer.files + " files (" + mergeConfirm.offer.size + ") "
                  + (mergeConfirm.offer.sameDrive ? "move" : "are copied") + " from\n" + mergeConfirm.offer.update
                  + "\ninto\n" + mergeConfirm.offer.base + "\n\n"
                  + "The game files they replace (the old eboot.bin and system files) are kept in\n" + mergeConfirm.offer.backup
                  + "\n\nThe emptied update folder is removed. The game folder is then a merged dump, as the port needs."
        }
        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: 6
            spacing: 10
            Item { Layout.fillWidth: true }
            Ghost { text: "Cancel"; onClicked: mergeConfirm.close() }
            Button {
                id: mergeGo
                text: "Merge"
                implicitHeight: 32; implicitWidth: 96
                contentItem: Text { text: mergeGo.text; color: Theme.bg; font.pixelSize: 12; font.weight: Font.Medium
                                    horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                background: Rectangle { radius: 8; color: mergeGo.hovered ? Qt.lighter(Theme.accent, 1.07) : Theme.accent }
                onClicked: { mergeConfirm.close(); launcher.mergeUpdate() }
            }
        }
    }
}

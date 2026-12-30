import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// what is wrong with the game folder, with the fix (game_check.py); errors keep Play off
Rectangle {
    id: box
    signal merge()
    signal chooseUpdate()
    signal chooseFolder()
    Layout.fillWidth: true
    Layout.topMargin: 12
    visible: launcher.problems.length > 0
    implicitHeight: problemList.implicitHeight + 24
    radius: 8
    color: Theme.raised
    border.color: launcher.hasErrors ? "#7a4a40" : "#6b5a36"
    ColumnLayout {
        id: problemList
        anchors.fill: parent
        anchors.margins: 12
        spacing: 10
        Repeater {
            model: launcher.problems.slice(0, 3)
            delegate: RowLayout {
                required property var modelData
                Layout.fillWidth: true
                spacing: 10
                Rectangle {
                    Layout.alignment: Qt.AlignTop
                    Layout.topMargin: 5
                    width: 7; height: 7; radius: 4
                    color: modelData.level === "error" ? "#e0866f" : "#d9b36a"
                }
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 3
                    Text { text: modelData.title; color: Theme.text; font.pixelSize: 13; font.weight: Font.Medium
                           Layout.fillWidth: true; wrapMode: Text.Wrap }
                    Text { text: modelData.fix; color: Theme.dim; font.pixelSize: 11; lineHeight: 1.15
                           Layout.fillWidth: true; wrapMode: Text.Wrap }
                }
            }
        }
        Text {
            visible: launcher.problems.length > 3
            text: "+ " + (launcher.problems.length - 3) + " more"
            color: Theme.faint; font.pixelSize: 11
        }
        // the update in its own folder: merge it into the game (game_merge.py), or point at the missing half
        ColumnLayout {
            readonly property var offer: launcher.mergeOffer
            visible: offer.found !== undefined
            Layout.fillWidth: true
            spacing: 8
            Text {
                visible: parent.offer.found === true
                Layout.fillWidth: true; wrapMode: Text.Wrap
                color: Theme.dim; font.pixelSize: 11
                text: !parent.offer.found ? "" :
                      "Update found: " + parent.offer.update + " (" + parent.offer.files + " files, " + parent.offer.size + "). "
                      + (!parent.offer.enough ? "There is not enough free space on the game drive to copy it."
                         : parent.offer.sameDrive ? "Merging moves it into the game folder: it takes a moment."
                         : "It is on another drive: merging copies it into the game folder.")
            }
            Ghost {
                visible: parent.offer.found === true && parent.offer.enough === true
                text: "Merge the update"
                enabled: !launcher.busy
                onClicked: box.merge()
            }
            Ghost {
                visible: parent.offer.found === false && parent.offer.need === "update"
                text: "Choose the update folder…"
                onClicked: box.chooseUpdate()
            }
            Ghost {
                visible: parent.offer.found === false && parent.offer.need === "base"
                text: "Choose the game folder…"
                onClicked: box.chooseFolder()
            }
        }
    }
}

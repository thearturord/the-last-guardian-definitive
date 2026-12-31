import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

import QtQuick.Dialogs

SubPage {
    id: page
    title: "Your own presets"
    hint: "Saves how the picture is set now. Your presets are in the game menu too."
    message: tools.message
    property int tick: 0
    Connections { target: tools; function onListsChanged() { page.tick++ } }
    FileDialog { id: saveFile; title: "Save as a file to share"; fileMode: FileDialog.SaveFile; nameFilters: ["Preset (*.tlg-preset.json)"]; defaultSuffix: "tlg-preset.json"; onAccepted: tools.exportPreset(selectedFile) }
    FileDialog { id: openFile; title: "A preset file"; nameFilters: ["Preset (*.tlg-preset.json *.json)"]; onAccepted: tools.importPreset(selectedFile) }
    Ask { id: ask }
    RowLayout {
        Layout.fillWidth: true
        spacing: 8
        visible: !launcher.deck
        Field { id: name; Layout.fillWidth: true; placeholderText: "Name of the new preset"; onAccepted: save.clicked() }
        Ghost { id: save; text: "Save"; onClicked: { tools.savePreset(name.text); name.text = "" } }
    }
    Ghost { visible: launcher.deck; text: "Save how it is now"; onClicked: tools.savePresetNow() }      // the date and time are its name
    Flickable {
        Layout.fillWidth: true; Layout.fillHeight: true; Layout.topMargin: 10; contentHeight: list.implicitHeight; clip: true; boundsBehavior: Flickable.StopAtBounds
        ColumnLayout {
            id: list
            width: parent.width; spacing: 0
            Repeater {
                model: page.tick >= 0 ? tools.ownPresets() : []
                delegate: ListRow { id: one; required property string modelData; title: modelData
                    Ghost { text: "Use"; onClicked: tools.loadPreset(one.modelData) }
                    Ghost { text: "Delete"; onClicked: ask.put("Delete “" + one.modelData + "”?", "The preset is gone for good. Your settings stay as they are.", "Delete", () => tools.deletePreset(one.modelData)) } }
            }
            Text { visible: page.tick >= 0 && tools.ownPresets().length === 0; text: "None saved yet."; color: Theme.dim; font.pixelSize: 12; topPadding: 12 }
        }
    }
    Text { visible: launcher.gameMode; Layout.topMargin: 10; text: "Sharing a preset as a file, or loading one, needs Desktop Mode."; color: Theme.dim; font.pixelSize: 12 }
    RowLayout { visible: !launcher.gameMode; Layout.topMargin: 10; spacing: 8; Ghost { text: "Share as a file…"; onClicked: saveFile.open() } Ghost { text: "Load a file…"; onClicked: openFile.open() } }
}

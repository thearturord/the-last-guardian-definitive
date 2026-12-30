import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

import QtQuick.Dialogs

SubPage {
    id: page
    title: "Help"
    message: tools.message
    property int tick: 0
    Connections { target: tools; function onListsChanged() { page.tick++ } }
    Ask { id: ask }
    FileDialog { id: zar; title: "Pack the game into"; fileMode: FileDialog.SaveFile; nameFilters: ["One file (*.zar)"]; defaultSuffix: "zar"; onAccepted: tools.packGame(selectedFile) }
    ListRow { implicitHeight: 56; title: "Report a problem"; detail: launcher.gameMode ? "Needs Desktop Mode: it opens your browser." : "Opens the form on GitHub, filled in. Your name is taken out, and nothing is sent by itself."
              Ghost { visible: !launcher.gameMode; text: "Report…"; enabled: !tools.working; onClicked: tools.reportProblem() } }
    ListRow { implicitHeight: 56; title: "Check the game files"; detail: launcher.gameMode ? "Compares your game with the ones we tested. Read the result in Desktop Mode." : "Compares your game with the ones we tested."; Ghost { text: "Check"; enabled: !tools.working; onClicked: tools.checkDisc() } }
    ListRow { implicitHeight: 56; title: "Graphics cache"; detail: page.tick >= 0 && tools.cacheSize() !== "" ? tools.cacheSize() + ". Clear it when the picture is broken after an update." : "Empty."
              Ghost { text: "Clear…"; enabled: !tools.working && !launcher.busy; onClicked: ask.put("Clear the graphics cache?", "The next start takes longer, and new places may stutter at first.", "Clear", () => tools.clearCache()) } }
    ListRow { implicitHeight: 56; title: "Pack the game into one file"; detail: launcher.gameMode ? "Needs Desktop Mode: you choose where the file goes." : "A .zar file is smaller and works the same. Your folder stays."
              Ghost { visible: !launcher.gameMode; text: "Pack…"; enabled: !tools.working && page.tick >= 0 && tools.canPack(); onClicked: zar.open() } }
    ListRow { implicitHeight: 56; title: "Logs"; detail: launcher.gameMode ? "What the game wrote down. Open it in Desktop Mode." : "What the game wrote down."
              Ghost { visible: !launcher.gameMode; text: "Last log"; onClicked: launcher.openLastLog() } Ghost { visible: !launcher.gameMode; text: "Folder"; onClicked: launcher.openLogs() } }
    Item { Layout.fillHeight: true }
}

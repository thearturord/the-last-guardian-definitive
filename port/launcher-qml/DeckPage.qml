import QtQuick

// a page of the PC window (buttons, presets, saves, soundtrack, trophies, help, benchmark), made larger for the Deck's screen
Item {
    id: deckPage
    property string sub: ""
    readonly property Item area: scaled
    signal back()
    readonly property real times: 1.35      // the pages' smallest letters are 10 px: 13.5 on the Deck

    Rectangle { anchors.fill: parent; color: Theme.panel }
    Item {
        id: scaled
        width: deckPage.width / deckPage.times; height: deckPage.height / deckPage.times
        scale: deckPage.times
        transformOrigin: Item.TopLeft
        Loader {
            id: loader
            objectName: "deckLoader"
            x: 60; y: 14; width: parent.width - 120; height: parent.height - 28
            active: deckPage.visible && deckPage.sub !== ""
            // the same files as in Main.qml
            source: active ? ({ buttons: "ButtonsPage.qml", presets: "PresetsPage.qml", saves: "SavesPage.qml", music: "MusicPage.qml", trophies: "TrophiesPage.qml",
                                help: "HelpPage.qml", benchmark: "BenchmarkPage.qml" })[deckPage.sub] || "" : ""
            Connections { target: loader.item; ignoreUnknownSignals: true; function onBack() { deckPage.back() } }
        }
    }
}

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

SubPage {
    id: page
    title: "Trophies"
    hint: "The names of the trophies are locked in the game's files. With the PS4 trophy key (32 letters and digits) the game shows them; without it they are numbered. We do not include the key."
    message: tools.message
    property int tick: 0
    Connections { target: tools; function onListsChanged() { page.tick++ } }
    Text { visible: launcher.gameMode; Layout.fillWidth: true; wrapMode: Text.Wrap; color: Theme.dim; font.pixelSize: 12
           text: (page.tick >= 0 && tools.hasTrophyKey() ? "A key is saved. " : "") + "Typing a key needs a keyboard: open this launcher in Desktop Mode for it." }
    RowLayout {
        visible: !launcher.gameMode
        Layout.fillWidth: true; spacing: 8
        Field { id: key; Layout.fillWidth: true; echoMode: TextInput.Password; placeholderText: page.tick >= 0 && tools.hasTrophyKey() ? "A key is saved. Type another to change it" : "Trophy key"; onAccepted: use.clicked() }
        Ghost { id: use; text: "Check and save"; onClicked: { tools.saveTrophyKey(key.text); key.text = "" } }
    }
    ListRow { Layout.topMargin: 8; title: "Pop-up and sound"; detail: "When you get a trophy."; Toggle { key: "trophy_popup"; width: 48 } }
    Item { Layout.fillHeight: true }
}

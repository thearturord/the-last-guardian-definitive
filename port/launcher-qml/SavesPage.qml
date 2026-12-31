import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

SubPage {
    id: page
    title: "Saves"
    hint: "Your saves are also backed up by themselves before each start of the game."
    message: tools.message
    property int tick: 0
    Connections { target: tools; function onListsChanged() { page.tick++ } }
    Ask { id: ask }
    RowLayout { spacing: 8; Ghost { text: "Back up now"; enabled: !tools.working; onClicked: tools.backup() } Ghost { visible: !launcher.gameMode; text: "Saves folder"; onClicked: tools.openSaves() } }
    Flickable {
        Layout.fillWidth: true; Layout.fillHeight: true; Layout.topMargin: 10; contentHeight: list.implicitHeight; clip: true; boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
        ColumnLayout {
            id: list
            width: parent.width - 14; spacing: 0
            Repeater {
                model: page.tick >= 0 ? tools.backups() : []
                delegate: ListRow { id: one; required property var modelData; title: modelData.when; detail: modelData.size
                    Ghost { text: "Put back…"; enabled: !tools.working && !launcher.busy
                            onClicked: ask.put("Put this backup back?", "Your saves of now are replaced by the ones of " + one.modelData.when + ". They are backed up first, so you can go back.", "Put back", () => tools.restore(one.modelData.name)) } }
            }
            Text { visible: page.tick >= 0 && tools.backups().length === 0; text: "No backups yet."; color: Theme.dim; font.pixelSize: 12; topPadding: 12 }
        }
    }
}

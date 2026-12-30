import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

SubPage {
    id: page
    title: "Benchmark"
    hint: "The game visits scenes by itself, stands still in each and measures. Your saves are put aside and back. The result is one .zip you can compare or send."
    property bool all: false
    readonly property var now: tools.bench
    property string words: all ? "all" : points.text
    RowLayout {
        spacing: 8
        Ghost { text: page.all ? "Scenes: all of them" : "Scenes: this list"; enabled: !page.now.running; onClicked: page.all = !page.all }
        Text { text: "Seconds in each"; color: Theme.dim; font.pixelSize: 12 }
        Field { id: seconds; implicitWidth: 60; text: "40"; validator: IntValidator { bottom: 5; top: 600 }
                readOnly: launcher.gameMode
                function adjust(d) { text = String(Math.max(5, Math.min(600, (parseInt(text) || 40) + 5 * d))) } }      // the controller: no typing
        Text { text: tools.benchEstimate(page.words, parseInt(seconds.text) || 40); color: Theme.dim; font.pixelSize: 12 }
    }
    ScrollView {
        Layout.fillWidth: true; Layout.fillHeight: true; Layout.topMargin: 10; visible: !page.all
        TextArea { id: points; text: tools.benchPoints(); color: Theme.text; font.pixelSize: 12; font.family: "monospace"; readOnly: page.now.running || launcher.gameMode
                   readonly property bool deckSkip: launcher.deck      // nothing to type there with a controller
                   background: Rectangle { radius: 8; color: Theme.bg; border.color: Theme.line } }
    }
    Item { visible: page.all; Layout.fillHeight: true }
    Rectangle { visible: page.now.running; Layout.fillWidth: true; Layout.topMargin: 12; implicitHeight: 4; radius: 2; color: Theme.line; Rectangle { width: parent.width * page.now.at; height: 4; radius: 2; color: Theme.accent } }
    Text { visible: page.now.text !== ""; text: page.now.text; color: Theme.accent; font.pixelSize: 12; topPadding: 8 }
    RowLayout { Layout.topMargin: 12; spacing: 8
        Ghost { text: page.now.running ? "Stop" : "Start"; onClicked: page.now.running ? tools.stopBench() : tools.startBench(page.words, parseInt(seconds.text) || 40) }
        Ghost { visible: !launcher.gameMode; text: "Results folder"; onClicked: tools.openBench() } }
}

import QtQuick
import QtQuick.Layouts

// the Deck's start screen: Play (with the focus, so A starts at once), the five presets, the three settings worth having at hand
Item {
    id: page
    signal merge()
    signal chooseUpdate()
    signal chooseFolder()
    property string at: "play"           // what has the focus: play, problem, preset_<id>, q:<key>
    property int rev: launcher.revision
    readonly property var presets: rev >= 0 ? launcher.presets() : []
    readonly property string current: rev >= 0 ? launcher.preset() : ""
    readonly property var changes: rev >= 0 ? launcher.changedRows() : []
    readonly property var quick: [["display", "frame_rate"], ["display", "upscaler"], ["interface", "game_language"]]
    readonly property bool noFolder: rev >= 0 && String(launcher.value("game_dir")) === ""
    readonly property var problem: launcher.problems.length > 0 ? launcher.problems[0] : null
    readonly property var offer: launcher.mergeOffer
    // what can be done about the game folder here: '' when nothing can (Game Mode has no file chooser)
    readonly property string remedy: offer.found === true ? (offer.enough ? "merge" : "") : launcher.gameMode ? ""
                                     : offer.found === false ? (offer.need === "update" ? "update" : "folder") : noFolder || launcher.hasErrors ? "folder" : ""
    readonly property bool troubled: noFolder || problem !== null
    onTroubledChanged: if (!troubled && at === "problem") at = "play"

    function quickRow(key) { const found = quick.find(q => q[1] === key); return launcher.rows(found[0]).find(x => x.key === key) }
    // up and down go through these, left and right within a row of them
    readonly property var order: (troubled ? [["problem"]] : []).concat([["play"], presets.map(p => "preset_" + p.id)], quick.map(q => ["q:" + q[1]]))
    function move(d) {
        const i = order.findIndex(row => row.indexOf(at) >= 0), next = order[Math.max(0, Math.min(order.length - 1, i + d))]
        if (next.indexOf(at) >= 0) return
        at = next.indexOf("preset_" + current) >= 0 ? "preset_" + current : next[0]
    }
    function side(d) {
        if (at.startsWith("q:")) { win.step(quickRow(at.slice(2)), d, false); return }
        const row = order.find(r => r.indexOf(at) >= 0)
        at = row[Math.max(0, Math.min(row.length - 1, row.indexOf(at) + d))]
    }
    function solve() {
        if (launcher.busy) return
        if (remedy === "merge") page.merge()
        else if (remedy === "update") page.chooseUpdate()
        else if (remedy === "folder") page.chooseFolder()
    }
    function act(name) {
        if (name === "up") move(-1)
        else if (name === "down") move(1)
        else if (name === "left") side(-1)
        else if (name === "right") side(1)
        else if (name === "y") win.level = 1
        else if (name === "x") win.openSub("help")
        else if (name === "b") win.close()
        else if (name === "a") {
            if (at === "play") launcher.play()
            else if (at === "problem") solve()
            else if (at.startsWith("preset_")) launcher.pickPreset(at.slice(7))
            else win.step(quickRow(at.slice(2)), 1, true)
        }
    }
    readonly property var hints: {
        const out = []
        const a = at === "play" ? "Play" : at === "problem" ? (remedy === "merge" ? "Merge" : "Choose") : at.startsWith("preset_") ? "Choose" : "Change"
        if (at !== "problem" || remedy !== "") out.push(["A", a, "a"])
        if (at.startsWith("q:")) out.push(["◂ ▸", "Change", ""])
        out.push(["Y", "Tweak settings", "y"], ["X", "Help", "x"], ["B", "Close", "b"])
        return at === "play" ? out : out.concat([["☰", "Play", "menu"]])
    }

    Item {
        width: parent.width; height: 448; clip: true
        Art { width: parent.width; height: parent.height + 14 }
        // what is wrong with the game folder, and what can be done here
        Rectangle {
            objectName: "deckProblem"
            visible: page.troubled
            anchors.right: parent.right; anchors.rightMargin: 36; y: 24
            width: 520; height: words.implicitHeight + 32; radius: 12
            color: Theme.raised
            border.color: page.at === "problem" ? Theme.accent : Theme.line; border.width: page.at === "problem" ? 3 : 1
            Column {
                id: words
                x: 20; y: 16; width: parent.width - 40; spacing: 8
                Text { width: parent.width; wrapMode: Text.Wrap; color: Theme.text; font.pixelSize: 19; font.weight: Font.Medium
                       text: page.problem ? page.problem.title : "No game folder yet" }
                Text { width: parent.width; wrapMode: Text.Wrap; color: Theme.dim; font.pixelSize: 15; maximumLineCount: 5; elide: Text.ElideRight
                       text: page.problem ? page.problem.fix : "Your dump of the game, version 01.03." }
                Text { width: parent.width; wrapMode: Text.Wrap; color: Theme.accent; font.pixelSize: 16
                       text: page.remedy === "merge" ? "Press A to merge the update into the game." : page.remedy === "update" ? "Press A to choose the update folder."
                             : page.remedy === "folder" ? "Press A to choose the game folder." : "Choosing folders needs Desktop Mode: open this launcher there." }
            }
            MouseArea { anchors.fill: parent; onClicked: { page.at = "problem"; page.solve() } }
        }
        Rectangle {
            id: play
            objectName: "deckPlay"
            readonly property bool usable: !launcher.busy && !launcher.hasErrors
            anchors.right: parent.right; anchors.rightMargin: 36; anchors.bottom: parent.bottom; anchors.bottomMargin: 40
            width: 300; height: 84; radius: 14; color: Theme.accent
            Rectangle { anchors.fill: parent; anchors.margins: -5; radius: 18; color: "transparent"; border.color: Theme.accent; border.width: 3; visible: page.at === "play" }
            Row { anchors.centerIn: parent; spacing: 16; opacity: play.usable ? 1 : 0.5
                  DeckKey { key: "A"; dark: true; scale: 1.2; anchors.verticalCenter: parent.verticalCenter; visible: page.at === "play" }
                  Text { text: launcher.busy ? (launcher.status === "Playing" ? "Playing" : "Starting…") : "Play"; color: Theme.bg; font.pixelSize: 28; font.weight: Font.Medium
                         anchors.verticalCenter: parent.verticalCenter } }
            MouseArea { anchors.fill: parent; onClicked: { page.at = "play"; launcher.play() } }
        }
        Rectangle {
            anchors.right: play.right; anchors.top: play.bottom; anchors.topMargin: 8
            visible: status.text !== "Ready" && status.text !== ""
            width: status.width + 16; height: status.height + 6; radius: 6; color: "#cc121213"
            Text { id: status; objectName: "deckStatus"; anchors.centerIn: parent; width: Math.min(implicitWidth, 560); elide: Text.ElideRight; text: launcher.status
                   color: Theme.accent; font.pixelSize: 15 }
        }
        Text {
            visible: tools.update !== ""
            anchors.right: play.left; anchors.rightMargin: 24; anchors.verticalCenter: play.verticalCenter
            text: "New version " + tools.update; color: "#ecebe6"; font.pixelSize: 15; font.underline: !launcher.gameMode
            MouseArea { anchors.fill: parent; anchors.margins: -10; enabled: !launcher.gameMode; onClicked: tools.openUpdate() }
        }
    }
    Rectangle { y: 448; width: parent.width; height: 1; color: Theme.line }
    RowLayout {
        x: 36; y: 470; width: parent.width - 72; height: 122; spacing: 12
        Repeater {
            model: page.presets
            delegate: Rectangle {
                id: card
                required property var modelData
                readonly property bool on: page.current === modelData.id
                readonly property bool focused: page.at === "preset_" + modelData.id
                objectName: "deckPreset_" + modelData.id
                Layout.fillWidth: true; Layout.preferredWidth: 1; Layout.fillHeight: true
                radius: 12; color: on ? Theme.raised : Theme.bg
                border.color: focused || on ? Theme.accent : Theme.line; border.width: focused ? 3 : 1
                Column {
                    x: 16; y: 14; width: parent.width - 30; spacing: 5
                    Text { width: parent.width; text: card.modelData.name; color: card.on ? Theme.accent : Theme.text; font.pixelSize: 20; font.weight: Font.Medium }
                    Text { width: parent.width; text: card.modelData.what; color: Theme.dim; font.pixelSize: 15; wrapMode: Text.Wrap; maximumLineCount: 2; elide: Text.ElideRight }
                }
                Text { x: 16; anchors.bottom: parent.bottom; anchors.bottomMargin: 10; visible: card.on; color: Theme.accent; font.pixelSize: 14
                       text: page.changes.length === 0 ? "In use" : page.changes.length === 1 ? "1 change" : page.changes.length + " changes" }
                MouseArea { anchors.fill: parent; onClicked: { page.at = "preset_" + card.modelData.id; launcher.pickPreset(card.modelData.id) } }
            }
        }
    }
    RowLayout {
        x: 36; y: 612; width: parent.width - 72; height: 100; spacing: 12
        Repeater {
            model: page.quick
            delegate: Item {
                id: quickItem
                required property var modelData
                readonly property var r: page.quickRow(modelData[1])
                readonly property bool focused: page.at === "q:" + r.key
                Layout.fillWidth: true; Layout.preferredWidth: 1; Layout.fillHeight: true
                Text { x: 4; y: 4; text: quickItem.r.label; color: quickItem.focused ? Theme.accent : Theme.dim; font.pixelSize: 16 }
                Rectangle {
                    y: 32; width: parent.width; height: 54; radius: 10; color: quickItem.focused ? Theme.raised : Theme.bg
                    border.color: quickItem.focused ? Theme.accent : Theme.line; border.width: quickItem.focused ? 3 : 1
                    Text { x: 18; anchors.verticalCenter: parent.verticalCenter; text: "‹"; color: Theme.dim; font.pixelSize: 26 }
                    Text { anchors.centerIn: parent; text: win.shownValue(quickItem.r) + (quickItem.r.key === "frame_rate" ? " FPS" : ""); color: Theme.text; font.pixelSize: 19 }
                    Text { anchors.right: parent.right; anchors.rightMargin: 18; anchors.verticalCenter: parent.verticalCenter; text: "›"; color: Theme.dim; font.pixelSize: 26 }
                    MouseArea { width: parent.width / 2; height: parent.height; onClicked: { page.at = "q:" + quickItem.r.key; win.step(quickItem.r, -1, true) } }
                    MouseArea { x: parent.width / 2; width: parent.width / 2; height: parent.height; onClicked: { page.at = "q:" + quickItem.r.key; win.step(quickItem.r, 1, true) } }
                }
            }
        }
    }
}

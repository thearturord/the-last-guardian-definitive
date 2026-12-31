import QtQuick

// the Deck's settings: the groups on top (L1 / R1), the rows with their headings, the chosen row explained on the right
Item {
    id: tweak
    signal chooseFolder()
    property string group: win.group
    property string at: ""               // the row or fold that has the focus, by id
    property var open: ({})              // folds that are open: "group/heading/title": true
    property int rev: launcher.revision
    readonly property var changes: rev >= 0 ? launcher.changedRows() : []
    readonly property var groups: launcher.groups().concat(win.developer ? [["developer", "Developer"]] : [])

    // headings, rows and fold heads of the group, in one list
    readonly property var items: {
        const out = [], rows = launcher.rows(group)
        let part = "", fold = ""
        for (const r of rows) {
            const head = r.head || ""
            if (head !== part) { if (head !== "") out.push({ title: head }); part = head; fold = "" }
            const id = head ? head + "/" + r.fold : r.fold
            if (r.fold !== "" && r.fold !== fold) out.push({ id: "fold:" + id, fold: r.fold, key: id, when: "" })
            fold = r.fold
            if (r.fold === "" || open[group + "/" + id]) out.push({ id: r.key, row: r, when: r.when || "" })
        }
        if (group === "game") out.push({ id: "dev", dev: true, when: "" })
        return out
    }
    readonly property var stops: rev >= 0 ? items.filter(x => x.id !== undefined && launcher.rowShown(x.when)) : []
    readonly property int focusIndex: Math.max(0, stops.findIndex(x => x.id === at))
    readonly property var focused: stops.length ? stops[focusIndex] : null
    readonly property var told: focused && focused.row ? focused.row : null
    readonly property var state_: rev >= 0 && told ? launcher.rowState(told.key) : ({ usable: true, note: "", files: false })      // what it needs (needs.py)
    readonly property bool usable: !told || (rev >= 0 && launcher.rowUsable(told.when || "") && state_.usable)
    onGroupChanged: { at = ""; flick.contentY = 0 }
    onAtChanged: Qt.callLater(reveal)
    onStopsChanged: Qt.callLater(reveal)

    function reveal() {
        if (!focused) return
        const i = items.findIndex(x => x.id === focused.id), item = repeater.itemAt(i)
        if (!item) return
        list.forceLayout()
        const above = i > 0 && items[i - 1].title !== undefined ? repeater.itemAt(i - 1) : null
        const top = above ? above.y : item.y, bottom = item.y + item.height
        if (focusIndex === 0) flick.contentY = 0
        else if (top < flick.contentY) flick.contentY = top
        else if (bottom > flick.contentY + flick.height) flick.contentY = bottom - flick.height
    }
    function move(d) { if (stops.length) at = stops[Math.max(0, Math.min(stops.length - 1, focusIndex + d))].id }
    function otherGroup(d) {
        const i = groups.findIndex(g => g[0] === group)
        win.group = groups[(i + d + groups.length) % groups.length][0]
    }
    function toggleFold(id) { const o = Object.assign({}, open); const k = group + "/" + id; o[k] = !o[k]; open = o }
    function use(item) {                 // A
        if (!item) return
        if (item.dev) win.developer = !win.developer
        else if (item.fold !== undefined) toggleFold(item.key)
        else if (launcher.rowState(item.row.key).files) launcher.askFiles()     // which files, and where they belong
        else if (item.row.kind === "action") win.openSub(item.row.key.slice(5))
        else if (item.row.kind === "folder") { if (!launcher.gameMode) tweak.chooseFolder() }     // Game Mode has no file chooser: the panel says so
        else if (item.row.kind !== "slider") win.step(item.row, 1, true)
    }
    function change(d) {                 // left and right
        if (!focused) return
        if (focused.dev) win.developer = d > 0
        else if (focused.fold !== undefined) { if ((open[group + "/" + focused.key] === true) !== (d > 0)) toggleFold(focused.key) }
        else win.step(focused.row, d, false)
    }
    function act(name) {
        if (name === "up") move(-1)
        else if (name === "down") move(1)
        else if (name === "left") change(-1)
        else if (name === "right") change(1)
        else if (name === "l1") otherGroup(-1)
        else if (name === "r1") otherGroup(1)
        else if (name === "a") use(focused)
        else if (name === "x") { if (changes.length && launcher.preset() !== "") launcher.pickPreset(launcher.preset()) }
        else if (name === "b") win.level = 0
    }
    readonly property var hints: {
        const out = [], r = told
        if (focused && (focused.fold !== undefined || focused.dev)) out.push(["A", focused.dev ? (win.developer ? "Hide" : "Show") : open[group + "/" + focused.key] ? "Close" : "Open", "a"])
        else if (r && r.kind === "folder") { if (!launcher.gameMode) out.push(["A", "Choose", "a"]) }
        else if (r && state_.files) out.push(["A", "What is missing", "a"])
        else if (r && r.kind === "action") out.push(["A", "Open", "a"])
        else if (r && usable) {
            out.push(["◂ ▸", "Change", ""])
            if (r.kind !== "slider") out.push(["A", r.kind === "toggle" ? "Switch" : "Next", "a"])
        }
        if (changes.length && launcher.preset() !== "") out.push(["X", "Undo changes", "x"])
        return out.concat([["L1 R1", "Group", "r1"], ["B", "Back", "b"], ["☰", "Play", "menu"]])
    }

    Rectangle {      // the groups, changed with the shoulder buttons
        width: parent.width; height: 76; color: Theme.bg
        Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: Theme.line }
        DeckKey { key: "L1"; x: 36; anchors.verticalCenter: parent.verticalCenter; MouseArea { anchors.fill: parent; anchors.margins: -14; onClicked: tweak.otherGroup(-1) } }
        DeckKey { key: "R1"; anchors.right: parent.right; anchors.rightMargin: 36; anchors.verticalCenter: parent.verticalCenter
                  MouseArea { anchors.fill: parent; anchors.margins: -14; onClicked: tweak.otherGroup(1) } }
        Row {
            x: 100; width: parent.width - 200; height: parent.height
            Repeater {
                model: tweak.groups
                delegate: Item {
                    id: tab
                    required property var modelData
                    readonly property bool on: tweak.group === modelData[0]
                    objectName: "deckTab_" + modelData[0]
                    width: parent.width / tweak.groups.length; height: parent.height
                    Text { anchors.centerIn: parent; text: tab.modelData[1]; color: tab.on ? Theme.accent : Theme.dim; font.pixelSize: 20; font.weight: tab.on ? Font.Medium : Font.Normal }
                    Rectangle { visible: tab.on; anchors.bottom: parent.bottom; anchors.horizontalCenter: parent.horizontalCenter; width: 96; height: 3; radius: 1.5; color: Theme.accent }
                    MouseArea { anchors.fill: parent; onClicked: win.group = tab.modelData[0] }
                }
            }
        }
    }
    Flickable {
        id: flick
        objectName: "deckFlick"
        x: 36; y: 84; width: 800; height: parent.height - 92
        contentHeight: list.implicitHeight; clip: true; boundsBehavior: Flickable.StopAtBounds
        Column {
            id: list
            width: parent.width
            Repeater {
                id: repeater
                model: tweak.items
                delegate: Item {
                    id: entry
                    required property var modelData
                    readonly property var r: modelData.row
                    readonly property bool shown: modelData.title !== undefined || (tweak.rev >= 0 && launcher.rowShown(modelData.when))
                    readonly property bool focused: modelData.id !== undefined && tweak.focused !== null && modelData.id === tweak.focused.id
                    readonly property bool usable: !r || (tweak.rev >= 0 && launcher.rowUsable(r.when || "") && launcher.rowState(r.key).usable)
                    readonly property string kind: r ? r.kind : modelData.dev ? "toggle" : ""
                    readonly property bool choice: kind === "seg" || kind === "pick"
                    width: list.width; visible: shown
                    height: !shown ? 0 : modelData.title !== undefined ? 48 : 58
                    Text { visible: entry.modelData.title !== undefined; anchors.bottom: parent.bottom; anchors.bottomMargin: 8; x: 14; text: entry.modelData.title || ""
                           color: Theme.accent; font.pixelSize: 17; font.weight: Font.Medium }
                    Rectangle { visible: entry.modelData.id !== undefined; anchors.fill: parent; anchors.topMargin: 2; anchors.bottomMargin: 2; radius: 10
                                color: entry.focused ? Theme.raised : "transparent"; border.color: entry.focused ? Theme.accent : "transparent"; border.width: 3 }
                    Rectangle { visible: entry.modelData.id !== undefined && !entry.focused; anchors.bottom: parent.bottom; x: 14; width: parent.width - 28; height: 1; color: Theme.line }
                    Rectangle { x: 14; anchors.verticalCenter: parent.verticalCenter; width: 8; height: 8; radius: 4; color: Theme.accent
                                visible: entry.r !== undefined && tweak.changes.indexOf(entry.r.key) >= 0 }
                    Text {
                        visible: entry.modelData.id !== undefined
                        x: entry.r !== undefined && tweak.changes.indexOf(entry.r.key) >= 0 ? 30 : 14
                        anchors.verticalCenter: parent.verticalCenter
                        text: entry.r ? entry.r.label : entry.modelData.dev ? "Developer settings" : entry.modelData.fold !== undefined
                              ? (tweak.open[tweak.group + "/" + entry.modelData.key] ? "▾  " : "▸  ") + entry.modelData.fold : ""
                        color: !entry.usable ? Theme.faint : entry.modelData.fold !== undefined ? Theme.dim : Theme.text
                        font.pixelSize: 19
                    }
                    MouseArea { anchors.fill: parent; enabled: entry.modelData.id !== undefined
                                onClicked: { tweak.at = entry.modelData.id; if (!entry.choice && entry.kind !== "slider") tweak.use(entry.modelData) } }
                    // the value: choices with arrows, a switch, a slider, or an arrow into a page
                    Item {
                        visible: entry.kind !== ""
                        anchors.right: parent.right; anchors.rightMargin: 14; width: 330; height: parent.height
                        opacity: entry.usable ? 1 : 0.4
                        Text { visible: entry.choice; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "‹"; color: entry.focused ? Theme.accent : Theme.faint
                               font.pixelSize: 26 }
                        Text { visible: entry.choice; anchors.centerIn: parent; width: 280; horizontalAlignment: Text.AlignHCenter; elide: Text.ElideRight
                               text: entry.choice ? win.shownValue(entry.r) : ""; color: entry.focused ? Theme.text : Theme.dim; font.pixelSize: 18 }
                        Text { visible: entry.choice; anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: "›"; color: entry.focused ? Theme.accent : Theme.faint
                               font.pixelSize: 26 }
                        MouseArea { visible: entry.choice; width: parent.width / 2; height: parent.height; onClicked: { tweak.at = entry.modelData.id; win.step(entry.r, -1, true) } }
                        MouseArea { visible: entry.choice; x: parent.width / 2; width: parent.width / 2; height: parent.height
                                    onClicked: { tweak.at = entry.modelData.id; win.step(entry.r, 1, true) } }
                        Rectangle {
                            visible: entry.kind === "toggle"; anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                            readonly property bool on: entry.modelData.dev ? win.developer : entry.kind === "toggle" && tweak.rev >= 0 && launcher.value(entry.r.key) === true
                            width: 60; height: 32; radius: 16; color: on ? Theme.accent : Theme.bg; border.color: on ? Theme.accent : Theme.line
                            Rectangle { width: 24; height: 24; radius: 12; y: 4; x: parent.on ? 32 : 4; color: parent.on ? Theme.bg : Theme.dim }
                        }
                        Item {
                            visible: entry.kind === "slider"; anchors.fill: parent
                            readonly property real value: entry.kind === "slider" && tweak.rev >= 0 ? Number(launcher.value(entry.r.key)) : 0
                            Rectangle { x: 8; width: 230; height: 6; radius: 3; color: Theme.line; anchors.verticalCenter: parent.verticalCenter
                                        Rectangle { height: 6; radius: 3; color: Theme.accent
                                                    width: entry.kind === "slider" ? parent.width * Math.max(0, Math.min(1, (parent.parent.value - entry.r.lo) / (entry.r.hi - entry.r.lo))) : 0 } }
                            Text { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: entry.kind === "slider" ? win.shownValue(entry.r) : ""
                                   color: entry.focused ? Theme.text : Theme.dim; font.pixelSize: 17 }
                            MouseArea { x: 0; width: 246; height: parent.height; preventStealing: true
                                        onClicked: (e) => { tweak.at = entry.modelData.id; win.setSlider(entry.r, entry.r.lo + (e.x - 8) / 230 * (entry.r.hi - entry.r.lo)) } }
                        }
                        Text { visible: entry.kind === "action" || entry.kind === "folder"; anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: "›"
                               color: Theme.dim; font.pixelSize: 26 }
                    }
                }
            }
        }
    }
    // what the chosen row does and costs
    Rectangle {
        x: 866; y: 100; width: 378; height: parent.height - 120; radius: 14; color: Theme.bg; border.color: Theme.line; clip: true
        Column {
            x: 24; y: 22; width: parent.width - 48; spacing: 16
            Text { width: parent.width; wrapMode: Text.Wrap; color: Theme.accent; font.pixelSize: 22; font.weight: Font.Medium
                   text: tweak.told ? tweak.told.label : !tweak.focused ? "" : tweak.focused.dev ? "Developer settings" : tweak.focused.fold }
            Text { width: parent.width; wrapMode: Text.Wrap; lineHeight: 1.25; color: Theme.text; font.pixelSize: 17
                   text: tweak.told ? tweak.told.text : !tweak.focused ? "" : tweak.focused.dev ? "Technical switches and the benchmark, in a group of their own."
                         : "Settings that are changed less often." }
            Text { objectName: "deckNote"; visible: text !== ""; width: parent.width; wrapMode: Text.Wrap; color: Theme.accent; font.pixelSize: 16
                   text: !tweak.told ? "" : tweak.told.kind === "folder"
                         ? String(tweak.rev >= 0 ? launcher.value("game_dir") : "") + (launcher.gameMode ? "\nChoosing another folder needs Desktop Mode." : "")
                         : tweak.state_.note !== "" ? tweak.state_.note : !tweak.usable ? "Not available with the settings as they are." : ""
                   MouseArea { anchors.fill: parent; enabled: tweak.state_.files; onClicked: launcher.askFiles() } }
            Column {       // the choices, the one in use marked
                id: choices
                width: parent.width; spacing: 2
                readonly property var offered: tweak.rev >= 0 && tweak.told && (tweak.told.kind === "seg" || tweak.told.kind === "pick") ? launcher.options(tweak.told.key) : []
                readonly property string now: tweak.rev >= 0 && tweak.told ? String(launcher.value(tweak.told.key)) : ""
                visible: offered.length > 0 && offered.length < 7
                Repeater {
                    model: choices.offered.length < 7 ? choices.offered : []
                    delegate: Row {
                        required property var modelData
                        readonly property bool on: String(modelData[0]) === choices.now
                        spacing: 12; height: 32
                        opacity: modelData.length > 2 && !modelData[2] ? 0.4 : 1
                        Rectangle { width: 10; height: 10; radius: 5; anchors.verticalCenter: parent.verticalCenter; color: parent.on ? Theme.accent : "transparent"
                                    border.color: parent.on ? Theme.accent : Theme.faint }
                        Text { text: parent.modelData[1] + (parent.modelData.length > 4 && !parent.modelData[2] ? "  (" + parent.modelData[4] + ")" : ""); color: parent.on ? Theme.text : Theme.dim; font.pixelSize: 17; anchors.verticalCenter: parent.verticalCenter }
                    }
                }
            }
            Rectangle { width: parent.width; height: 1; color: Theme.line; visible: load.visible || cost.visible }
            Row {
                id: load
                readonly property string kind: tweak.told ? tweak.told.cost : ""
                readonly property color ink: kind === "gpu" || kind === "memory" ? Theme.gpu : kind === "cpu" ? Theme.cpu : kind === "free" ? Theme.free : Theme.dim
                visible: tweak.told !== null && (tweak.told.dots > 0 || kind === "free")
                spacing: 12
                Text { text: ({ gpu: "Graphics card", cpu: "Processor", both: "Whole PC", free: "Free" })[load.kind] || ""; color: load.ink; font.pixelSize: 17 }
                Row { visible: tweak.told !== null && tweak.told.dots > 0; spacing: 6; anchors.verticalCenter: parent.verticalCenter
                      Repeater { model: 3; delegate: Rectangle { required property int index; width: 11; height: 11; radius: 5.5
                                 color: tweak.told && index < tweak.told.dots ? load.ink : "transparent"; border.color: load.ink } } }
            }
            Text { id: cost; visible: text !== ""; width: parent.width; wrapMode: Text.Wrap; lineHeight: 1.2; color: Theme.dim; font.pixelSize: 16
                   text: tweak.told ? [tweak.told.costText, tweak.told.note ? tweak.told.note.charAt(0).toUpperCase() + tweak.told.note.slice(1) + "." : ""].filter(x => x).join(" ") : "" }
            Text { visible: tweak.group === "game"; width: parent.width; wrapMode: Text.Wrap; lineHeight: 1.2; color: Theme.faint; font.pixelSize: 14; text: launcher.inGameNote() }
        }
    }
}

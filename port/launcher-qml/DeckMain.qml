import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs

// the Steam Deck's window: 1280 x 800, everything with the Deck's own buttons (or a finger). Same settings, same presets as on a PC.
// Every button arrives in act(): from the controller (deckpad.py), from a key, or from a touch on the line at the bottom
ApplicationWindow {
    id: win
    width: 1280
    height: 800
    visible: true
    title: "The Last Guardian"
    color: Theme.panel

    property int level: 0               // 0 start, 1 settings, 2 a page
    property string sub: ""
    property int pageFrom: 1            // where a page was opened from
    property string group: "display"
    property bool developer: false
    property int rev: launcher.revision
    readonly property bool waiting: buttons.waiting !== ""

    function openSub(name) { pageFrom = level; sub = name; tools.enter(name); focus.reset(); level = 2 }
    function back() { if (level === 2) { level = pageFrom; sub = ""; focus.reset() } else level = 0 }
    onDeveloperChanged: if (!developer && group === "developer") group = "game"

    function shownValue(r) {
        rev
        const v = String(launcher.value(r.key))
        if (r.kind === "seg" || r.kind === "pick") { const o = launcher.options(r.key).find(x => String(x[0]) === v); return o ? String(o[1]) : v }
        if (r.kind === "slider") return Number(v).toFixed(r.decimals) + r.unit
        return v
    }
    function usable(r) { return launcher.rowUsable(r.when || "") && launcher.rowState(r.key).usable }
    function setSlider(r, value) {
        if (!usable(r)) return
        const stepped = r.lo + Math.round((value - r.lo) / r.step) * r.step
        launcher.setValue(r.key, Number(Math.max(r.lo, Math.min(r.hi, stepped)).toFixed(4)))
    }
    // one step of a setting to the left or right; round: after the last choice comes the first
    function step(r, d, round) {
        if (!usable(r)) return
        if (r.kind === "seg" || r.kind === "pick") {
            const offered = launcher.options(r.key).filter(o => o.length < 3 || o[2]), now = String(launcher.value(r.key))
            if (!offered.length) return
            const i = offered.findIndex(o => String(o[0]) === now)
            let next = i < 0 ? 0 : i + d
            next = round ? (next + offered.length) % offered.length : Math.max(0, Math.min(offered.length - 1, next))
            if (next !== i) launcher.setValue(r.key, offered[next][0])
        } else if (r.kind === "toggle") {
            const on = launcher.value(r.key) === true, wanted = round ? !on : d > 0
            if (wanted !== on) launcher.setValue(r.key, wanted)
        } else if (r.kind === "slider") {
            setSlider(r, Number(launcher.value(r.key)) + d * r.step)
        }
    }

    function act(name) {
        if (launcher.busy) return                        // the game has the controller
        if (focus.popupTargets().length) {               // a question is open: answer it first
            if (name === "b") { const no = focus.popupTargets().find(i => i.text === "Cancel" || i.text === "Close"); if (no) no.clicked() }
            else focus.act(name)
            return
        }
        if (waiting) { if (name === "b") buttons.cancel(); return }
        if (name === "menu") launcher.play()
        else if (level === 0) start.act(name)
        else if (level === 1) tweak.act(name)
        else if (name === "b") back()
        else if (name === "x") { if (focus.current && focus.current.what !== undefined) buttons.reset(focus.current.what) }
        else focus.act(name)
    }
    readonly property var pageHints: {
        const c = focus.current, out = []
        if (waiting) return [["…", "Press the button you want, or wait", ""]]
        if (c && (typeof c.adjust === "function" || c.from !== undefined)) out.push(["◂ ▸", "Change", ""])
        else out.push(["A", c && c.deckBack === true ? "Back" : c && c.what !== undefined ? "Set" : "Press", "a"])
        if (c && c.what !== undefined) out.push(["X", "Back to default", "x"])
        return out.concat([["B", "Back", "b"], ["☰", "Play", "menu"]])
    }

    onClosing: { tools.shutdown(); deckPad.close(); Qt.quit() }
    // out of the way while playing, back afterwards
    Timer { interval: 2000; running: launcher.status === "Playing" && win.visible; onTriggered: win.hide() }
    Connections { target: launcher; function onBusyChanged() { if (!launcher.busy && !win.visible) { win.show(); win.requestActivate() } } }
    Connections { target: deckPad; function onAction(name) { win.act(name) } }

    // the keys do what the buttons do (and Steam sends some of them for the buttons in Desktop Mode)
    Repeater {
        model: [["up", ["Up"], true], ["down", ["Down"], true], ["left", ["Left"], true], ["right", ["Right"], true], ["a", ["Return", "Enter"], false],
                ["b", ["Esc"], false], ["x", ["X"], false], ["y", ["Y"], false], ["l1", ["PgUp"], false], ["r1", ["PgDown"], false], ["menu", ["M", "Menu"], false]]
        delegate: Item {
            id: key
            required property var modelData
            Shortcut { sequences: key.modelData[1]; autoRepeat: key.modelData[2]; context: Qt.ApplicationShortcut; enabled: !win.waiting
                       onActivated: if (deckPad.fromKey(key.modelData[0])) win.act(key.modelData[0]) }
        }
    }

    FolderDialog { id: folderDialog; title: "The game folder (CUSA03627, with eboot.bin)"; onAccepted: launcher.setGameFolder(selectedFolder) }
    FolderDialog { id: updateDialog; title: "The update 01.03 folder (with trico_bootp.psarc)"; onAccepted: launcher.chooseUpdateFolder(selectedFolder) }
    MergeConfirm { id: mergeConfirm }
    MissingFiles { id: missingFiles }
    Connections { target: launcher; function onFilesAsked() { missingFiles.open() } }

    Item {
        anchors.fill: parent
        anchors.bottomMargin: hints.height
        DeckStart {
            id: start
            objectName: "deckStart"
            anchors.fill: parent
            visible: win.level === 0
            onMerge: mergeConfirm.open()
            onChooseUpdate: updateDialog.open()
            onChooseFolder: folderDialog.open()
        }
        DeckTweak {
            id: tweak
            objectName: "deckTweak"
            anchors.fill: parent
            visible: win.level === 1
            onChooseFolder: folderDialog.open()
        }
        DeckPage {
            id: page
            anchors.fill: parent
            visible: win.level === 2
            sub: win.sub
            onBack: win.back()
        }
    }
    DeckFocus { id: focus; objectName: "deckFocus"; anchors.fill: parent; area: win.level === 2 ? page.area : null }
    DeckHints {
        id: hints
        objectName: "deckHints"
        anchors.bottom: parent.bottom; width: parent.width
        hints: win.level === 0 ? start.hints : win.level === 1 ? tweak.hints : win.pageHints
        onPressed: (action) => win.act(action)
    }
}

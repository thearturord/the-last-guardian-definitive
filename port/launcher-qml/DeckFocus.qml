import QtQuick
import QtQuick.Controls

// the controller's focus on controls that were made for a mouse: the pages of the PC window, and the questions asked before something is lost.
// Up, down, left and right go to the nearest control that way, A presses it; a slider or a number takes left and right for itself
Item {
    id: nav
    property Item area: null             // the page's content
    property Item current: null
    property var last: null              // where the focus was, for when its control is gone
    property string lastName: ""         // and its name, if it has one: a list that is built anew has the same field again, not yet at its place
    property bool inPopup: false
    property bool touched: false         // the player has moved: until then the first control is picked again while the page fills

    function walk(item, out) {
        for (let i = 0; i < item.children.length; i++) {
            const c = item.children[i]
            if (!c.visible || c.opacity === 0 || c.deckSkip === true) continue
            if (c.enabled && c.activeFocusOnTab && c.width > 0 && c.height > 0) out.push(c)
            else walk(c, out)
        }
    }
    function popupTargets() { const out = []; if (Overlay.overlay) walk(Overlay.overlay, out); return out }
    function targets() {
        const popup = popupTargets()
        if (popup.length) return popup
        const out = []
        if (area && area.visible) walk(area, out)
        return out
    }
    function box(item) {
        const a = item.mapToItem(null, 0, 0), b = item.mapToItem(null, item.width, item.height)
        return { x: a.x, y: a.y, w: b.x - a.x, h: b.y - a.y, cx: (a.x + b.x) / 2, cy: (a.y + b.y) / 2 }
    }
    function reveal(item) {              // scrolls the list the control stands in
        for (let up = item.parent; up; up = up.parent) {
            if (up.contentY === undefined || up.contentItem === undefined) continue
            const y = item.mapToItem(up.contentItem, 0, 0).y, start = up.originY, end = up.originY + Math.max(0, up.contentHeight - up.height)
            if (y - 30 < up.contentY) up.contentY = Math.max(start, y - 30)
            else if (y + item.height + 30 > up.contentY + up.height) up.contentY = Math.min(end, y + item.height + 30 - up.height)
        }
    }
    function focusOn(item) {
        current = item
        if (!item) return
        item.forceActiveFocus(Qt.TabFocusReason)
        reveal(item)
        last = box(item)
        lastName = item.what || ""
    }
    function first(list) {
        const popup = popupTargets().length > 0
        const found = popup ? list.find(i => i.text === "Cancel") : list.find(i => i.deckBack !== true)
        return found || list[0] || null
    }
    function reset() { current = null; last = null; lastName = ""; touched = false; ring.visible = false }
    function refresh() {
        const list = targets()
        inPopup = popupTargets().length > 0
        if (!list.length) { ring.visible = false; return }
        if (!touched && !inPopup && list.indexOf(current) >= 0 && current !== first(list)) current = null, last = null
        if (!current || list.indexOf(current) < 0) {
            let pick = lastName ? list.find(i => i.what === lastName) || null : null
            if (!pick && last) {
                let near = 1e9
                for (const i of list) { const b = box(i), d = Math.abs(b.cy - last.cy) * 3 + Math.abs(b.cx - last.cx); if (d < near) { near = d; pick = i } }
            }
            focusOn(pick && !inPopup ? pick : first(list))
        }
        const b = box(current.ringItem || current)
        ring.x = b.x - 4; ring.y = b.y - 4; ring.width = b.w + 8; ring.height = b.h + 8
        ring.visible = true
    }
    function move(dx, dy) {
        refresh()
        if (!current) return
        const from = box(current)
        let best = null, score = 1e9
        for (const item of targets()) {
            if (item === current) continue
            const to = box(item), across = to.cx - from.cx, down = to.cy - from.cy
            const sameRow = Math.abs(down) < Math.max(from.h, to.h) / 2
            if (dy !== 0 && (sameRow || down * dy < 0)) continue
            if (dx !== 0 && (!sameRow || across * dx <= 0)) continue
            const s = dy !== 0 ? Math.round(Math.abs(down) / 12) * 100000 + Math.abs(across) : Math.abs(across)
            if (s < score) { score = s; best = item }
        }
        if (best) { touched = true; focusOn(best) }
    }
    function side(d) {
        refresh()
        if (!current) return
        touched = true
        if (typeof current.adjust === "function") current.adjust(d)
        else if (typeof current.increase === "function" && current.from !== undefined) {
            const step = current.stepSize > 0 ? current.stepSize : (current.to - current.from) / 20
            current.value = Math.max(current.from, Math.min(current.to, current.value + d * step))
            current.moved()
        } else move(d, 0)
    }
    function press(item) {
        if (!item) return
        touched = true
        if (typeof item.press === "function") item.press()
        else if (item.checkable === true) { item.toggle(); item.toggled() }
        else if (typeof item.clicked === "function") item.clicked()
    }
    function act(name) {
        if (name === "up") move(0, -1)
        else if (name === "down") move(0, 1)
        else if (name === "left") side(-1)
        else if (name === "right") side(1)
        else if (name === "a") { refresh(); press(current) }
    }
    Timer { interval: 80; running: true; repeat: true; onTriggered: nav.refresh() }

    Rectangle {
        id: ring
        objectName: "deckRing"
        parent: nav.inPopup ? Overlay.overlay : nav
        z: 1000000
        visible: false
        color: "transparent"; radius: 11
        border.color: Theme.accent; border.width: 3
    }
}

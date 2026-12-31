import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// for those who want to change things: six groups with their headings, the rarely used things folded, every row with what it costs
Item {
    id: page
    signal back()
    signal opened(string page)
    signal chooseFolder()
    property string group: "display"
    property bool developer: false
    property string find: ""
    property var open: ({})                 // folds that are open: "group/title": true
    property var told: null                 // the row explained at the bottom
    property int rev: launcher.revision
    property var changes: rev >= 0 ? launcher.changedRows() : []
    readonly property string presetName: { rev; const now = launcher.preset(); const p = launcher.presets().find(x => x.id === now); return p ? p.name : "Your own settings" }
    readonly property var groups: launcher.groups()

    // headings, rows and fold heads in one list; while searching: the rows of every group that hold the words, with their place
    property var items: {
        const out = [], words = find.trim().toLowerCase()
        if (words !== "") {
            const all = (developer ? groups.concat([["developer", "Developer"]]) : groups).concat([["start", "Start screen"]]), seen = {}     // last: the rows that stand only there
            for (const g of all)
                for (const r of launcher.rows(g[0])) {
                    if (seen[r.key]) continue
                    seen[r.key] = true
                    const place = [g[1], r.head, r.fold].filter(x => x)
                    if ((r.label + " " + r.text + " " + (r.head || "") + " " + r.fold).toLowerCase().indexOf(words) >= 0) out.push({ row: r, where: place.join(", ") })
                }
            return out
        }
        let part = "", fold = ""
        const rows = launcher.rows(group)
        for (const r of rows) {
            const head = r.head || ""
            if (head !== part) { out.push({ title: head, first: out.length === 0 }); part = head; fold = "" }
            const id = foldId(head, r.fold)
            if (r.fold !== "" && r.fold !== fold) out.push({ head: r.fold, id: id, count: rows.filter(x => x.fold === r.fold && (x.head || "") === head).length })
            fold = r.fold
            if (r.fold === "" || open[group + "/" + id]) out.push({ row: r, where: "" })
        }
        return out
    }
    function foldId(head, title) { return head ? head + "/" + title : title }     // two headings may both have "Fine sliders"
    function clearSearch() { if (search.text === "") return false; search.text = ""; return true }   // Esc: first the search, then the page
    function toggleFold(id) { const o = Object.assign({}, open); const k = group + "/" + id; o[k] = !o[k]; open = o }
    onGroupChanged: { told = null; flick.contentY = 0 }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        RowLayout {
            Layout.fillWidth: true
            Layout.preferredHeight: 44
            spacing: 14
            Item {
                id: backItem
                objectName: "tweakBack"
                implicitWidth: backRow.implicitWidth + 20; implicitHeight: 36
                activeFocusOnTab: true
                Keys.onReturnPressed: page.back()
                Accessible.role: Accessible.Button; Accessible.name: "Back"
                Rectangle { anchors.fill: parent; anchors.leftMargin: -10; radius: 8; color: backMouse.containsMouse ? Theme.raised : "transparent"; border.color: backItem.activeFocus ? Theme.accent : "transparent" }
                Row { id: backRow; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                      Text { text: "‹"; color: Theme.dim; font.pixelSize: 22; anchors.verticalCenter: parent.verticalCenter }
                      Text { text: page.presetName + (page.changes.length ? ", " + page.changes.length + (page.changes.length === 1 ? " change" : " changes") : ""); color: Theme.text; font.pixelSize: 16
                             font.weight: Font.Medium; anchors.verticalCenter: parent.verticalCenter } }
                MouseArea { id: backMouse; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: page.back() }
            }
            Ghost { visible: page.changes.length > 0 && launcher.preset() !== ""; text: "Undo changes"; onClicked: launcher.pickPreset(launcher.preset()) }
            Item { Layout.fillWidth: true }
            TextField {
                id: search
                objectName: "search"
                Layout.preferredWidth: 190
                implicitHeight: 34
                placeholderText: "Search"
                placeholderTextColor: Theme.faint
                color: Theme.text; font.pixelSize: 13; leftPadding: 12
                selectByMouse: true
                background: Rectangle { radius: 8; color: Theme.bg; border.color: search.activeFocus ? Theme.accent : Theme.line }
                onTextChanged: page.find = text
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.topMargin: 8
            spacing: 20

            ColumnLayout {
                Layout.preferredWidth: 148
                Layout.maximumWidth: 148
                Layout.fillHeight: true
                spacing: 2
                Repeater {
                    model: page.developer ? page.groups.concat([["developer", "Developer"]]) : page.groups
                    delegate: Rectangle {
                        id: tab
                        required property var modelData
                        readonly property bool on: page.group === modelData[0] && page.find === ""
                        Layout.fillWidth: true
                        implicitHeight: 38
                        radius: 8
                        color: on ? Theme.raised : tabMouse.containsMouse ? "#1f1f22" : "transparent"
                        border.color: activeFocus ? Theme.accent : "transparent"
                        activeFocusOnTab: true
                        Keys.onReturnPressed: { search.text = ""; page.group = modelData[0] }
                        Keys.onSpacePressed: { search.text = ""; page.group = modelData[0] }
                        Accessible.role: Accessible.PageTab; Accessible.name: modelData[1]
                        Text { anchors.verticalCenter: parent.verticalCenter; x: 12; text: tab.modelData[1]; color: tab.on ? Theme.text : Theme.dim; font.pixelSize: 13 }
                        MouseArea { id: tabMouse; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: { search.text = ""; page.group = tab.modelData[0] } }
                    }
                }
                Item { Layout.fillHeight: true }
                RowLayout {
                    Layout.fillWidth: true
                    Text { text: "Developer"; color: Theme.faint; font.pixelSize: 12; Layout.fillWidth: true; leftPadding: 12 }
                    Toggle { id: devSwitch; objectName: "devSwitch"; key: ""; Layout.preferredWidth: 48
                             onCheckedChanged: { page.developer = checked; if (!checked && page.group === "developer") page.group = "display" } }
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                Layout.fillHeight: true
                spacing: 0
                Flickable {
                    id: flick
                    objectName: "tweakFlick"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    contentHeight: list.implicitHeight
                    boundsBehavior: Flickable.StopAtBounds
                    clip: true
                    ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
                    ColumnLayout {
                        id: list
                        width: flick.width - 14
                        spacing: 0
                        Repeater {
                            model: page.items
                            delegate: Loader {
                                id: entry
                                required property var modelData
                                required property int index
                                Layout.fillWidth: true
                                sourceComponent: modelData.title !== undefined ? titleC : modelData.head !== undefined ? headC : lineC
                                Component {
                                    id: lineC
                                    SettingLine {
                                        r: entry.modelData.row
                                        group: entry.modelData.where
                                        showCost: page.group !== "controls" || page.find !== ""
                                        noteAbove: { page.rev; const above = entry.index > 0 ? page.items[entry.index - 1] : null; return above && above.row ? launcher.rowState(above.row.key).note : "" }
                                        changed: page.changes.indexOf(r.key) >= 0
                                        onTold: (row) => page.told = row
                                        onOpened: (name) => page.opened(name)
                                        onChooseFolder: page.chooseFolder()
                                    }
                                }
                                Component {
                                    id: titleC
                                    Item {
                                        implicitHeight: entry.modelData.first ? 34 : 50
                                        Text { anchors.bottom: parent.bottom; anchors.bottomMargin: 8; text: entry.modelData.title; color: Theme.accent; font.pixelSize: 13; font.weight: Font.Medium }
                                        Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: Theme.line }
                                    }
                                }
                                Component {
                                    id: headC
                                    Item {
                                        id: head
                                        readonly property bool isOpen: page.open[page.group + "/" + entry.modelData.id] === true
                                        implicitHeight: 44
                                        activeFocusOnTab: true
                                        Keys.onReturnPressed: page.toggleFold(entry.modelData.id)
                                        Keys.onSpacePressed: page.toggleFold(entry.modelData.id)
                                        Accessible.role: Accessible.Button; Accessible.name: entry.modelData.head
                                        Rectangle { anchors.fill: parent; anchors.topMargin: 4; anchors.bottomMargin: 4; radius: 8; color: headMouse.containsMouse ? Theme.raised : "transparent"
                                                    border.color: head.activeFocus ? Theme.accent : "transparent" }
                                        Text { anchors.verticalCenter: parent.verticalCenter; x: 10; text: (head.isOpen ? "▾  " : "▸  ") + entry.modelData.head; color: Theme.dim; font.pixelSize: 13 }
                                        Text { anchors.verticalCenter: parent.verticalCenter; anchors.right: parent.right; anchors.rightMargin: 10; text: entry.modelData.count; color: Theme.faint; font.pixelSize: 11 }
                                        MouseArea { id: headMouse; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: page.toggleFold(entry.modelData.id) }
                                    }
                                }
                            }
                        }
                        Text { visible: page.group === "controls" && page.find === ""; text: "None of these change the speed."; color: Theme.dim; font.pixelSize: 12; topPadding: 14 }
                        Text { visible: page.items.length === 0; text: "Nothing found."; color: Theme.dim; font.pixelSize: 13; topPadding: 16 }
                        Text { visible: page.group === "game" && page.find === ""; Layout.fillWidth: true; topPadding: 14; wrapMode: Text.Wrap; text: launcher.inGameNote(); color: Theme.dim; font.pixelSize: 12; lineHeight: 1.2 }
                        RowLayout {
                            visible: page.group === "developer" && page.find === ""
                            Layout.topMargin: 14
                            spacing: 8
                            Ghost { text: "Last log"; onClicked: launcher.openLastLog() }
                            Ghost { text: "Log folder"; onClicked: launcher.openLogs() }
                            Ghost { text: "User folder"; onClicked: launcher.openUserFolder() }
                        }
                    }
                }

                // the row under the pointer, explained
                Rectangle {
                    Layout.fillWidth: true
                    Layout.topMargin: 10
                    implicitHeight: 74
                    radius: 9
                    color: Theme.bg
                    border.color: Theme.line
                    Column {
                        anchors.fill: parent; anchors.margins: 12
                        spacing: 4
                        Text {
                            width: parent.width; wrapMode: Text.Wrap; maximumLineCount: 2; elide: Text.ElideRight; lineHeight: 1.15
                            text: page.told ? page.told.text : "Point at a setting to see what it does. A dot in front of a name: you changed it."
                            color: page.told ? Theme.text : Theme.dim; font.pixelSize: 12
                        }
                        Text {
                            visible: page.told !== null && text !== ""
                            width: parent.width; elide: Text.ElideRight
                            text: page.told ? [page.told.costText, page.told.note ? page.told.note.charAt(0).toUpperCase() + page.told.note.slice(1) + "." : ""].filter(x => x).join(" ") : ""
                            color: page.told && page.told.cost === "gpu" ? Theme.gpu : page.told && page.told.cost === "cpu" ? Theme.cpu : page.told && page.told.cost === "free" ? Theme.free : Theme.dim
                            font.pixelSize: 11
                        }
                    }
                }
            }
        }
    }
}

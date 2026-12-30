import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// which button or key does what: click a field, then press what you want there
SubPage {
    id: page
    title: "Buttons"
    hint: launcher.deck ? "Choose a field, then press the button you want there. Wait a few seconds to keep the old one."
                        : "Click a field, then press the button or key you want there. Esc keeps the old one."
    message: buttons.note
    property int tick: 0
    property string tab: "game"
    readonly property var st: buttons.state
    Component.onCompleted: { buttons.start(); forceActiveFocus() }
    Component.onDestruction: buttons.stop()
    Connections { target: buttons; function onChanged() { page.tick++ } }
    Keys.priority: Keys.BeforeItem
    Keys.onPressed: (e) => { if (buttons.keyPressed(e.key, e.modifiers, e.nativeScanCode)) e.accepted = true }

    component Slot: Rectangle {
        id: slot
        property string what
        property string value
        property bool own: false
        readonly property bool waiting: page.tick >= 0 && buttons.waiting === what
        implicitWidth: 150; implicitHeight: 32; radius: 8
        color: waiting ? Theme.raised : Theme.bg
        border.color: waiting || slotMouse.containsMouse ? Theme.accent : Theme.line
        activeFocusOnTab: true
        function press() { if (!waiting) { buttons.listen(what); page.forceActiveFocus() } }
        Text { anchors.centerIn: parent; width: parent.width - 16; horizontalAlignment: Text.AlignHCenter; elide: Text.ElideRight
               text: slot.waiting ? "Press…" : slot.value; color: slot.waiting ? Theme.accent : slot.own ? Theme.text : Theme.dim; font.pixelSize: 12 }
        MouseArea { id: slotMouse; anchors.fill: parent; hoverEnabled: true; acceptedButtons: Qt.LeftButton | Qt.RightButton; cursorShape: Qt.PointingHandCursor
                    onClicked: (e) => { if (e.button === Qt.RightButton) buttons.reset(slot.what); else slot.press() }
                    ToolTip.visible: containsMouse && slot.own && !slot.waiting; ToolTip.delay: 500; ToolTip.text: "Right click: back to the default" }
    }

    RowLayout {
        Layout.fillWidth: true; spacing: 8
        Repeater { model: [["game", "Game"], ["combos", "Combos"], ["photo", "Photo mode"]]
            delegate: Ghost { required property var modelData; text: modelData[1]; opacity: page.tab === modelData[0] ? 1 : 0.55; onClicked: page.tab = modelData[0] } }
        Item { Layout.fillWidth: true }
        Text { text: buttons.pad.name ? buttons.pad.name + "  ·  " + buttons.pad.text : buttons.pad.text; color: Theme.dim; font.pixelSize: 11; elide: Text.ElideRight; Layout.maximumWidth: 330 }
    }
    Flickable {
        Layout.fillWidth: true; Layout.fillHeight: true; Layout.topMargin: 10; contentHeight: list.implicitHeight; clip: true; boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
        ColumnLayout {
            id: list
            width: parent.width - 14; spacing: 0
            RowLayout { visible: page.tab === "game"; Layout.fillWidth: true; Item { Layout.fillWidth: true } Text { text: "Controller"; color: Theme.faint; font.pixelSize: 11; Layout.preferredWidth: 150; horizontalAlignment: Text.AlignHCenter }
                        Item { implicitWidth: 0 } Text { visible: !launcher.deck; text: "Keyboard and mouse"; color: Theme.faint; font.pixelSize: 11; Layout.preferredWidth: 150; horizontalAlignment: Text.AlignHCenter } }
            Repeater {
                model: page.tab === "game" && page.tick >= 0 ? buttons.actions() : []
                delegate: ListRow { id: act; required property var modelData; implicitHeight: 42; title: modelData.label; detail: modelData.what
                    visible: !launcher.deck || modelData.canPad      // without the keyboard fields such a line has nothing to choose
                    Slot { visible: act.modelData.canPad; what: "pad:" + act.modelData.id; value: act.modelData.pad; own: act.modelData.ownPad }
                    Slot { visible: !launcher.deck; what: "key:" + act.modelData.id; value: act.modelData.key; own: act.modelData.ownKey } }
            }
            Repeater {
                model: page.tick < 0 || page.tab === "game" ? [] : page.tab === "combos" ? buttons.combos().filter(c => !launcher.deck || c.id !== "quit") : buttons.photo()
                delegate: ListRow { id: com; required property var modelData; title: modelData.label; Slot { implicitWidth: 210; what: com.modelData.id; value: com.modelData.value; own: com.modelData.own } }
            }
        }
    }
    RowLayout {
        Layout.fillWidth: true; Layout.topMargin: 10; spacing: 8
        Ghost { text: "All back to default"; onClicked: buttons.reset("all") }
        Ghost { text: "Check for drift"; enabled: page.st.on; onClicked: buttons.checkDrift() }
        Ghost { text: "Rumble"; enabled: buttons.pad.rumble === true; onClicked: buttons.rumble() }
        Item { Layout.fillWidth: true }
        Text { text: page.st.on ? page.st.pressed : ""; color: Theme.accent; font.pixelSize: 12; elide: Text.ElideRight; Layout.maximumWidth: 180 }
        Repeater { model: page.st.on ? [[page.st.lx, page.st.ly], [page.st.rx, page.st.ry]] : []
            delegate: Rectangle { required property var modelData; width: 34; height: 34; radius: 17; color: Theme.bg; border.color: Theme.line
                                  Rectangle { width: 8; height: 8; radius: 4; color: Theme.accent; x: 13 + modelData[0] * 13; y: 13 + modelData[1] * 13 } } }
    }
    // while a key is awaited the mouse counts too, wherever it clicks
    MouseArea { parent: page; anchors.fill: parent; z: 10; visible: page.tick >= 0 && buttons.waiting.startsWith("key:"); acceptedButtons: Qt.AllButtons
                onPressed: (e) => buttons.mousePressed(e.button); onWheel: (e) => buttons.wheelTurned(e.angleDelta.x, e.angleDelta.y) }
}

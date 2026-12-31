import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// a row of choices for one setting: options and value come from the launcher
Rectangle {
    id: seg
    property string key
    property var opts: launcher.options(key)
    property int current: Math.max(0, opts.findIndex(o => o[0] === String(launcher.value(key))))
    implicitHeight: 34
    radius: 8
    color: Theme.bg
    border.color: activeFocus ? Theme.accent : Theme.line
    activeFocusOnTab: true
    // an option may carry [value, label, usable, why not]: a greyed one (its files missing) is skipped and says why on hover
    function usable(i) { return i >= 0 && i < opts.length && (opts[i].length < 3 || opts[i][2]) }
    function pick(i) { if (!usable(i) || !enabled) return; current = i; launcher.setValue(key, opts[i][0]) }
    function step(d) { for (let i = current + d; i >= 0 && i < opts.length; i += d) { if (usable(i)) { pick(i); return } } }
    // re-read when a setting it depends on changes (the anti-aliasing choices follow the renderer and the upscaler)
    function refresh() { opts = launcher.options(key); current = Math.max(0, opts.findIndex(o => o[0] === String(launcher.value(key)))) }
    Connections { target: launcher; function onRevisionChanged() { seg.refresh() } }
    opacity: enabled ? 1 : 0.4
    Behavior on opacity { NumberAnimation { duration: 150 } }
    Keys.onLeftPressed: step(-1)
    Keys.onRightPressed: step(1)
    Rectangle {
        y: 3
        height: seg.height - 6
        width: (seg.width - 6) / Math.max(1, seg.opts.length)
        x: 3 + seg.current * width
        radius: 6
        color: Theme.raised
        border.color: Theme.line
        Behavior on x { NumberAnimation { duration: 170; easing.type: Easing.OutCubic } }
    }
    Row {
        anchors.fill: parent
        anchors.margins: 3
        Repeater {
            model: seg.opts
            delegate: Item {
                id: cell
                required property int index
                required property var modelData
                width: (seg.width - 6) / seg.opts.length
                height: seg.height - 6
                readonly property bool usable: cell.modelData.length < 3 || cell.modelData[2]
                Text {
                    anchors.centerIn: parent
                    text: cell.modelData[1]
                    // a wider system font (Linux) or a long label: smaller, instead of running into the next one
                    width: cell.width - 6; horizontalAlignment: Text.AlignHCenter; fontSizeMode: Text.HorizontalFit; minimumPixelSize: 9
                    font.pixelSize: 13
                    color: cell.index === seg.current ? Theme.text : Theme.dim
                    opacity: cell.usable ? 1 : 0.35
                    font.strikeout: !cell.usable
                    Behavior on color { ColorAnimation { duration: 120 } }
                }
                MouseArea {
                    id: cellMouse
                    anchors.fill: parent
                    hoverEnabled: !cell.usable
                    cursorShape: cell.usable ? Qt.PointingHandCursor : Qt.ForbiddenCursor
                    onClicked: { seg.pick(cell.index); seg.forceActiveFocus() }
                }
                ToolTip.visible: !cell.usable && cellMouse.containsMouse && cell.modelData.length > 3
                ToolTip.text: cell.modelData.length > 3 ? cell.modelData[3] : ""
                ToolTip.delay: 300
            }
        }
    }
}

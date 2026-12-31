import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// a number setting. Written when the handle is let go (or a key moved it), not on every step of a drag
RowLayout {
    id: lv
    property string key
    opacity: enabled ? 1 : 0.4
    property real from: 0
    property real to: 1
    property real step: 0.1
    property string unit: ""
    property int decimals: 0
    spacing: 10
    function refresh() { if (!sl.pressed) sl.value = Number(launcher.value(key)) }
    Component.onCompleted: refresh()
    Connections { target: launcher; function onRevisionChanged() { lv.refresh() } }
    Slider {
        id: sl
        Layout.fillWidth: true
        implicitHeight: 34
        from: lv.from; to: lv.to; stepSize: lv.step
        onPressedChanged: if (!pressed) launcher.setValue(lv.key, value)
        onMoved: if (!pressed) launcher.setValue(lv.key, value)
        background: Rectangle {
            x: sl.leftPadding
            y: sl.topPadding + sl.availableHeight / 2 - 2
            width: sl.availableWidth
            height: 4
            radius: 2
            color: Theme.line
            Rectangle { width: sl.visualPosition * parent.width; height: 4; radius: 2; color: Theme.accent }
        }
        handle: Rectangle {
            x: sl.leftPadding + sl.visualPosition * (sl.availableWidth - width)
            y: sl.topPadding + sl.availableHeight / 2 - 8
            width: 16; height: 16; radius: 8
            color: Theme.text
            border.color: sl.activeFocus ? Theme.accent : "transparent"
            border.width: 2
        }
    }
    Text { text: sl.value.toFixed(lv.decimals) + lv.unit; color: Theme.dim; font.pixelSize: 12; Layout.preferredWidth: 54; horizontalAlignment: Text.AlignRight }
}

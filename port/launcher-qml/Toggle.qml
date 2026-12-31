import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// an on/off setting
Switch {
    id: sw
    property string key
    opacity: enabled ? 1 : 0.4
    function refresh() { if (key !== "") checked = launcher.value(key) === true }
    Component.onCompleted: refresh()
    Connections { target: launcher; function onRevisionChanged() { sw.refresh() } }
    onToggled: if (key !== "") launcher.setValue(key, checked)
    implicitHeight: 34
    leftPadding: 0; rightPadding: 0
    indicator: Rectangle {
        implicitWidth: 40
        implicitHeight: 22
        x: sw.width - width
        y: (sw.height - height) / 2
        radius: 11
        color: sw.checked ? Theme.accent : Theme.bg
        border.color: sw.checked || sw.activeFocus ? Theme.accent : Theme.line
        Behavior on color { ColorAnimation { duration: 150 } }
        Rectangle {
            width: 16; height: 16; radius: 8
            y: 3
            x: sw.checked ? parent.width - width - 3 : 3
            color: sw.checked ? Theme.bg : Theme.dim
            Behavior on x { NumberAnimation { duration: 150; easing.type: Easing.OutCubic } }
        }
    }
    contentItem: Text {
        text: sw.text
        color: Theme.dim
        font.pixelSize: 13
        verticalAlignment: Text.AlignVCenter
        rightPadding: 50
    }
}

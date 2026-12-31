import QtQuick
import QtQuick.Controls

TextField {
    id: f
    implicitHeight: 34
    color: Theme.text; font.pixelSize: 13; leftPadding: 12; selectByMouse: true
    placeholderTextColor: Theme.faint
    background: Rectangle { radius: 8; color: Theme.bg; border.color: f.activeFocus ? Theme.accent : Theme.line }
}

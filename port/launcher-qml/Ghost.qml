import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// a quiet button
Button {
    id: gb
    opacity: enabled ? 1 : 0.45
    implicitWidth: Math.max(72, contentItem.implicitWidth + 28)
    implicitHeight: 32
    contentItem: Text { text: gb.text; color: Theme.text; font.pixelSize: 12; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
    background: Rectangle { radius: 8; color: gb.hovered ? Theme.raised : "transparent"; border.color: gb.activeFocus ? Theme.accent : Theme.line }
}

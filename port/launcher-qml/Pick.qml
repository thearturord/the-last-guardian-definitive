import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// a drop-down list for one setting
ComboBox {
    id: cb
    property string key
    property var opts: { launcher.revision; return launcher.options(key) }   // re-read when a setting it depends on changes
    model: opts.map(o => o[1])
    currentIndex: { launcher.revision; return Math.max(0, opts.findIndex(o => o[0] === String(launcher.value(key)))) }
    onActivated: (i) => launcher.setValue(key, opts[i][0])
    implicitHeight: 34
    font.pixelSize: 13
    background: Rectangle {
        radius: 8
        color: Theme.bg
        border.color: cb.activeFocus || cb.hovered ? Theme.accent : Theme.line
        Behavior on border.color { ColorAnimation { duration: 120 } }
    }
    contentItem: Text {
        leftPadding: 12
        rightPadding: 28
        text: cb.displayText
        color: Theme.text
        font: cb.font
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
    }
    indicator: Text {
        text: "▾"
        color: Theme.dim
        font.pixelSize: 12
        anchors.right: parent.right
        anchors.rightMargin: 12
        anchors.verticalCenter: parent.verticalCenter
    }
    popup: Popup {
        y: cb.height + 4
        width: cb.width
        padding: 4
        implicitHeight: Math.min(contentItem.implicitHeight + 8, 320)
        background: Rectangle { radius: 8; color: Theme.raised; border.color: Theme.line }
        contentItem: ListView {
            clip: true
            implicitHeight: contentHeight
            model: cb.popup.visible ? cb.delegateModel : null
            currentIndex: cb.highlightedIndex
            ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
        }
        enter: Transition { NumberAnimation { property: "opacity"; from: 0; to: 1; duration: 120 } }
    }
    delegate: ItemDelegate {
        id: d
        required property int index
        required property string modelData
        width: cb.width - 8
        height: 32
        highlighted: cb.highlightedIndex === d.index
        contentItem: Text {
            text: d.modelData
            color: d.index === cb.currentIndex ? Theme.accent : Theme.text
            font.pixelSize: 13
            elide: Text.ElideRight
            verticalAlignment: Text.AlignVCenter
        }
        background: Rectangle { radius: 6; color: d.highlighted ? Theme.line : "transparent" }
    }
}

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// a drop-down list for one setting
ComboBox {
    id: cb
    property string key
    property alias listOpen: list_.visible
    property var opts: { launcher.revision; return launcher.options(key) }   // re-read when a setting it depends on changes
    model: opts.map(o => o[1])
    currentIndex: { launcher.revision; return Math.max(0, opts.findIndex(o => o[0] === String(launcher.value(key)))) }
    // an option may carry [value, label, usable, why not, a few words]: a greyed one cannot be picked and says why beside its name
    function usable(i) { return i >= 0 && i < opts.length && (opts[i].length < 3 || opts[i][2]) }
    function back() { currentIndex = Qt.binding(() => { launcher.revision; return Math.max(0, opts.findIndex(o => o[0] === String(launcher.value(key)))) }) }
    onActivated: (i) => { if (usable(i)) launcher.setValue(key, opts[i][0]); else back() }
    opacity: enabled ? 1 : 0.45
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
        id: list_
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
        readonly property var option: cb.opts[d.index] || []
        readonly property bool usable: cb.usable(d.index)
        enabled: usable
        contentItem: Item {
            Text {
                anchors.left: parent.left; anchors.right: few.left; anchors.rightMargin: few.text !== "" ? 10 : 0; anchors.verticalCenter: parent.verticalCenter
                text: d.modelData
                color: !d.usable ? Theme.faint : d.index === cb.currentIndex ? Theme.accent : Theme.text
                font.pixelSize: 13
                elide: Text.ElideRight
            }
            Text { id: few; anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: d.option.length > 4 ? d.option[4] : ""; color: d.usable ? Theme.dim : Theme.faint; font.pixelSize: 11 }
        }
        background: Rectangle { radius: 6; color: d.highlighted ? Theme.line : "transparent" }
    }
}

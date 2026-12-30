import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// one setting (a row of rows.py): its name, its control, what it costs
Item {
    id: line
    property var r: ({})
    property bool changed: false            // not what the preset set
    property bool showCost: true
    property int labelWidth: start ? 100 : 190
    property bool start: false              // on the start screen: narrow
    property string group: ""               // shown while searching
    signal told(var row)                    // hovered or focused: the page explains it
    signal opened(string page)
    signal chooseFolder()
    property int rev: launcher.revision
    readonly property bool shown: rev >= 0 && launcher.rowShown(r.when || "")
    visible: shown
    Layout.fillWidth: true
    implicitHeight: shown ? Math.max(r.kind === "folder" ? 52 : start ? 46 : 43, name.implicitHeight + 10) : 0
    enabled: rev >= 0 && launcher.rowUsable(r.when || "")

    HoverHandler { onHoveredChanged: if (hovered) line.told(line.r) }
    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: Theme.line }

    Column {
        id: name
        width: line.labelWidth
        anchors.verticalCenter: parent.verticalCenter
        spacing: 1
        Row {
            spacing: 7
            Rectangle { visible: line.changed; width: 6; height: 6; radius: 3; color: Theme.accent; anchors.verticalCenter: parent.verticalCenter }
            Text {
                text: line.r.label || ""
                width: line.labelWidth - (line.changed ? 13 : 0) - 8
                color: line.enabled ? Theme.text : Theme.faint
                font.pixelSize: 13
                wrapMode: Text.Wrap; maximumLineCount: 2; elide: Text.ElideRight
            }
        }
        Text { visible: line.group !== ""; text: line.group; color: Theme.faint; font.pixelSize: 10 }
    }

    Loader {
        id: control
        anchors.left: name.right
        anchors.right: line.showCost ? costBox.left : parent.right
        anchors.rightMargin: line.showCost ? 18 : 0
        anchors.verticalCenter: parent.verticalCenter
        sourceComponent: ({ seg: segC, pick: pickC, toggle: toggleC, slider: levelC, action: actionC, folder: folderC })[line.r.kind] || null
        onLoaded: if (item && item.activeFocusChanged) item.activeFocusChanged.connect(() => { if (item && item.activeFocus) line.told(line.r) })
    }
    Item {
        id: costBox
        visible: line.showCost
        width: line.showCost ? 132 : 0
        height: parent.height
        anchors.right: parent.right
        Cost {
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            kind: line.r.cost || ""; dots: line.r.dots || 0; note: line.r.note || ""
        }
    }

    Component { id: segC; Seg { key: line.r.key } }
    Component { id: pickC; Pick { key: line.r.key } }
    Component { id: toggleC; Item { implicitHeight: 34; Toggle { key: line.r.key; width: 40; anchors.right: line.start ? parent.right : undefined } } }
    Component { id: levelC; Level { key: line.r.key; from: line.r.lo; to: line.r.hi; step: line.r.step; unit: line.r.unit; decimals: line.r.decimals } }
    Component { id: actionC; Item { implicitHeight: 34; Ghost { text: line.r.button; onClicked: line.opened(line.r.key.slice(5)) } } }
    Component {
        id: folderC
        RowLayout {
            spacing: 10
            Text { text: line.rev >= 0 ? String(launcher.value("game_dir")) || "Not chosen yet" : ""; color: Theme.dim; font.pixelSize: 11; elide: Text.ElideLeft; Layout.fillWidth: true }
            Ghost { text: "Browse…"; onClicked: line.chooseFolder() }
        }
    }
}

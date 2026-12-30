import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// what everyone sees: five presets, the few settings that matter, Play
Item {
    id: page
    signal tweak()
    signal merge()
    signal chooseUpdate()
    signal chooseFolder()
    property int rev: launcher.revision
    property var presets: rev >= 0 ? launcher.presets() : []
    property string current: rev >= 0 ? launcher.preset() : ""
    property var changes: rev >= 0 ? launcher.changedRows() : []
    readonly property var shown: presets.find(p => p.id === current)

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        Flickable {
            id: flick
            Layout.fillWidth: true
            Layout.fillHeight: true
            contentHeight: col.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            clip: true
            ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

            ColumnLayout {
                id: col
                width: flick.width
                spacing: 0

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 6
                    Repeater {
                        model: page.presets
                        delegate: Rectangle {
                            id: card
                            required property var modelData
                            readonly property bool on: page.current === modelData.id
                            objectName: "preset_" + modelData.id
                            Layout.fillWidth: true
                            implicitHeight: 47
                            radius: 9
                            color: on ? Theme.raised : cardMouse.containsMouse ? "#1f1f22" : Theme.bg
                            border.color: on || activeFocus ? Theme.accent : Theme.line
                            activeFocusOnTab: true
                            Behavior on color { ColorAnimation { duration: 120 } }
                            Keys.onReturnPressed: launcher.pickPreset(modelData.id)
                            Keys.onSpacePressed: launcher.pickPreset(modelData.id)
                            Accessible.role: Accessible.RadioButton
                            Accessible.name: modelData.name
                            Accessible.checked: on
                            Column {
                                anchors.left: parent.left; anchors.leftMargin: 14
                                anchors.right: badge.left; anchors.rightMargin: 8
                                anchors.verticalCenter: parent.verticalCenter
                                spacing: 2
                                Text { text: card.modelData.name; color: card.on ? Theme.accent : Theme.text; font.pixelSize: 14; font.weight: Font.Medium }
                                Text { text: card.modelData.what; color: Theme.dim; font.pixelSize: 11; width: parent.width; elide: Text.ElideRight }
                            }
                            Text {
                                id: badge
                                anchors.right: parent.right; anchors.rightMargin: 14
                                anchors.verticalCenter: parent.verticalCenter
                                width: visible ? implicitWidth : 0
                                visible: card.modelData.best
                                text: "Best for your PC"
                                color: Theme.free
                                font.pixelSize: 11
                            }
                            MouseArea { id: cardMouse; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                        onClicked: { launcher.pickPreset(card.modelData.id); card.forceActiveFocus() } }
                        }
                    }
                }

                // what the chosen preset asks for, compared with the others
                Item {
                    Layout.fillWidth: true
                    implicitHeight: 38
                    Row {
                        visible: page.shown !== undefined
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 18
                        Cost { kind: "gpu"; dots: page.shown ? page.shown.gpu : 0; of: 4 }
                        Cost { kind: "cpu"; dots: page.shown ? page.shown.cpu : 0; of: 4 }
                        Row {
                            spacing: 6
                            Text { text: "Look"; color: Theme.free; font.pixelSize: 11; anchors.verticalCenter: parent.verticalCenter }
                            Row {
                                spacing: 3; anchors.verticalCenter: parent.verticalCenter
                                Repeater { model: 4; delegate: Rectangle { required property int index; width: 6; height: 6; radius: 3
                                    color: page.shown && index < page.shown.look ? Theme.free : "transparent"; border.color: Theme.free; opacity: page.shown && index < page.shown.look ? 1 : 0.5 } }
                            }
                        }
                        HoverHandler { id: loadHover }
                        ToolTip.visible: loadHover.hovered; ToolTip.delay: 300
                        ToolTip.text: "Compared with the other presets"
                    }
                    Text { visible: page.shown === undefined; anchors.verticalCenter: parent.verticalCenter; text: "Your own settings. Pick a preset to start fresh."; color: Theme.dim; font.pixelSize: 11 }
                }
                Rectangle { Layout.fillWidth: true; implicitHeight: 1; color: Theme.line }

                Repeater {
                    model: launcher.rows("start")
                    delegate: SettingLine {
                        required property var modelData
                        r: modelData
                        showCost: false
                        start: true
                        changed: page.changes.indexOf(modelData.key) >= 0
                    }
                }

                Item {
                    id: tweakRow
                    objectName: "tweakRow"
                    Layout.fillWidth: true
                    implicitHeight: 48
                    activeFocusOnTab: true
                    Keys.onReturnPressed: page.tweak()
                    Keys.onSpacePressed: page.tweak()
                    Keys.onRightPressed: page.tweak()
                    Accessible.role: Accessible.Button
                    Accessible.name: "Tweak settings"
                    Rectangle {
                        anchors.fill: parent; anchors.leftMargin: -10; anchors.rightMargin: -10; anchors.topMargin: 4; anchors.bottomMargin: 4
                        radius: 8
                        color: tweakMouse.containsMouse ? Theme.raised : "transparent"
                        border.color: tweakRow.activeFocus ? Theme.accent : "transparent"
                    }
                    Text { text: "Tweak settings"; color: Theme.text; font.pixelSize: 13; anchors.verticalCenter: parent.verticalCenter }
                    Row {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                        Text { visible: page.changes.length > 0; text: page.shown ? page.shown.name + ", " + page.changes.length + (page.changes.length === 1 ? " change" : " changes") : ""
                               color: Theme.accent; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter }
                        Text { text: "›"; color: Theme.dim; font.pixelSize: 22; anchors.verticalCenter: parent.verticalCenter }
                    }
                    MouseArea { id: tweakMouse; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: page.tweak() }
                }
            }
        }

        Problems { onMerge: page.merge(); onChooseUpdate: page.chooseUpdate(); onChooseFolder: page.chooseFolder() }
        Ghost { visible: String(launcher.revision >= 0 ? launcher.value("game_dir") : "") === ""; Layout.fillWidth: true; Layout.topMargin: 12; text: "Choose the game folder…"; onClicked: page.chooseFolder() }

        Button {
            id: play
            objectName: "play"
            Layout.fillWidth: true
            Layout.topMargin: 14
            implicitHeight: 54
            enabled: !launcher.busy && !launcher.hasErrors
            text: launcher.busy ? (launcher.status === "Playing" ? "Playing" : "Starting…") : "Play"
            focus: true
            contentItem: Text { text: play.text; color: Theme.bg; font.pixelSize: 17; font.weight: Font.Medium; font.letterSpacing: 1
                                horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
            background: Rectangle {
                radius: 10
                opacity: play.enabled ? 1 : 0.55
                color: play.down ? Qt.darker(Theme.accent, 1.15) : (play.hovered || play.activeFocus ? Qt.lighter(Theme.accent, 1.07) : Theme.accent)
                Behavior on color { ColorAnimation { duration: 120 } }
            }
            onClicked: launcher.play()
        }
        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: 10
            Text { objectName: "statusText"; text: launcher.status; color: launcher.status === "Ready" ? Theme.faint : Theme.accent; font.pixelSize: 11; Layout.fillWidth: true; elide: Text.ElideRight
                   Layout.minimumWidth: 0 }
            Text {
                visible: tools.update !== ""
                text: "New version " + tools.update; color: Theme.accent; font.pixelSize: 11; font.underline: true
                MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: tools.openUpdate() }
            }
        }
    }
}

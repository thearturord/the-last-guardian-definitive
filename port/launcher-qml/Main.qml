import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Dialogs

// the window: the game's engravings on the left, the settings on the right. Three levels: the start screen, Tweak (wider), a page of its own
ApplicationWindow {
    id: win
    width: 1180
    height: 700
    minimumWidth: 960
    minimumHeight: 600
    visible: true
    title: "The Last Guardian"
    color: Theme.bg

    property int level: 0               // 0 start, 1 tweak, 2 a page
    property string sub: ""             // buttons, presets, saves, music, trophies, help, benchmark
    function openSub(name) { sub = name; tools.enter(name); level = 2 }
    function back() { if (level === 2) { level = 1; sub = "" } else level = 0 }

    Shortcut { sequence: "Esc"; enabled: win.level > 0 && buttons.waiting === ""; onActivated: if (win.level !== 1 || !tweakPage.clearSearch()) win.back() }
    onClosing: { tools.shutdown(); buttons.stop(); Qt.quit() }

    // away while playing, back afterwards (Game: This launcher)
    Timer { interval: 2000; running: launcher.status === "Playing" && launcher.value("close_on_play") === true && win.visible; onTriggered: win.hide() }
    Connections { target: launcher; function onBusyChanged() { if (!launcher.busy && !win.visible) { if (launcher.value("reopen_launcher") === true) { win.show(); win.requestActivate() } else Qt.quit() } } }

    FolderDialog { id: folderDialog; title: "The game folder (CUSA03627, with eboot.bin)"; onAccepted: launcher.setGameFolder(selectedFolder) }
    FolderDialog { id: updateDialog; title: "The update 01.03 folder (with trico_bootp.psarc)"; onAccepted: launcher.chooseUpdateFolder(selectedFolder) }
    MergeConfirm { id: mergeConfirm }
    MissingFiles { id: missingFiles }
    Connections { target: launcher; function onFilesAsked() { missingFiles.open() } }

    RowLayout {
        anchors.fill: parent
        spacing: 0
        ColumnLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 0
            Art { Layout.fillWidth: true; Layout.fillHeight: true }
            PresetBar {     // the five presets, only on the start screen
                Layout.fillWidth: true
                Layout.preferredHeight: win.level === 0 ? implicitHeight : 0
                enabled: win.level === 0
                Behavior on Layout.preferredHeight { NumberAnimation { duration: 260; easing.type: Easing.OutCubic } }
            }
        }
        Rectangle { Layout.fillHeight: true; Layout.preferredWidth: 1; color: Theme.line }
        Rectangle {
            id: panel
            Layout.preferredWidth: win.level === 0 ? 410 : Math.min(860, win.width - 200)
            Layout.fillHeight: true
            color: Theme.panel
            clip: true
            Behavior on Layout.preferredWidth { NumberAnimation { duration: 260; easing.type: Easing.OutCubic } }

            StartPage {
                anchors.fill: parent; anchors.margins: 28; anchors.topMargin: 22; anchors.bottomMargin: 18
                visible: opacity > 0
                opacity: win.level === 0 ? 1 : 0
                Behavior on opacity { NumberAnimation { duration: 180 } }
                onTweak: win.level = 1
                onMerge: mergeConfirm.open()
                onChooseUpdate: updateDialog.open()
                onChooseFolder: folderDialog.open()
            }
            TweakPage {
                id: tweakPage
                objectName: "tweakPage"
                anchors.fill: parent; anchors.margins: 28; anchors.topMargin: 16; anchors.bottomMargin: 18
                visible: opacity > 0
                opacity: win.level === 1 ? 1 : 0
                Behavior on opacity { NumberAnimation { duration: 180 } }
                onBack: win.back()
                onOpened: (name) => win.openSub(name)
                onChooseFolder: folderDialog.open()
            }
            Loader {
                id: pageLoader
                anchors.fill: parent; anchors.margins: 28; anchors.topMargin: 16; anchors.bottomMargin: 18
                active: win.level === 2
                source: win.level === 2 ? ({ buttons: "ButtonsPage.qml", presets: "PresetsPage.qml", saves: "SavesPage.qml", music: "MusicPage.qml", trophies: "TrophiesPage.qml",
                                             help: "HelpPage.qml", benchmark: "BenchmarkPage.qml" })[win.sub] || "" : ""
                focus: true
                Connections { target: pageLoader.item; ignoreUnknownSignals: true; function onBack() { win.back() } }
            }
        }
    }
}

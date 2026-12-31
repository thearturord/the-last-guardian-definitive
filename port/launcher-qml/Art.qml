import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// the art: the game's loading engravings on their paper, read from the player's own game (gameart.py); nothing ships
Rectangle {
    id: art
    Layout.fillWidth: true
    Layout.fillHeight: true
    color: Theme.paper
    clip: true

    // The game's loading screen ("ContinueLoading", OverlayScreen_TickBody in the game's code), redone here:
    // the pictures in a shuffled order (a new shuffle never starts with the one on screen), each on screen 8 - c s
    // (c random in -1.5..1.5), the next one fading in over it linearly in 2 s while both keep moving; about half
    // stand still, the others take one of six moves driven by p = t / 8 (rotate, zoom, pan; constants from the code).
    property var pics: launcher.pictures
    property var papers: launcher.papers
    property var order: []
    property int pos: -1
    property bool useA: true
    readonly property real fadeS: 2.0

    function rnd() { return 2 * Math.random() - 1 }          // -1..1, as the game's rand() use
    function shuffled(keepFirst) {
        var o = []
        for (var i = 0; i < pics.length; i++) o.push(i)
        if (keepFirst >= 0) { o[keepFirst] = 0; o[0] = keepFirst }
        for (var j = keepFirst >= 0 ? 1 : 0; j < o.length; j++) {
            var lo = keepFirst >= 0 ? 1 : 0
            var k = lo + Math.floor(Math.random() * (o.length - lo))
            var t = o[j]; o[j] = o[k]; o[k] = t
        }
        return o
    }
    function next() {
        if (pics.length === 0) return
        var first = pos < 0
        if (first) { order = shuffled(-1); pos = 0 }
        else if (pos + 1 >= order.length) { order = shuffled(order[pos]); pos = order.length > 1 ? 1 : 0 }
        else pos++
        var index = order[pos]
        var incoming = useA ? plateA : plateB, outgoing = useA ? plateB : plateA
        useA = !useA
        incoming.show(pics[index], papers[index] || Theme.paper, first, outgoing)
    }
    onPicsChanged: { pos = -1; plateA.stop(); plateB.stop(); next() }

    component Plate: Item {
        id: plate
        width: 1920; height: 1080
        opacity: 0
        property real p: 0                  // t / 8
        property real life: 8
        property int mode: -1
        property real r0: 0
        property real r1: 0
        property real k: 0.1
        property color paper: Theme.paper
        property Item under: null           // the picture this one fades in over (hidden once the fade is done)
        property bool pending: false
        property bool first: false

        function show(src, paperColor, isFirst, previous) {
            stop()
            var c = 1.5 * art.rnd()
            life = 8 - c
            r0 = art.rnd(); r1 = art.rnd()
            mode = Math.floor(6 * r0)
            k = 2 * Math.random() - 1; if (Math.abs(k) < 0.1) k = 0.1
            paper = paperColor; under = previous; first = isFirst
            z = 2; if (previous) previous.z = 1
            pending = true; picture.source = src
            if (picture.status === Image.Ready) start()
        }
        function start() {
            pending = false; p = 0
            opacity = first ? 1 : 0
            if (!first) fadeIn.restart()
            move.duration = life * 1000; move.to = life / 8; move.restart()
            handOver.interval = (life - art.fadeS) * 1000; handOver.restart()
        }
        function stop() { fadeIn.stop(); move.stop(); handOver.stop(); opacity = 0; pending = false }

        // the moves, in the 1920x1080 screen space; points the code gives from the centre (y up) converted to it
        readonly property real angle: mode === 0 ? -5 + 10 * p
                                     : mode === 1 ? (1 - 2 * p) * 5
                                     : mode === 2 ? 5 * p - 4
                                     : mode === 3 ? 5
                                     : mode === 4 ? (r0 - 0.5) * 60 + (-5 * k + 15 * k * p) : 0
        readonly property point pivot: mode === 0 ? Qt.point(0, 0) : mode === 2 ? Qt.point(1520, 700) : Qt.point(960, 540)
        readonly property real zoom: mode === 1 ? 1.2 - 0.2 * p
                                    : mode === 2 ? 1.3 - 0.2 * p
                                    : mode === 3 ? 1.1
                                    : mode === 4 ? 1.2 - 0.2 * p
                                    : mode === 5 ? (k <= 0 ? 1 + 0.3 * k - 0.3 * k * p : 1 + 0.5 * k * p) : 1
        readonly property point zoomAt: mode === 5 ? Qt.point(r0 * 1920, Math.abs(r1) * 1080) : Qt.point(960, 540)
        readonly property real pan: mode === 3 ? 500 * p - 250 : mode === 4 ? (r1 < 0 ? -1 : 1) * (500 * p - 250) : 0

        transform: [
            Translate { y: plate.pan },
            Rotation { origin.x: plate.pivot.x; origin.y: plate.pivot.y; angle: plate.angle },
            Scale { origin.x: plate.zoomAt.x; origin.y: plate.zoomAt.y; xScale: plate.zoom; yScale: plate.zoom }
        ]
        Rectangle {   // the game's paper around the picture (its top-left colour), moving with it
            x: -2 * 1920; y: -2 * 1080; width: 5 * 1920; height: 5 * 1080; color: plate.paper
        }
        Image {
            id: picture
            anchors.fill: parent
            sourceSize.width: 1920
            asynchronous: true; smooth: true; mipmap: true
            onStatusChanged: if (status === Image.Ready && plate.pending) plate.start()
        }
        NumberAnimation { id: fadeIn; target: plate; property: "opacity"; from: 0; to: 1; duration: art.fadeS * 1000
                          onFinished: if (plate.under) plate.under.stop() }
        NumberAnimation { id: move; target: plate; property: "p"; from: 0 }
        Timer { id: handOver; onTriggered: art.next() }
    }

    Item {   // the game's 1920x1080 screen, scaled to the panel above the title
        id: screen1080
        width: 1920; height: 1080
        readonly property real fit: Math.min(art.width / 1920, (art.height - 120) / 1080)
        x: (art.width - 1920) / 2; y: (art.height - 120 - 1080) / 2
        scale: fit
        Plate { id: plateA }
        Plate { id: plateB }
    }
    Image {   // the loading screen's vignette (holemask_op_cl, mirrored into the four corners)
        anchors.fill: parent
        source: launcher.mask
        visible: source != ""
        fillMode: Image.Stretch
        smooth: true
    }

    Column {
        opacity: art.width > 520 ? 1 : 0        // no room for the title beside the wide settings
        Behavior on opacity { NumberAnimation { duration: 160 } }
        anchors.left: parent.left
        anchors.bottom: parent.bottom
        anchors.margins: 40
        spacing: 10
        // over the vignette's dark corner the title is white, as in the game; on plain paper it is ink
        readonly property bool dark: launcher.mask !== ""
        readonly property color fg: dark ? "#ecebe6" : Theme.ink
        Image {
            visible: launcher.logo !== ""
            source: parent.dark ? launcher.logo : launcher.logoInk
            width: 420; height: 420 * implicitHeight / Math.max(1, implicitWidth)
            fillMode: Image.PreserveAspectFit; smooth: true; mipmap: true
        }
        Text {   // no game folder yet: the title as text (the logo is the game's own picture)
            visible: launcher.logo === ""
            text: "The Last Guardian"; color: parent.fg
            font.family: typeof titleFont !== "undefined" ? titleFont : "Georgia"
            font.pixelSize: 58; font.weight: Font.Light; font.letterSpacing: 0.5
        }
        Text { text: launcher.value("last_save"); color: parent.fg; opacity: 0.75; font.pixelSize: 14 }
    }
}

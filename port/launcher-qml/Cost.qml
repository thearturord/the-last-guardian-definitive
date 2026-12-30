import QtQuick

// what a setting costs: a word and up to three dots. Only measured settings have dots (rows.py)
Row {
    id: cost
    property string kind: ""        // gpu, cpu, both, free, open, memory, ''
    property int dots: 0
    property string note: ""
    property int of: 3
    readonly property color tint: kind === "gpu" || kind === "memory" ? Theme.gpu : kind === "cpu" ? Theme.cpu : kind === "free" ? Theme.free : Theme.dim
    readonly property string word: ({ gpu: "Graphics card", cpu: "Processor", both: "Whole PC", free: "Free", open: "Not measured", memory: "Video memory" })[kind] || ""
    spacing: 6
    Text {
        text: cost.word || cost.note
        color: cost.kind === "open" ? Theme.faint : cost.kind === "" ? Theme.dim : cost.kind === "both" ? Theme.text : cost.tint
        font.pixelSize: 11
        anchors.verticalCenter: parent.verticalCenter
    }
    Row {
        visible: cost.dots > 0
        spacing: 3
        anchors.verticalCenter: parent.verticalCenter
        Repeater {
            model: cost.dots > 0 ? cost.of : 0
            delegate: Rectangle {
                required property int index
                width: 6; height: 6; radius: 3
                color: index < cost.dots ? (cost.kind === "both" ? Theme.text : cost.tint) : "transparent"
                border.color: cost.kind === "both" ? Theme.text : cost.tint
                border.width: 1
                opacity: index < cost.dots ? 1 : 0.5
            }
        }
    }
}

"""shots.py: main.py --shots DIR: a picture of every view, without clicking. Nothing is written but the pictures, and the game is never started."""
from PySide6.QtCore import QObject, QTimer

PAUSE = 700      # ms for a view to settle (the panel slides, the lists fill)


def pc_steps(window, launcher, pages):
    tweak, dev = window.findChild(QObject, "tweakPage"), window.findChild(QObject, "devSwitch")

    def group(name, folds=(), told=""):
        window.setProperty("level", 1); window.setProperty("sub", ""); tweak.setProperty("group", name)
        tweak.setProperty("open", {f"{name}/{f}": True for f in folds})
        if told:
            tweak.setProperty("told", next(r for r in launcher.rows(name) if r["key"] == told))

    def end():
        flick = window.findChild(QObject, "tweakFlick")
        flick.setProperty("contentY", max(0, flick.property("contentHeight") - flick.property("height")))

    def search(words):
        window.findChild(QObject, "search").setProperty("text", words)

    def small():
        search(""); window.setProperty("level", 0); window.setWidth(960); window.setHeight(600)

    def upscalers(show):      # the list of upscalers, open
        def walk(item):
            yield item
            for child in item.childItems():
                yield from walk(child)
        pick = next(i for i in walk(window.contentItem()) if i.property("key") == "upscaler" and i.property("listOpen") is not None)
        pick.setProperty("listOpen", show)

    def files(show):
        window.findChild(QObject, "missingFiles").setProperty("visible", show)

    return [("start", lambda: None), ("start-upscaler", lambda: upscalers(True)), ("start-files", lambda: (upscalers(False), files(True))),
            ("display", lambda: (files(False), group("display", told="engine_preset"))), ("display-end", end),
            ("graphics", lambda: group("graphics")), ("graphics-open", lambda: group("graphics", ["Shadows/Fine sliders", "Light and fog/Fine sliders"])),
            ("graphics-end", end), ("sound", lambda: group("sound")), ("controls", lambda: group("controls")),
            ("interface", lambda: group("interface", ["FPS display/What it shows"])), ("game", lambda: group("game")), ("game-end", end),
            ("search", lambda: search("shadow")),
            ("developer", lambda: (search(""), dev.setProperty("checked", True), group("developer"))),
            ("start-small", small)]


def deck_steps(window, launcher, pages):
    def group(name, at):
        window.setProperty("sub", ""); window.setProperty("level", 1); window.setProperty("group", name)
        window.findChild(QObject, "deckTweak").setProperty("at", at)

    def open_folds(name, *folds):
        window.findChild(QObject, "deckTweak").setProperty("open", {f"{name}/{f}": True for f in folds})

    def page(name):
        window.setProperty("level", 1); window.setProperty("sub", "")
        pages.enter(name); window.setProperty("sub", name); window.setProperty("level", 2)

    def start(at):
        window.setProperty("level", 0); window.findChild(QObject, "deckStart").setProperty("at", at)

    return [("start", lambda: None), ("start-preset", lambda: start("preset_laptop")), ("start-quick", lambda: start("q:upscaler")),
            ("display", lambda: group("display", "engine_preset")),
            ("display-fold", lambda: (open_folds("display", "Frame rate/More"), group("display", "fps_limit"))),
            ("graphics", lambda: group("graphics", "shadow_scale")), ("sound", lambda: group("sound", "audio_device")),
            ("controls", lambda: group("controls", "stick_deadzone")), ("interface", lambda: group("interface", "show_fps")),
            ("game", lambda: group("game", "game_dir")), ("game-end", lambda: group("game", "dev")),
            ("developer", lambda: (window.setProperty("developer", True), group("developer", "renderer"))),
            *[(f"page-{name}", lambda name=name: page(name)) for name in ("buttons", "presets", "saves", "music", "trophies", "help", "benchmark")]]


def take(app, window, launcher, pages, out):
    out.mkdir(parents=True, exist_ok=True)
    steps = (deck_steps if launcher.deck else pc_steps)(window, launcher, pages)

    def step(i=0):
        if i == len(steps):
            app.quit(); return
        name, act = steps[i]; act()
        # grabbed twice: without a screen the page is only laid out when a picture is taken, and the controller's ring follows after that
        QTimer.singleShot(PAUSE, lambda: (window.grabWindow(), QTimer.singleShot(PAUSE // 2, lambda: save(name, i))))

    def save(name, i):
        window.grabWindow().save(str(out / f"{name}.png")); step(i + 1)
    QTimer.singleShot(6000, step)      # the game's pictures are read first

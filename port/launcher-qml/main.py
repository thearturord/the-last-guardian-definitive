# main.py : the new launcher (python main.py). Settings, Play and the developer tools work through the port's own launcher code (backend.py).
#   --shots DIR : saves pictures of every view and quits
#   packaged, two ways:
#     release: packaging/launcher.spec builds it as the beta launcher next to the Tk one, at the root of the release package
#              (out/ and scripts/ beside the exe, the port's Python frozen in): tlg_run treats it as the packaged launcher.
#     test:    launcher-qml/launcher.spec (build.cmd), dist\The Last Guardian\: runs the port folder of this checkout.
import sys
from pathlib import Path

import backend_paths  # noqa: E402  (finds the port; RELEASE: the exe sits in a release package)

PACKAGED = bool(getattr(sys, "frozen", False))
HERE = Path(getattr(sys, "_MEIPASS", Path(__file__).resolve().parent))
if PACKAGED and not backend_paths.RELEASE:
    # Test build: the port's modules read sys.frozen once at import and would then look for out/ and scripts/ next to the exe,
    # so the flag goes before any of them loads.
    sys.frozen = False

# Executable roles, as the Tk launcher's (tlg_launcher.main): the port runs its preparation scripts through the packaged launcher,
# and the in-game restart and the "Play" shortcut start the game through it. A release build is called "<exe> --script file",
# "<exe> --play"; the test build "<exe> file.py" (tlg_run then thinks it runs from source).
args = sys.argv[1:]
if PACKAGED and backend_paths.RELEASE and args[:1] in (["--script"], ["--play"], ["--clear-shader-cache"]):
    import tlg_run  # noqa: E402
    if args[0] == "--script":
        sys.exit(tlg_run.run_script(args[1:]) if len(args) > 1 else 2)
    sys.exit(tlg_run.main(args[1:] if args[0] == "--play" else args))
if PACKAGED and not backend_paths.RELEASE and args and args[0].endswith(".py"):
    import tlg_run  # noqa: E402
    sys.exit(tlg_run.run_script(args))

from PySide6.QtGui import QGuiApplication, QIcon  # noqa: E402
from PySide6.QtQml import QQmlApplicationEngine  # noqa: E402
from PySide6.QtQuickControls2 import QQuickStyle  # noqa: E402

app = QGuiApplication(sys.argv)
app.setApplicationName("The Last Guardian")
icon = HERE / "icon" / "mirror_feather_c_256.png"
if icon.exists():
    app.setWindowIcon(QIcon(str(icon)))
QQuickStyle.setStyle("Basic")      # the plain style, so every control can be drawn our way
# The title before a game folder is chosen (the game's own logo comes from its files): Cormorant Garamond, SIL OFL (fonts/OFL.txt)
from PySide6.QtGui import QFontDatabase  # noqa: E402
_font = QFontDatabase.addApplicationFont(str(HERE / "fonts" / "CormorantGaramond-wght.ttf"))
TITLE_FONT = (QFontDatabase.applicationFontFamilies(_font) or ["Georgia"])[0] if _font >= 0 else "Georgia"

if app.platformName() == "offscreen" and sys.platform == "win32":       # --shots and tests without a screen: that mode finds no system font by itself
    from PySide6.QtGui import QFont  # noqa: E402
    for name in ("segoeui.ttf", "seguisb.ttf", "seguisym.ttf"):
        QFontDatabase.addApplicationFont("C:/Windows/Fonts/" + name)
    app.setFont(QFont("Segoe UI"))

import backend  # noqa: E402  (after the application: it starts threads that emit Qt signals)
import buttons  # noqa: E402
import tools  # noqa: E402
launcher = backend.Launcher()
pages = tools.Tools(launcher)
pad = buttons.Buttons(launcher)
app.setQuitOnLastWindowClosed(False)      # the window hides while the game runs (Main.qml); closing it by hand quits, below
engine = QQmlApplicationEngine()
engine.rootContext().setContextProperty("tools", pages)
engine.rootContext().setContextProperty("buttons", pad)
engine.quit.connect(app.quit)
engine.rootContext().setContextProperty("launcher", launcher)
engine.rootContext().setContextProperty("titleFont", TITLE_FONT)
engine.load(str(HERE / "Main.qml"))
if not engine.rootObjects():
    sys.exit(1)

window = engine.rootObjects()[0]

if "--shots" in sys.argv:       # pictures of every view, for a look without clicking: --shots DIR
    from PySide6.QtCore import QObject, QTimer
    out = Path(sys.argv[sys.argv.index("--shots") + 1]); out.mkdir(parents=True, exist_ok=True)
    tweak = window.findChild(QObject, "tweakPage")
    dev = window.findChild(QObject, "devSwitch")

    def group(name, folds=()):
        window.setProperty("level", 1); tweak.setProperty("group", name)
        tweak.setProperty("open", {f"{name}/{f}": True for f in folds})

    def end():
        flick = window.findChild(QObject, "tweakFlick"); flick.setProperty("contentY", max(0, flick.property("contentHeight") - flick.property("height")))
    steps = [("start", lambda: None), ("picture", lambda: group("picture")), ("picture-fine", lambda: group("picture", ["Fine sliders"])), ("picture-end", end),
             ("smooth", lambda: (group("smooth", ["More"]), tweak.setProperty("told", next(r for r in launcher.rows("smooth") if r["key"] == "upscaler")))), ("screen", lambda: group("screen", ["What the FPS display shows"])), ("controls", lambda: group("controls")),
             ("extras", lambda: group("extras", ["This launcher"])), ("developer", lambda: (dev.setProperty("checked", True), group("developer", ["Video memory"]))),
             ("search", lambda: (group("picture"), window.findChild(QObject, "search").setProperty("text", "shadow"))),
             *[(f"page-{n}", lambda n=n: (pages.enter(n), window.setProperty("sub", n), window.setProperty("level", 2))) for n in ("buttons", "presets", "saves", "music", "trophies", "help", "benchmark")]]

    def step(i=0):
        if i == len(steps):
            app.quit(); return
        name, act = steps[i]; act()
        QTimer.singleShot(600, lambda: (window.grabWindow().save(str(out / f"{name}.png")), step(i + 1)))
    QTimer.singleShot(6000, step)
code = app.exec()
pages.shutdown(); pad.stop()
del window, engine      # the window goes before the launcher object it reads
sys.exit(code)

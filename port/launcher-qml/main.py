# main.py : the new launcher (python main.py). Settings, Play and the developer tools work through the port's own launcher code (backend.py).
#   --shots DIR : saves pictures of every view and quits
#   --deck / --no-deck : the Steam Deck's window (DeckMain.qml) or the PC's (Main.qml); without either it follows the machine (deck.py)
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
import deck  # noqa: E402
import deckpad  # noqa: E402
import tools  # noqa: E402
DECK = deck.is_deck(args)
launcher = backend.Launcher(deck=DECK, game_mode=DECK and deck.game_mode())
pages = tools.Tools(launcher)
pad = buttons.Buttons(launcher)
deck_pad = deckpad.DeckPad(pad, launcher) if DECK else None
app.setQuitOnLastWindowClosed(False)      # the window hides while the game runs; closing it by hand quits, below
engine = QQmlApplicationEngine()
engine.rootContext().setContextProperty("tools", pages)
engine.rootContext().setContextProperty("buttons", pad)
if DECK:
    engine.rootContext().setContextProperty("deckPad", deck_pad)
engine.quit.connect(app.quit)
engine.rootContext().setContextProperty("launcher", launcher)
engine.rootContext().setContextProperty("titleFont", TITLE_FONT)
engine.load(str(HERE / ("DeckMain.qml" if DECK else "Main.qml")))
if not engine.rootObjects():
    sys.exit(1)

window = engine.rootObjects()[0]

if DECK:
    deck_pad.start()
    if "--deck" not in args and "--shots" not in args:     # --deck alone: a 1280 x 800 window to try it on a PC
        window.showFullScreen()

if "--shots" in sys.argv:       # pictures of every view, for a look without clicking: --shots DIR
    import shots  # noqa: E402
    shots.take(app, window, launcher, pages, Path(sys.argv[sys.argv.index("--shots") + 1]))
code = app.exec()
pages.shutdown()
deck_pad.close() if deck_pad else pad.stop()
del window, engine      # the window goes before the launcher object it reads
sys.exit(code)

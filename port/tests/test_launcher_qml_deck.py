# SPDX-License-Identifier: GPL-2.0-or-later
"""The Steam Deck window of the new launcher, without a screen: everything with keys only, then with controller lines as tlg-pad-tool writes
them, and a few touches. The game is never started (Play is counted), the graphics card and the controller helper are made up, and settings,
tlg.ini and saves go into a temporary folder. Skipped where PySide6 is missing."""
import os
import queue
import shutil
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

from paths import ROOT
os.environ.setdefault('QT_QPA_PLATFORM', 'offscreen')
os.environ.setdefault('QT_QUICK_BACKEND', 'software')
try:
    from PySide6.QtCore import QObject, QPoint, QPointF, Qt, Slot
    from PySide6.QtGui import QGuiApplication
    from PySide6.QtQml import QQmlApplicationEngine
    from PySide6.QtQuickControls2 import QQuickStyle
    from PySide6.QtTest import QTest
except ImportError:
    raise unittest.SkipTest('PySide6 is not installed')

sys.path.insert(0, str(ROOT / 'launcher'))
sys.path.insert(0, str(ROOT / 'launcher-qml'))
import backend_paths  # noqa: E402,F401
import game_check  # noqa: E402
import gfxlogic  # noqa: E402
import pad_core  # noqa: E402
import tlg_run  # noqa: E402
import update_check  # noqa: E402
import backend  # noqa: E402
import buttons  # noqa: E402
import deckpad  # noqa: E402
import presets  # noqa: E402
import tools  # noqa: E402
import needs  # noqa: E402

GONE = {}     # needs.py part -> its missing files, as a test wants them

APP = QGuiApplication.instance() or QGuiApplication([])
QQuickStyle.setStyle('Basic')

A, B, X, Y, MENU, L1, R1, UP, DOWN, LEFT, RIGHT = (1 << n for n in (0, 1, 2, 3, 6, 9, 10, 11, 12, 13, 14))


class FakeTool:
    """pad_core.PadTool without the program: the tests write its lines."""
    made = []

    def __init__(self):
        self.lines, self.process, self.stopped = queue.Queue(), True, False
        FakeTool.made.append(self)
        for line in ('pads 1', 'pad 1\tgeneric\tdeck\t1\t1\tSteam Deck'):
            self.lines.put(line)
        self.state()

    def state(self, mask=0, lx=0, ly=0):
        self.lines.put(f'state 1 {mask:x} {lx} {ly} 0 0 0 0 0.000 0.000 0.000')

    def send(self, command):
        pass

    def stop(self):
        self.stopped, self.process = True, None


class CountingLauncher(backend.Launcher):
    played = 0

    @Slot()
    def play(self):
        self.played += 1


def items(item):
    yield item
    for child in item.childItems():
        yield from items(child)


def plain(value):
    return value.toVariant() if hasattr(value, 'toVariant') else value


class DeckWindowTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.folder = tempfile.mkdtemp(prefix='tlg-deck-')
        cls.patches = [mock.patch.dict(os.environ, {'APPDATA': cls.folder, 'XDG_CONFIG_HOME': cls.folder, 'TLG_USER_DIR': str(Path(cls.folder) / 'user')}),
                       mock.patch.object(tlg_run, 'gpu_list', lambda: [('Test card', 'integrated')]),
                       mock.patch.object(tlg_run, 'gpu_card', lambda settings=None: (0x1002, 0x163f, 'Test card')),
                       mock.patch.object(tlg_run, 'display_list', lambda: []), mock.patch.object(tlg_run, 'game_running', lambda: False),
                       mock.patch.object(tlg_run, 'launch', mock.Mock(side_effect=AssertionError('the game must not start'))),
                       mock.patch.object(tlg_run, 'open_external', mock.Mock()), mock.patch.object(pad_core, 'PadTool', FakeTool),
                       mock.patch.object(gfxlogic, 'detect_vram_mb', lambda name=None: 8192), mock.patch.object(update_check, 'check', lambda *_: None),
                       mock.patch.object(game_check, 'check', lambda *_: []), mock.patch.object(presets, 'DECK', True),
                       mock.patch.object(needs, 'missing', lambda part: GONE.get(part, []))]
        for p in cls.patches:
            p.start()
        FakeTool.made = []
        cls.launcher = CountingLauncher(deck=True, game_mode=True)
        cls.launcher.settings['game_dir'] = cls.folder
        cls.tools = tools.Tools(cls.launcher); cls.buttons = buttons.Buttons(cls.launcher)
        cls.pad = deckpad.DeckPad(cls.buttons, cls.launcher)
        cls.engine = QQmlApplicationEngine(); cls.warnings = []
        cls.engine.warnings.connect(lambda found: cls.warnings.extend(w.toString() for w in found))
        for name, value in (('launcher', cls.launcher), ('tools', cls.tools), ('buttons', cls.buttons), ('deckPad', cls.pad)):
            cls.engine.rootContext().setContextProperty(name, value)
        cls.engine.load(str(ROOT / 'launcher-qml' / 'DeckMain.qml'))
        cls.window = cls.engine.rootObjects()[0]
        cls.pad.start()
        cls.wait(lambda: cls.launcher.settings.get('launcher_preset'))
        cls.window.requestActivate()
        QTest.qWait(500)

    @classmethod
    def tearDownClass(cls):
        cls.tools.shutdown(); cls.pad.close()
        del cls.window, cls.engine
        QTest.qWait(50)
        for p in reversed(cls.patches):
            p.stop()
        shutil.rmtree(cls.folder, ignore_errors=True)

    # ------------------------------------------------------------------ helpers
    @staticmethod
    def wait(done, seconds=8):
        end = time.time() + seconds
        while not done() and time.time() < end:
            QTest.qWait(20)
        return done()

    def key(self, *names, times=1):
        for name in names * times:
            QTest.keyClick(self.window, getattr(Qt.Key, 'Key_' + name))
            QTest.qWait(8)

    def obj(self, name):
        found = self.window.findChild(QObject, name)
        self.assertIsNotNone(found, name)
        return found

    def at(self, screen):
        return self.obj(screen).property('at')

    def ini(self):
        return tlg_run.read_ini(tlg_run.user_dir() / 'tlg.ini')

    def home(self):
        self.window.setProperty('level', 0); self.window.setProperty('sub', ''); self.window.setProperty('group', 'display')
        self.obj('deckStart').setProperty('at', 'play'); self.launcher._set_busy(False); QTest.qWait(150)

    def go(self, wanted):
        """In the settings: down until the row or fold `wanted` has the focus."""
        tweak = self.obj('deckTweak')
        focused = lambda: (plain(tweak.property('focused')) or {}).get('id')    # noqa: E731
        self.key('Up', times=len(plain(tweak.property('stops'))))
        for _ in range(60):
            if focused() == wanted:
                return
            self.key('Down')
        self.fail(f'{wanted} is not in {tweak.property("group")}')

    def group(self, name):
        for _ in range(8):
            if self.window.property('group') == name:
                return
            self.key('PageDown')
        self.fail(name)

    def open_page(self, group, key):
        self.home(); self.key('Y'); self.group(group); self.go(key); self.key('Return')
        self.assertEqual((self.window.property('level'), self.window.property('sub')), (2, key[5:]))
        QTest.qWait(300)
        return self.obj('deckFocus')

    def current(self):
        return self.obj('deckFocus').property('current')

    def walk_to(self, test):
        """On a page: the arrows until the focused control passes `test`."""
        for keys in (['Up'] * 12, *([['Right'] * 4 + ['Left'] * 4 + ['Down']] * 14)):
            for name in keys:
                if self.current() is not None and test(self.current()):
                    return self.current()
                self.key(name)
        self.fail('no such control')

    def press_pad(self, mask=0, lx=0, ly=0, hold=90):
        tool = self.buttons.tool
        tool.state(mask, lx, ly); QTest.qWait(hold)
        tool.state(); QTest.qWait(90)

    def small_letters(self):
        """Words on the screen smaller than 12 pixels (the size on the Deck's screen)."""
        found = []
        for item in items(self.window.contentItem()):
            size = item.property('font') if item.isVisible() and item.property('text') and item.width() > 0 else None
            if size is None or not hasattr(size, 'pixelSize'):
                continue
            a, b = item.mapToScene(QPointF(0, 0)), item.mapToScene(QPointF(0, 100))
            if size.pixelSize() > 0 and size.pixelSize() * (b.y() - a.y()) / 100 < 12:
                found.append((item.property('text'), size.pixelSize()))
        return found

    # ------------------------------------------------------------------ keys
    def test_01_a_fresh_start(self):
        self.assertEqual((self.launcher.preset(), self.at('deckStart')), ('laptop', 'play'))
        s = self.launcher.settings
        self.assertEqual((s['resolution'], s['frame_rate'], s['display_mode'], self.launcher.value('upscaler')), ('1280x800', '30', 'Fullscreen', 'off'))
        self.assertEqual([p['name'] for p in self.launcher.presets()][0], 'Steam Deck')
        for group in ('start', 'developer', *(g[0] for g in self.launcher.groups())):
            self.assertFalse({r['key'] for r in self.launcher.rows(group)} & {'display_mode', 'monitor', 'gpu_id', 'reflex', 'mouse_enabled',
                             'mouse_sensitivity', 'mouse_invert_y', 'close_on_play', 'reopen_launcher', 'pad_guid'}, group)
        self.assertNotIn('dlss', [o[0] for o in self.launcher.options('upscaler')])
        self.assertNotIn('1', [o[0] for o in self.launcher.options('frame_generation')])
        before = self.launcher.played
        self.key('Return')
        self.assertEqual(self.launcher.played, before + 1)
        self.assertEqual(self.warnings, [])

    def test_02_presets_and_quick_settings(self):
        self.home()
        self.key('Down'); self.assertEqual(self.at('deckStart'), 'preset_laptop')
        self.key('Right', 'Return'); self.assertEqual(self.launcher.preset(), 'balanced')
        self.key('Right', 'Right', 'Return'); self.assertEqual((self.launcher.preset(), self.launcher.value('upscaler')), ('high', 'off'))
        self.key('Up', 'Down'); self.assertEqual(self.at('deckStart'), 'preset_high')       # back to the chosen one
        self.key('Left', 'Left', 'Left', 'Return'); self.assertEqual((self.launcher.preset(), self.launcher.settings['resolution']), ('laptop', '1280x800'))
        self.key('Down'); self.assertEqual(self.at('deckStart'), 'q:frame_rate')
        self.key('Right'); self.assertEqual(self.launcher.value('frame_rate'), '60')
        self.key('Left'); self.assertEqual((self.launcher.value('frame_rate'), self.launcher.changedRows()), ('30', []))
        self.key('Down'); self.assertEqual(self.at('deckStart'), 'q:upscaler')
        self.key('Right'); self.assertNotEqual(self.launcher.value('upscaler'), 'off')      # the player's own choice
        self.key('Left'); self.assertEqual(self.launcher.value('upscaler'), 'off')
        self.key('Down', 'Down'); self.assertEqual(self.at('deckStart'), 'q:game_language')
        self.key('Up', 'Up', 'Up', 'Up'); self.assertEqual(self.at('deckStart'), 'play')
        before = self.launcher.played
        self.key('M'); self.assertEqual(self.launcher.played, before + 1)
        self.assertEqual(self.small_letters(), [])
        self.assertEqual(self.warnings, [])

    def test_03_settings(self):
        self.home(); self.key('Y'); self.assertEqual((self.window.property('level'), self.window.property('group')), (1, 'display'))
        self.key('PageDown'); self.assertEqual(self.window.property('group'), 'graphics')
        self.key('PageUp', 'PageUp'); self.assertEqual(self.window.property('group'), 'game')
        self.group('graphics'); self.go('shadow_scale')
        before = self.ini()['shadow_scale']
        self.key('Right'); self.assertNotEqual(self.ini()['shadow_scale'], before)
        self.assertEqual(self.launcher.changedRows(), ['shadow_scale'])
        self.key('X'); self.assertEqual((self.ini()['shadow_scale'], self.launcher.changedRows()), (before, []))
        self.go('on:bloom'); self.key('Left'); self.assertEqual(self.ini()['bloom'], '0')
        self.key('Return'); self.assertEqual(self.ini()['bloom'], '100')
        self.go('fold:Textures/Fine sliders'); self.key('Return'); self.go('game_sharpen')
        value = float(self.ini().get('game_sharpen', 100))
        self.key('Left'); self.assertEqual(float(self.ini()['game_sharpen']), value - 5)
        self.key('Right')
        self.go('fold:Textures/Fine sliders'); self.key('Return')
        self.assertNotIn('game_sharpen', [x.get('id') for x in plain(self.obj('deckTweak').property('items'))])
        for group in ('display', 'sound', 'controls', 'interface', 'game'):
            self.group(group)
            self.assertEqual(self.small_letters(), [], group)
        self.group('interface'); self.go('fold:FPS display/What it shows'); self.key('Return'); self.go('overlay_layout')
        self.group('game'); self.go('game_dir'); self.key('Return')      # Game Mode: no chooser, and it says so
        self.assertIn('Desktop Mode', self.obj('deckNote').property('text'))
        self.key('Escape'); self.assertEqual(self.window.property('level'), 0)
        self.assertEqual(self.warnings, [])

    def test_04_every_page_opens_and_closes(self):
        for group, key in (('controls', 'page:buttons'), ('sound', 'page:music'), ('game', 'page:presets'), ('game', 'page:saves'),
                           ('game', 'page:trophies'), ('game', 'page:help')):
            self.open_page(group, key)
            self.assertIsNotNone(self.current(), key)
            self.assertTrue(self.obj('deckRing').property('visible'), key)
            self.assertEqual(self.small_letters(), [], key)
            self.key('Escape')
            self.assertEqual((self.window.property('level'), self.window.property('group')), (1, group), key)
        self.home(); self.key('X'); self.assertEqual(self.window.property('sub'), 'help')
        self.key('Escape'); self.assertEqual(self.window.property('level'), 0)
        self.assertEqual(self.warnings, [])

    def test_05_own_presets_need_no_typing(self):
        self.open_page('game', 'page:presets')
        self.walk_to(lambda c: c.property('text') == 'Save how it is now'); self.key('Return'); QTest.qWait(300)
        self.assertEqual(len(self.tools.ownPresets()), 1)
        self.walk_to(lambda c: c.property('text') == 'Delete'); self.key('Return'); QTest.qWait(300)
        self.assertEqual(self.current().property('text'), 'Cancel')              # asked first, the safe answer in focus
        self.key('Escape'); QTest.qWait(300)
        self.assertEqual((len(self.tools.ownPresets()), self.window.property('level')), (1, 2))
        self.walk_to(lambda c: c.property('text') == 'Delete'); self.key('Return'); QTest.qWait(300)
        self.key('Right', 'Return'); QTest.qWait(300)
        self.assertEqual(self.tools.ownPresets(), [])
        self.key('Escape')
        self.assertEqual(self.warnings, [])

    def test_06_developer_and_benchmark(self):
        self.home(); self.key('Y'); self.group('game'); self.go('dev'); self.key('Return')
        self.group('developer'); self.go('fold:Video memory'); self.key('Return'); self.go('vram_budget_mb')
        self.go('page:benchmark'); self.key('Return'); QTest.qWait(400)
        self.assertEqual(self.window.property('sub'), 'benchmark')
        field = self.walk_to(lambda c: c.property('text') == '40')
        self.key('Right'); self.assertEqual(field.property('text'), '45')       # no typing
        self.assertEqual(self.small_letters(), [])
        self.key('Escape'); self.group('game'); self.go('dev'); self.key('Left')
        self.assertFalse(self.window.property('developer'))
        self.assertEqual(self.warnings, [])

    # ------------------------------------------------------------------ the controller
    def test_07_controller(self):
        self.home()
        self.press_pad(DOWN); self.assertEqual(self.at('deckStart'), 'preset_laptop')
        self.press_pad(lx=30000); self.assertEqual(self.at('deckStart'), 'preset_balanced')       # the stick too
        self.press_pad(A); self.assertEqual(self.launcher.preset(), 'balanced')
        self.press_pad(LEFT); self.press_pad(A); self.assertEqual(self.launcher.preset(), 'laptop')
        self.press_pad(Y); self.assertEqual(self.window.property('level'), 1)
        self.press_pad(R1); self.assertEqual(self.window.property('group'), 'graphics')
        self.press_pad(L1); self.assertEqual(self.window.property('group'), 'display')
        self.press_pad(DOWN); first = plain(self.obj('deckTweak').property('focused'))['id']
        self.press_pad(DOWN, hold=900)                                                             # held: it repeats
        ids = [x['id'] for x in plain(self.obj('deckTweak').property('stops'))]
        self.assertGreater(ids.index(plain(self.obj('deckTweak').property('focused'))['id']), ids.index(first) + 2)
        self.press_pad(B); self.assertEqual(self.window.property('level'), 0)
        self.obj('deckStart').setProperty('at', 'play')
        before = self.launcher.played
        self.press_pad(A, hold=900); self.assertEqual(self.launcher.played, before + 1)            # A held is one press
        self.press_pad(MENU); self.assertEqual(self.launcher.played, before + 2)
        self.press_pad(X); self.assertEqual(self.window.property('sub'), 'help')
        self.press_pad(B); self.assertEqual(self.window.property('level'), 0)
        self.assertEqual(self.warnings, [])

    def test_08_while_the_game_runs(self):
        self.home()
        tool, before = self.buttons.tool, self.launcher.played
        self.launcher._set_busy(True); QTest.qWait(80)
        self.assertTrue(tool.stopped); self.assertIsNone(self.buttons.tool)        # the controller is the game's alone
        self.key('Return', 'M', 'Y', 'Down')
        self.assertEqual((self.launcher.played, self.window.property('level'), self.at('deckStart')), (before, 0, 'play'))
        self.launcher._set_busy(False)
        self.assertIsNot(self.buttons.tool, tool)
        fresh = self.buttons.tool
        while not fresh.lines.empty():                                             # A still down as the game ends: not a press
            fresh.lines.get_nowait()
        for line in ('pads 1', 'pad 1\tgeneric\tdeck\t1\t1\tSteam Deck'):
            fresh.lines.put(line)
        fresh.state(A); QTest.qWait(150)
        self.assertEqual(self.launcher.played, before)
        fresh.state(); QTest.qWait(90); self.press_pad(A)
        self.assertEqual(self.launcher.played, before + 1)

    def test_09_buttons_page(self):
        self.open_page('controls', 'page:buttons')
        self.walk_to(lambda c: c.property('what') == 'pad:cross'); QTest.qWait(150)
        self.press_pad(A); self.assertEqual(self.buttons.waiting, 'pad:cross')
        self.press_pad(Y)                                                          # the press the page waits for, nothing else
        self.assertEqual((self.buttons.waiting, self.launcher.settings['pad_map']), ('', {'cross': 'y'}))
        self.assertEqual(self.window.property('level'), 2)
        self.press_pad(X); self.assertEqual(self.launcher.settings['pad_map'], {})   # X: back to the default
        self.press_pad(A); self.assertEqual(self.buttons.waiting, 'pad:cross')
        with mock.patch.object(deckpad, 'WAIT', 0.2):                              # nothing pressed: it gives up
            QTest.qWait(500)
        self.assertEqual((self.buttons.waiting, self.launcher.settings['pad_map']), ('', {}))
        self.assertIsNone(self.walk_back_to_key_slot())
        self.press_pad(B); self.assertEqual(self.window.property('level'), 1)
        self.assertIsNotNone(self.buttons.tool)                                    # leaving the page keeps the helper
        self.press_pad(B); self.assertEqual(self.window.property('level'), 0)
        self.assertEqual(self.warnings, [])

    def walk_back_to_key_slot(self):
        """No keyboard on a Deck: no field of the page asks for a key."""
        return next((i for i in items(self.window.contentItem()) if i.isVisible() and str(i.property('what') or '').startswith('key:')), None)

    # ------------------------------------------------------------------ touch and the game folder
    def click(self, item):
        at = item.mapToScene(QPointF(item.width() / 2, item.height() / 2))
        QTest.mouseClick(self.window, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier, QPoint(round(at.x()), round(at.y())))
        QTest.qWait(150)

    def find(self, test):
        found = next((i for i in items(self.window.contentItem()) if i.isVisible() and i.width() > 0 and test(i)), None)
        self.assertIsNotNone(found)
        return found

    def test_10_touch(self):
        self.home()
        self.click(self.find(lambda i: i.objectName() == 'deckPreset_ultra')); self.assertEqual(self.launcher.preset(), 'ultra')
        self.click(self.find(lambda i: i.objectName() == 'deckPreset_laptop'))
        self.click(self.find(lambda i: i.property('text') == 'Tweak settings')); self.assertEqual(self.window.property('level'), 1)
        self.click(self.find(lambda i: i.objectName() == 'deckTab_graphics')); self.assertEqual(self.window.property('group'), 'graphics')
        self.click(self.find(lambda i: i.property('text') == 'Sharpening')); self.assertEqual(self.ini()['sharpen'], '1')
        self.click(self.find(lambda i: i.property('text') == 'Undo changes')); self.assertEqual(self.launcher.changedRows(), [])
        self.click(self.find(lambda i: i.property('text') == 'Back')); self.assertEqual(self.window.property('level'), 0)
        before = self.launcher.played
        self.click(self.find(lambda i: i.objectName() == 'deckPlay')); self.assertEqual(self.launcher.played, before + 1)
        self.assertEqual(self.warnings, [])

    def test_11_no_game_folder(self):
        self.home()
        self.launcher.settings['game_dir'] = ''; self.launcher._bump(); self.launcher.problemsChanged.emit(); QTest.qWait(150)
        self.key('Up'); self.assertEqual(self.at('deckStart'), 'problem')
        said = [str(i.property('text')) for i in items(self.find(lambda i: i.objectName() == 'deckProblem'))]
        self.assertTrue(any('Desktop Mode' in words for words in said), said)
        self.launcher.settings['game_dir'] = self.folder; self.launcher._bump(); self.launcher.problemsChanged.emit(); QTest.qWait(150)
        self.assertEqual(self.at('deckStart'), 'play')
        self.assertEqual(self.warnings, [])


if __name__ == '__main__':
    unittest.main()

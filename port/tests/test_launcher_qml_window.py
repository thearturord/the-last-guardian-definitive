# SPDX-License-Identifier: GPL-2.0-or-later
"""The new launcher's window, clicked through without a screen (Qt's offscreen platform, software drawing). Skipped where PySide6 is missing.
Settings and tlg.ini go into a temporary folder; the graphics card is made up, so the first start is the same everywhere."""
import json
import os
import shutil
import sys
import tempfile
import time
import unittest
from pathlib import Path

from paths import ROOT
os.environ.setdefault('QT_QPA_PLATFORM', 'offscreen')
os.environ.setdefault('QT_QUICK_BACKEND', 'software')
try:
    from PySide6.QtCore import QPoint, QPointF, Qt
    from PySide6.QtGui import QGuiApplication
    from PySide6.QtQml import QQmlApplicationEngine
    from PySide6.QtQuickControls2 import QQuickStyle
    from PySide6.QtTest import QTest
except ImportError:
    raise unittest.SkipTest('PySide6 is not installed')

FOLDER = tempfile.mkdtemp(prefix='tlg-launcher-')
KEEP = {k: os.environ.get(k) for k in ('APPDATA', 'XDG_CONFIG_HOME', 'TLG_USER_DIR')}
os.environ.update(APPDATA=FOLDER, XDG_CONFIG_HOME=FOLDER, TLG_USER_DIR=str(Path(FOLDER) / 'user'))
sys.path.insert(0, str(ROOT / 'launcher-qml'))
import backend_paths  # noqa: E402,F401
import tlg_run  # noqa: E402
tlg_run.gpu_list = lambda: [('Test card', 'discrete')]
tlg_run.gpu_card = lambda settings=None: (0x1002, 0x7300, 'Test card')
tlg_run.display_list = lambda: []
tlg_run.pad_tool = lambda: None
tlg_run.game_running = lambda: False
import gfxlogic  # noqa: E402
gfxlogic.detect_vram_mb = lambda name=None: 8192
import update_check  # noqa: E402
update_check.check = lambda *_: None
import backend  # noqa: E402
import buttons  # noqa: E402
import tools  # noqa: E402

APP = QGuiApplication.instance() or QGuiApplication([])
QQuickStyle.setStyle('Basic')


def items(item):
    yield item
    for child in item.childItems():
        yield from items(child)


class WindowTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.launcher = backend.Launcher(); cls.tools = tools.Tools(cls.launcher); cls.buttons = buttons.Buttons(cls.launcher)
        cls.engine = QQmlApplicationEngine(); cls.warnings = []
        cls.engine.warnings.connect(lambda found: cls.warnings.extend(w.toString() for w in found))
        for name, value in (('launcher', cls.launcher), ('tools', cls.tools), ('buttons', cls.buttons)):
            cls.engine.rootContext().setContextProperty(name, value)
        cls.engine.load(str(ROOT / 'launcher-qml' / 'Main.qml'))
        cls.window = cls.engine.rootObjects()[0]
        cls.wait(lambda: cls.launcher.settings.get('launcher_preset'))
        QTest.qWait(700)

    @classmethod
    def tearDownClass(cls):
        cls.tools.shutdown(); cls.buttons.stop()
        del cls.window, cls.engine
        QTest.qWait(50)
        shutil.rmtree(FOLDER, ignore_errors=True)
        for key, value in KEEP.items():
            os.environ.pop(key, None) if value is None else os.environ.update({key: value})

    @staticmethod
    def wait(done, seconds=8):
        end = time.time() + seconds
        while not done() and time.time() < end:
            QTest.qWait(30)
        return done()

    def ini(self):
        return tlg_run.read_ini(tlg_run.user_dir() / 'tlg.ini')

    def saved(self):
        return json.loads(tlg_run.config_path().read_text(encoding='utf-8'))

    def find(self, test):
        return next((i for i in items(self.window.contentItem()) if test(i) and i.isVisible() and i.width() > 0), None)

    def named(self, name):
        found = self.find(lambda i: i.objectName() == name)
        self.assertIsNotNone(found, name)
        return found

    def click(self, item, x=None, button=Qt.MouseButton.LeftButton):
        at = item.mapToScene(QPointF(item.width() / 2 if x is None else x, item.height() / 2))
        QTest.mouseClick(self.window, button, Qt.KeyboardModifier.NoModifier, QPoint(round(at.x()), round(at.y())))
        QTest.qWait(60)

    def text(self, words):
        return self.find(lambda i: i.property('text') == words)

    def line(self, key):
        def is_line(i):
            r = i.property('r')
            r = r.toVariant() if hasattr(r, 'toVariant') else r
            return isinstance(r, dict) and r.get('key') == key
        found = self.find(is_line)
        self.assertIsNotNone(found, key)
        return found

    def control(self, key, kind):
        found = next((i for i in items(self.line(key)) if i.metaObject().className().startswith(kind)), None)
        self.assertIsNotNone(found, f'{key}: {kind}')
        return found

    def level(self, wanted):
        self.window.setProperty('level', 0); self.window.setProperty('sub', ''); QTest.qWait(450)
        if wanted:
            self.click(self.named('tweakRow')); QTest.qWait(500)
            self.assertEqual(self.window.property('level'), 1)

    def group(self, name):
        self.level(1)
        self.click(self.text(name)); QTest.qWait(80)

    def test_1_first_start_is_original(self):
        self.assertEqual(self.launcher.preset(), 'original')
        self.assertEqual((self.saved()['frame_rate'], self.saved()['draw_size'], self.ini()['dlaa']), ('30', 'ps4pro', '0'))
        self.assertEqual([p['id'] for p in self.launcher.presets() if p['best']], ['balanced'])
        self.assertEqual(self.warnings, [])

    def test_2_presets_and_changes(self):
        self.level(0)
        self.click(self.named('preset_ultra'))
        self.assertEqual((self.launcher.preset(), self.ini()['shadow_scale'], self.launcher.value('upscaler')), ('ultra', '2', 'off'))
        self.click(self.named('preset_original'))
        self.assertEqual((self.launcher.preset(), self.ini()['shadow_scale'], self.saved()['frame_rate']), ('original', '1', '30'))
        self.click(self.control('frame_rate', 'Seg'), x=100)      # the second of four
        self.assertEqual((self.saved()['frame_rate'], self.launcher.changedRows()), ('60', ['frame_rate']))
        self.assertIsNotNone(self.text('Original, 1 change'))
        self.click(self.named('preset_laptop'))
        self.assertEqual((self.ini()['dlaa'], self.ini()['preset'], self.launcher.value('upscaler')), ('0', '0', 'off'))
        self.launcher.setValue('upscaler', 'fsr3')                 # switched on: at a quality that helps, and no change of the preset
        self.assertEqual((self.ini()['preset'], self.launcher.changedRows()), ('3', []))
        self.click(self.named('preset_high'))                      # another preset leaves it as it is
        self.assertEqual((self.ini()['preset'], self.launcher.value('upscaler'), self.launcher.changedRows()), ('3', 'fsr3', []))
        self.launcher.setValue('preset', '1'); self.launcher.setValue('upscaler', 'xess')
        self.assertEqual(self.ini()['preset'], '1')                # another upscaler keeps the quality
        self.launcher.setValue('upscaler', 'off')
        self.assertEqual((self.ini()['preset'], self.launcher.changedRows()), ('0', []))
        self.launcher.setValue('upscaler', 'fsr3'); self.assertEqual(self.ini()['preset'], '1')    # not on a weak PC: Quality
        self.launcher.setValue('upscaler', 'off')

    def test_3_tweak(self):
        self.level(0); self.click(self.named('preset_original')); self.level(1)
        self.click(self.control('on:motion_blur', 'Toggle'))
        self.assertEqual((self.ini()['motion_blur'], self.launcher.changedRows()), ('0', ['on:motion_blur']))
        seg = self.control('shadows_far', 'Seg'); self.click(seg, x=seg.width() - 20)
        self.assertEqual([self.ini()[k] for k in ('shadow_distance', 'shadow_lite', 'shadow_stagger')], ['50', '1', '1'])
        self.assertEqual(self.launcher.changedRows(), ['shadows_far', 'on:motion_blur'])
        self.click(self.text('Undo changes'))
        self.assertEqual((self.launcher.changedRows(), self.ini()['motion_blur'], self.ini()['shadow_lite']), ([], '100', '0'))
        self.assertTrue(self.control('on:motion_blur', 'Toggle').property('checked'))

    def test_4_fold_slider_and_search(self):
        self.group('Picture')
        self.click(self.named('search'))
        for letter in 'gamma':
            QTest.keyClick(self.window, letter)
        QTest.qWait(80)
        slider = self.control('color_gamma', 'Slider')
        self.click(slider, x=slider.width() * 0.75)
        self.assertGreater(float(self.ini()['color_gamma']), 1.1)
        self.launcher.setValue('color_gamma', 1)
        self.click(self.named('search')); QTest.keyClick(self.window, Qt.Key.Key_Escape); QTest.qWait(60)
        self.assertEqual((self.named('search').property('text'), self.window.property('level')), ('', 1))
        self.assertIsNone(self.find(lambda i: (r := i.property('r')) and getattr(r, 'toVariant', lambda: r)().get('key') == 'fov'))

    def test_5_every_group_opens(self):
        for name in ('Smoothness', 'Screen and sound', 'Controls', 'Extras'):
            self.group(name)
        self.launcher.setValue('resolution', '3840x2160')
        self.group('Smoothness')
        self.assertIn('3360 × 1890', self.launcher.options('draw_size')[1][1])
        self.line('draw_size')
        self.launcher.setValue('upscaler', 'fsr3'); QTest.qWait(80)
        self.assertIsNone(self.find(lambda i: (r := i.property('r')) and getattr(r, 'toVariant', lambda: r)().get('key') == 'draw_size'))
        self.launcher.setValue('upscaler', 'off')
        self.launcher.pickPreset('original'); self.launcher.setValue('resolution', '1920x1080')
        self.assertEqual(self.warnings, [])

    def test_6_buttons(self):
        self.group('Controls')
        self.click(self.text('Change buttons')); QTest.qWait(200)
        slot = lambda what: self.find(lambda i: i.property('what') == what)   # noqa: E731
        self.click(slot('key:cross')); QTest.keyClick(self.window, Qt.Key.Key_P); QTest.qWait(50)
        self.assertEqual((self.saved()['key_map'], self.ini()['key_map']), ({'cross': 'P'}, 'cross=P'))
        self.click(slot('key:circle')); self.click(slot('key:square'), button=Qt.MouseButton.RightButton)
        self.assertEqual(self.saved()['key_map'], {'cross': 'P', 'circle': 'Mouse Right'})
        self.click(slot('key:square')); QTest.keyClick(self.window, Qt.Key.Key_Escape); QTest.qWait(50)
        self.assertEqual((self.saved()['key_map'], self.window.property('level')), ({'cross': 'P', 'circle': 'Mouse Right'}, 2))
        self.click(self.text('Combos')); self.click(slot('quit'))
        QTest.keyClick(self.window, Qt.Key.Key_Q); self.assertNotIn('quit_key', self.ini())            # a letter alone is refused
        QTest.keyClick(self.window, Qt.Key.Key_Q, Qt.KeyboardModifier.ControlModifier)
        self.assertEqual(self.ini()['quit_key'], 'ctrl+q')
        self.click(self.text('All back to default'))
        self.assertEqual((self.saved()['key_map'], 'quit_key' in self.ini(), 'key_map' in self.ini()), ({}, False, False))
        QTest.keyClick(self.window, Qt.Key.Key_Escape); QTest.qWait(80)
        self.assertEqual(self.window.property('level'), 1)

    def test_7_pages(self):
        for name in ('presets', 'saves', 'music', 'trophies', 'help', 'benchmark'):
            self.tools.enter(name); self.window.setProperty('sub', name); self.window.setProperty('level', 2); QTest.qWait(150)
        self.launcher.pickPreset('original'); self.launcher.setValue('fov', 90)
        self.tools.savePreset('Wide')
        self.launcher.pickPreset('original'); self.assertEqual(self.ini()['fov'], '70')
        self.assertEqual(self.tools.ownPresets(), ['Wide'])
        self.tools.loadPreset('Wide'); self.assertEqual((self.ini()['fov'], self.launcher.changedRows()), ('90', ['fov']))
        self.tools.deletePreset('Wide'); self.assertEqual(self.tools.ownPresets(), [])
        self.tools.savePreset('Stock'); self.assertEqual(self.tools.ownPresets(), [])
        self.launcher.pickPreset('original')
        self.assertEqual(self.warnings, [])

    def test_8_every_row_reads_and_writes(self):
        """Each row takes its own value again without changing anything the preset counts."""
        for group in ('start', *(g[0] for g in self.launcher.groups()), 'developer'):
            for row in self.launcher.rows(group):
                if row['kind'] in ('action', 'folder') or row['key'] in ('ui_language',):
                    continue
                value = self.launcher.value(row['key'])
                self.assertIsNotNone(value, row['key'])
                if row['kind'] in ('seg', 'pick'):
                    self.assertIn(str(value), [o[0] for o in self.launcher.options(row['key'])], row['key'])
                elif row['kind'] == 'toggle':
                    self.assertIsInstance(value, bool, row['key'])
                else:
                    self.assertTrue(row['lo'] <= float(value) <= row['hi'], row['key'])
                self.launcher.setValue(row['key'], value)
                again = self.launcher.value(row['key'])
                self.assertEqual(float(again) if row['kind'] == 'slider' else again, float(value) if row['kind'] == 'slider' else value, row['key'])
        self.assertEqual(self.launcher.changedRows(), [])


if __name__ == '__main__':
    unittest.main()

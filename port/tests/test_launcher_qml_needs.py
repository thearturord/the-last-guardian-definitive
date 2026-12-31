"""The new launcher's rules for what an option needs (launcher-qml/needs.py), without a window."""
import sys
import unittest
from unittest import mock

from paths import ROOT

sys.path.insert(0, str(ROOT / 'launcher-qml'))
import backend_paths  # noqa: E402,F401
import needs  # noqa: E402
import rows  # noqa: E402

RTX4090, RTX3060, GTX, AMD, INTEL = ((0x10de, 0x2684, 'NVIDIA GeForce RTX 4090'), (0x10de, 0x2503, 'NVIDIA GeForce RTX 3060'), (0x10de, 0x1c03, 'NVIDIA GeForce GTX 1060'),
                                     (0x1002, 0x744c, 'AMD Radeon RX 7900 XTX'), (0x8086, 0x9a49, 'Intel(R) Iris(R) Xe Graphics'))


class FakeLauncher:
    def __init__(self, renderer='vulkan', **now):
        self.settings = {'frame_rate': '60', 'game_dir': 'x', **now.pop('settings', {})}
        self.now, self.engine = now, renderer

    def _renderer(self): return self.engine
    def _ini(self): return {}
    def value(self, key): return self.now.get(key, False)
    def options(self, key): return [['off', 'Off'], ['one', 'One']]


class Choices(unittest.TestCase):
    def ask(self, key, value, card, gone=()):
        with mock.patch.object(needs, 'missing', lambda part: list(gone) if part in ('dlss', 'xess', 'fsr4') else []):
            return needs.option(key, value, 'X', card)

    def test_the_card_comes_before_the_files(self):
        self.assertEqual(self.ask('upscaler', 'dlss', INTEL, ['a.dll'])[2:], [False, 'X needs an NVIDIA RTX card', 'needs an NVIDIA RTX card'])
        self.assertFalse(self.ask('upscaler', 'dlss', GTX)[2])
        self.assertTrue(self.ask('upscaler', 'dlss', RTX3060)[2])

    def test_a_card_not_known_yet_is_not_refused(self):
        self.assertTrue(self.ask('upscaler', 'dlss', None)[2])

    def test_missing_files(self):
        self.assertEqual(self.ask('upscaler', 'dlss', RTX4090, ['a.dll', 'b.dll'])[2:], [False, 'Missing: a.dll, b.dll', 'files missing'])
        self.assertEqual(self.ask('upscaler', 'xess', INTEL, ['libxess.dll'])[4], 'file missing')
        for card in (RTX4090, AMD, INTEL, None):      # FSR 3.1 is built in: always there
            self.assertTrue(self.ask('upscaler', 'fsr3', card, ['x'])[2])

    def test_frame_generation(self):
        self.assertEqual(self.ask('frame_generation', '1', RTX3060)[4], 'needs an RTX 40 or newer')
        self.assertTrue(self.ask('frame_generation', '1', RTX4090)[2])
        self.assertFalse(self.ask('frame_generation', '1', RTX4090, ['nvngx_dlss.dll'])[2])      # DLSS itself is part of it
        self.assertTrue(self.ask('frame_generation', '2', INTEL)[2])

    def test_the_window_lists_only_what_the_card_could_use(self):
        with mock.patch.object(needs, 'missing', lambda part: ['f']):
            self.assertNotIn('dlss', [p['id'] for p in needs.missing_parts(INTEL)])
            self.assertIn('dlss', [p['id'] for p in needs.missing_parts(RTX4090)])
            for p in needs.missing_parts(RTX4090):
                self.assertTrue(p['name'] and p['what'] and p['place'])


class Rows(unittest.TestCase):
    def ask(self, key, launcher, card=RTX4090):
        with mock.patch.object(needs, 'missing', lambda part: []):
            return needs.state(launcher, key, card)

    def test_every_rule_names_a_row(self):
        keys = {r['key'] for r in rows.all_rows(rows.developer(__import__('values').ITEMS, (), {}))}
        for key in (*needs.SWITCH, *needs.SWITCH.values(), *needs.NEW_RENDERER, *needs.ROW_PART):
            self.assertIn(key, keys)
        labels = {r['key']: r['label'] for r in rows.all_rows()}
        for key, name in needs.SCREEN_NAMES.items():      # the words under a row name its switch as it stands in the window
            self.assertEqual(labels[key], name)

    def test_a_row_hangs_on_its_switch(self):
        self.assertFalse(self.ask('sharpness', FakeLauncher())[0])
        self.assertEqual(self.ask('sharpness', FakeLauncher(sharpen=True)), (True, '', False))
        self.assertIn('Show FPS', self.ask('overlay_gpu', FakeLauncher())[1])

    def test_frame_rate_renderer_and_card(self):
        self.assertFalse(self.ask('frame_generation', FakeLauncher(settings={'frame_rate': '30'}))[0])
        self.assertFalse(self.ask('lamp_turns', FakeLauncher('default'))[0])
        self.assertTrue(self.ask('lamp_turns', FakeLauncher())[0])
        self.assertEqual(self.ask('reflex', FakeLauncher(), AMD), (False, 'Needs an NVIDIA card.', False))

    def test_missing_files_of_a_row(self):
        with mock.patch.object(needs, 'missing', lambda part: ['tlg-music-tool.exe']):
            self.assertEqual(needs.state(FakeLauncher(), 'page:music', AMD), (False, 'Missing: tlg-music-tool.exe.', True))

    def test_hdr_answer(self):
        self.assertIn(needs.windows_hdr(), (True, False, None))


if __name__ == '__main__':
    unittest.main()

# SPDX-License-Identifier: GPL-2.0-or-later
"""The new launcher (launcher-qml) without its window: every setting has a row, the five presets set what they say, and a player's own values come
back when a preset that covers them is left."""
import os
import re
import sys
import unittest
from unittest import mock

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
sys.path.insert(0, str(ROOT / 'launcher-qml'))
import backports_table  # noqa: E402
import presets  # noqa: E402
import rows  # noqa: E402
import tlg_run  # noqa: E402

ITEMS = {item.key: item for item in backports_table.ITEMS}
DEVELOPER = rows.developer(ITEMS, tlg_run.DEBUG_FLAGS, {})


def read(name):
    return (ROOT / name).read_text(encoding='utf-8')


def fresh():
    return dict(tlg_run.DEFAULT_SETTINGS), {}


def put(name, settings, ini, upscaler='dlss'):
    write, gone = presets.apply(name, settings, dict(ini), upscaler)
    ini = {k: v for k, v in ini.items() if k not in gone}
    ini.update({k: str(v) for k, v in write.items()})
    return ini


class RowTests(unittest.TestCase):
    def test_every_setting_has_a_place(self):
        game_keys = set(re.findall(r'key == "([a-z_0-9]+)"', read('gpu/shim/tlg_settings.cpp')))
        old_launcher = read('launcher/tlg_launcher.py') + read('launcher/pad_page.py') + read('launcher/pad_core.py')
        need = set(ITEMS) | set(tlg_run.DEFAULT_SETTINGS) | {k for k in game_keys if f"'{k}'" in old_launcher}
        need -= {'dlss_fg_supported', 'dlss_supported', 'fsr4_supported', 'xess_supported'}      # the game's own notes about the card
        self.assertEqual(need - rows.covered(DEVELOPER), set())

    def test_rows_are_complete(self):
        found = rows.all_rows(DEVELOPER)
        keys = [r['key'] for r in found]
        self.assertEqual(len(keys), len(set(keys)))
        for r in found:
            self.assertIn(r['kind'], ('seg', 'pick', 'toggle', 'slider', 'action', 'folder'), r['key'])
            self.assertTrue(r['label'] and r['text'], r['key'])
            self.assertIn(r['cost'], ('gpu', 'cpu', 'both', 'free', 'open', 'memory', ''), r['key'])
            if r['dots'] or r['cost'] == 'free':
                self.assertTrue(r['source'], f"{r['key']}: a label needs to say where it comes from")
            if r['kind'] == 'slider' and r['key'] in ITEMS:
                self.assertGreaterEqual(r['lo'], ITEMS[r['key']].lo)
                self.assertLessEqual(r['hi'], ITEMS[r['key']].hi)

    def test_no_numbers_of_speed_in_the_window(self):
        for r in rows.all_rows(DEVELOPER):
            if r['key'] in ('readback_batch',):       # the table's own words
                continue
            self.assertNotRegex(r['text'], r'\d+ ?(FPS|fps) (more|less)|\+\d+ ?%', r['key'])


class PresetTests(unittest.TestCase):
    def test_each_preset_is_itself(self):
        for name in presets.ORDER:
            settings, ini = fresh()
            ini = put(name, settings, ini)
            self.assertEqual(presets.current(settings, ini), name)
            self.assertEqual(presets.differing(name, settings, ini), set(), name)
            settings.pop(presets.CHOSEN)                       # a player who set the same by hand
            self.assertEqual(presets.current(settings, ini, 'dlss'), name)

    def test_original_is_the_game_as_shipped(self):
        settings, ini = fresh()
        ini = put('original', settings, ini)
        self.assertEqual((settings['frame_rate'], settings['vsync'], settings['draw_size']), ('30', True, 'ps4pro'))
        self.assertEqual(tlg_run.loaded_upscaler(ini), 'off')
        for key, value in {'shadow_scale': '1', 'shadow_distance': '100', 'aniso': '0', 'grass_smooth': '0', 'sharpen': '0', 'haze_fringe': '100', 'feather_count': '100',
                           'fog_detail': '100', 'game_smaa': '1', 'preset': '0', 'frame_generation': '0', 'texture_pack': 'off'}.items():
            self.assertEqual(ini[key], value, key)
        self.assertNotIn('hdr10', ini)

    def test_the_size_of_the_ps4_pro(self):
        original = {'aa_row': '1', 'dlaa': '0'}
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop('TLG_RESOLUTION', None)
            for size, drawn in {'3840x2160': '3360x1890', '5120x2160': '4480x1890', '1920x1080': None, '2560x1440': None, '1280x720': None, '3840x1600': None}.items():
                self.assertEqual(tlg_run.console_render_resolution({'draw_size': 'ps4pro', 'resolution': size}, original), drawn, size)
            big = {'draw_size': 'ps4pro', 'resolution': '3840x2160'}
            self.assertIsNone(tlg_run.console_render_resolution(big, {'aa_row': '1', 'dlaa': '1', 'upscaler': 'fsr3'}))
            self.assertIsNone(tlg_run.console_render_resolution({**big, 'draw_size': ''}, original))

    def test_own_values_come_back(self):
        settings, ini = fresh()
        settings.update(frame_rate='120', resolution='3840x2160', vsync=False)
        ini = put('high', settings, ini)
        self.assertEqual((settings['frame_rate'], settings['resolution'], settings['vsync']), ('120', '3840x2160', False))
        for name, size, rate in (('laptop', '1280x720', '30'), ('original', '3840x2160', '30'), ('laptop', '1280x720', '30')):
            ini = put(name, settings, ini)
            self.assertEqual((settings['resolution'], settings['frame_rate']), (size, rate), name)
        ini = put('ultra', settings, ini)
        self.assertEqual((settings['frame_rate'], settings['resolution'], settings['vsync'], settings['draw_size']), ('120', '3840x2160', False, ''))
        self.assertNotIn(presets.KEPT, settings)
        self.assertEqual((ini['shadow_scale'], tlg_run.loaded_upscaler(ini)), ('2', 'dlss'))

    def test_integrated_leaves_the_upscaler_to_the_player(self):
        def upscaler(ini):
            return tlg_run.loaded_upscaler(ini), ini['preset']
        settings, ini = fresh()
        ini = put('laptop', settings, ini)
        self.assertEqual(upscaler(ini), ('off', '0'))                     # a fresh install: none
        ini.update(dlaa='1', upscaler='fsr3', preset='2')                 # the player's choice: no change of the preset, and it stays
        self.assertEqual(presets.differing('laptop', settings, ini), set())
        ini = put('laptop', settings, ini)
        self.assertEqual(upscaler(ini), ('fsr3', '2'))
        ini = put('high', settings, ini)
        self.assertEqual(upscaler(ini), ('dlss', '0'))                    # High brings its own ...
        ini = put('laptop', settings, ini)
        self.assertEqual(upscaler(ini), ('fsr3', '2'))                    # ... and theirs comes back
        ini.update(dlaa='0', preset='0')                                  # switched off: also a choice
        ini = put('laptop', settings, put('original', settings, ini))
        self.assertEqual(upscaler(ini), ('off', '0'))
        ini = put('balanced', settings, ini)
        ini['upscaler'] = 'fsr3'                                          # chosen under another preset: theirs as well
        ini = put('laptop', settings, ini)
        self.assertEqual(upscaler(ini), ('fsr3', '1'))

    def test_a_player_without_a_preset_keeps_their_upscaler(self):
        settings, ini = fresh()
        ini = put('laptop', settings, {'aa_row': '1', 'dlaa': '1', 'upscaler': 'taa', 'preset': '0'})
        self.assertEqual(tlg_run.loaded_upscaler(ini), 'taa')

    def test_a_change_made_since_stays(self):
        settings, ini = fresh()
        settings['frame_rate'] = '120'
        ini = put('original', settings, ini)
        settings['frame_rate'] = '60'
        self.assertEqual(presets.differing('original', settings, ini), {'frame_rate'})
        ini = put('high', settings, ini)
        self.assertEqual(settings['frame_rate'], '60')

    def test_undo_keeps_what_was_there_before(self):
        settings, ini = fresh()
        settings['frame_rate'] = '120'
        ini = put('original', settings, ini)
        ini['bloom'] = '0'
        self.assertEqual(presets.differing('original', settings, ini), {'bloom'})
        ini = put('original', settings, ini)                    # "Undo changes" picks the same preset again
        self.assertEqual(presets.differing('original', settings, ini), set())
        put('high', settings, ini)
        self.assertEqual(settings['frame_rate'], '120')

    def test_frame_generation_comes_back(self):
        settings, ini = fresh()
        ini = put('high', settings, {'frame_generation': '1'})
        self.assertEqual(ini['frame_generation'], '1')
        ini = put('original', settings, ini)
        self.assertEqual(ini['frame_generation'], '0')
        ini = put('high', settings, ini)
        self.assertEqual(ini['frame_generation'], '1')

    def test_the_first_laptop_entry_is_undone(self):
        import preset_share
        settings, ini = fresh()
        settings['resolution'] = '2560x1440'
        ini = {k: str(v) for k, v in preset_share.enter_laptop(settings, ini).items()}
        ini = put('high', settings, ini)
        self.assertEqual(settings['resolution'], '2560x1440')
        self.assertNotIn(preset_share.BEFORE_LAPTOP, settings)
        self.assertEqual(presets.differing('high', settings, ini), set())

    def test_what_is_suggested(self):
        self.assertEqual(presets.first_choice('integrated'), 'laptop')
        self.assertEqual(presets.first_choice('discrete'), 'original')
        self.assertEqual(presets.first_choice(''), 'original')
        self.assertEqual([presets.best_for('integrated', 2048), presets.best_for('discrete', 8188), presets.best_for('discrete', 24564), presets.best_for('', None)],
                         ['laptop', 'balanced', 'high', ''])


if __name__ == '__main__':
    unittest.main()

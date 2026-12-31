# SPDX-License-Identifier: GPL-2.0-or-later
"""The new launcher (launcher-qml) without its window: every setting has a row and a place, the five presets set what they say, and a player's own
values come back when a preset that covers them is left. And the Steam Deck: how it is told apart, and what is different there."""
import os
import re
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from paths import ROOT
sys.path.insert(0, str(ROOT / 'launcher'))
sys.path.insert(0, str(ROOT / 'launcher-qml'))
import backports_table  # noqa: E402
import deck  # noqa: E402
import preset_share  # noqa: E402
import presets  # noqa: E402
import rows  # noqa: E402
import tlg_run  # noqa: E402

ITEMS = {item.key: item for item in backports_table.ITEMS}
DEVELOPER = rows.developer(ITEMS, tlg_run.DEBUG_FLAGS, {})


def read(name):
    return (ROOT / name).read_text(encoding='utf-8')


def fresh():
    return dict(tlg_run.DEFAULT_SETTINGS), {}


def put(name, settings, ini):
    write, gone = presets.apply(name, settings, dict(ini))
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

    def test_groups_and_headings(self):
        self.assertEqual([name for _id, name in rows.GROUPS], ['Display', 'Graphics', 'Sound', 'Controls', 'Interface', 'Game'])
        headings = {group: list(dict.fromkeys(r['head'] for r in found)) for group, found in rows.BY_GROUP.items()}
        self.assertEqual(headings, {'display': ['Screen', 'Performance', 'Frame rate', 'Upscaling, only if you want it'],
                                    'graphics': ['Textures', 'Shadows', 'Light and fog', 'Trico and nature', 'Camera and colours'],
                                    'sound': [''], 'controls': ['Buttons', 'Controller', 'Mouse', 'Photo mode'],
                                    'interface': ['FPS display', 'Button hints', 'Languages'], 'game': ['When it starts', 'Yours', 'Game files', 'This launcher']})
        for found in rows.BY_GROUP.values():          # under a heading the folded part comes last, under one title
            for head in dict.fromkeys(r['head'] for r in found):
                folds = [r['fold'] for r in found if r['head'] == head]
                self.assertEqual(folds, sorted(folds, key=bool), head)
                self.assertLessEqual(len(set(folds) - {''}), 1, head)
        start = {r['key'] for r in rows.START}
        self.assertLessEqual(start, {r['key'] for r in rows.all_rows()})
        self.assertEqual({r['key'] for r in rows.all_rows()} & set(rows.DECK_HIDDEN), set(rows.DECK_HIDDEN))
        self.assertEqual(next(r for r in rows.all_rows() if r['key'] == 'engine_preset')['costText'], 'Changes how the work is spread over the processor.')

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
            self.assertEqual(presets.current(settings, ini), name)

    def test_no_preset_cuts_the_shadows_off(self):
        """Under 100 % everything farther away has no shadow at all (s04_FirstAntenna _075_TricoAwakeBattle_001, the trees in the bright area)."""
        for name in presets.ORDER:
            settings, ini = fresh()
            self.assertEqual(put(name, settings, ini).get('shadow_distance', '100'), '100', name)
        for look in (preset_share.GAME_STOCK, preset_share.GAME_LOWEND, preset_share.GAME_LAPTOP, preset_share.DECK_FSR4_INI):
            self.assertEqual(look.get('shadow_distance', '100'), '100')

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
            for size, drawn in {'1280x720': '960x540', '1280x800': '960x600', '1920x1080': '1440x810', '3440x1440': '2580x1080'}.items():
                self.assertEqual(tlg_run.console_render_resolution({'draw_size': 'three_quarters', 'resolution': size}, original), drawn, size)
            self.assertIsNone(tlg_run.console_render_resolution({'draw_size': 'three_quarters', 'resolution': '1280x720'}, {'aa_row': '1', 'dlaa': '1', 'upscaler': 'fsr3'}))

    def test_integrated_graphics_draws_less_and_turns_the_lamps(self):
        settings, ini = fresh()
        settings['resolution'] = '3840x2160'
        ini = put('laptop', settings, ini)
        self.assertEqual((settings['resolution'], settings['draw_size'], ini['lamp_turns'], tlg_run.loaded_upscaler(ini)), ('1280x720', 'three_quarters', '3', 'off'))
        for name in presets.ORDER[1:]:     # no other preset does it
            other, theirs = dict(settings), put(name, dict(settings), ini)
            presets.apply(name, other, ini)
            self.assertEqual((theirs['lamp_turns'], other['draw_size'] == 'three_quarters'), ('1', False), name)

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
        self.assertEqual((ini['shadow_scale'], tlg_run.loaded_upscaler(ini)), ('2', 'off'))

    def test_no_preset_touches_the_upscaler(self):
        """DLSS, FSR and XeSS change the picture by AI or guesswork: always the player's own choice."""
        for name in presets.ORDER:
            self.assertFalse(set(presets.ini_of(name)) & set(presets.UPSCALER_KEYS), name)
            settings, ini = fresh()
            ini = put(name, settings, ini)                                    # a fresh install: none
            self.assertEqual((tlg_run.loaded_upscaler(ini), ini['preset']), ('off', '0'), name)
            for chosen in ({'dlaa': '1', 'upscaler': 'dlss', 'preset': '2'}, {'dlaa': '1', 'upscaler': 'taa', 'preset': '0'}, {'dlaa': '0', 'upscaler': 'fsr3', 'preset': '0'}):
                mine = {**ini, **chosen}
                self.assertEqual(presets.differing(name, settings, mine), set(), name)
                for other in presets.ORDER:
                    after = put(other, dict(settings), mine)
                    self.assertEqual({k: after[k] for k in chosen}, chosen, f'{name} -> {other}')

    def test_nothing_chosen_yet_means_none(self):
        self.assertEqual(presets.no_upscaler_yet({}), {'aa_row': '1', 'dlaa': '0', 'preset': '0'})
        self.assertEqual(presets.no_upscaler_yet({'aa_row': '1', 'upscaler': 'fsr3'}), {})
        self.assertEqual(presets.no_upscaler_yet({'dlaa': '0'}), {})

    def test_balanced_is_lighter_than_high_without_an_upscaler(self):
        balanced, high = presets.ini_of('balanced'), presets.ini_of('high')
        self.assertEqual({k for k in high if balanced[k] != high[k]}, {'fog_detail'})
        self.assertEqual((presets.settings_of('balanced')['draw_size'], presets.settings_of('high')['draw_size']), ('ps4pro', ''))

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


class DeckTests(unittest.TestCase):
    def test_how_a_deck_is_told(self):
        with tempfile.TemporaryDirectory() as folder:
            name = Path(folder) / 'product_name'
            missing = Path(folder) / 'none'
            for model, found in (('Jupiter\n', True), ('Galileo\n', True), ('MS-7D25\n', False)):
                name.write_text(model, encoding='utf-8')
                self.assertEqual(deck.is_deck([], {}, name), found, model)
            name.write_text('Jupiter', encoding='utf-8')
            self.assertFalse(deck.is_deck(['--no-deck'], {'SteamDeck': '1'}, name))    # a docked Deck
            self.assertTrue(deck.is_deck(['--deck'], {}, missing))
            self.assertTrue(deck.is_deck([], {'SteamDeck': '1'}, missing))
            self.assertFalse(deck.is_deck([], {'SteamDeck': '0'}, missing))

    def test_game_mode(self):
        self.assertFalse(deck.game_mode({'XDG_CURRENT_DESKTOP': 'KDE'}))
        for environ in ({'XDG_CURRENT_DESKTOP': 'gamescope'}, {'GAMESCOPE_WAYLAND_DISPLAY': 'gamescope-0'}, {'SteamGamepadUI': '1'}):
            self.assertTrue(deck.game_mode(environ), environ)

    def test_the_presets_on_a_deck(self):
        with mock.patch.object(presets, 'DECK', True):
            self.assertEqual((presets.name_of('laptop'), presets.what_of('laptop')), ('Steam Deck', 'Made for this screen'))
            self.assertEqual(presets.name_of('high'), 'High')
            self.assertEqual((presets.first_choice('discrete'), presets.best_for('discrete', 24564)), ('laptop', 'laptop'))
            settings, ini = fresh()
            ini = put('laptop', settings, ini)
            self.assertEqual((settings['resolution'], settings['frame_rate']), ('1280x800', '30'))
            self.assertIn(settings['resolution'], tlg_run.RESOLUTIONS)
            self.assertEqual(tlg_run.loaded_upscaler(ini), 'off')
            self.assertEqual(presets.differing('laptop', settings, ini), set())
        self.assertEqual((presets.name_of('laptop'), presets.settings_of('laptop')['resolution']), ('Integrated graphics', '1280x720'))


if __name__ == '__main__':
    unittest.main()

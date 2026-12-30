# SPDX-License-Identifier: GPL-2.0-or-later
"""pad_core.py: what both launchers know about controllers, without a window: button names, combos, the quit key, and the helper
program (tlg-pad-tool) that reports connected controllers and their buttons line by line. Split from pad_page.py (30 Dec 2026)."""
import queue
import subprocess
import threading

import tlg_run

KINDS = {'ps3': 'DualShock 3 (PS3)', 'ps4': 'DualShock 4 (PS4)', 'ps5': 'DualSense (PS5)',
         'xbox360': 'Xbox 360', 'xboxone': 'Xbox One / Series', 'switchpro': 'Switch Pro', 'joycon': 'Joy-Con',
         'generic': 'Generic controller'}
# SDL_GamepadButton order (bit n of the helper's mask) and the SDL names TLG_PAD_MAP takes.
SDL_BUTTONS = ['a', 'b', 'x', 'y', 'back', 'guide', 'start', 'leftstick', 'rightstick', 'leftshoulder',
               'rightshoulder', 'dpup', 'dpdown', 'dpleft', 'dpright', 'misc1', 'paddle1', 'paddle2', 'paddle3',
               'paddle4', 'touchpad']
# What each SDL button is called on a PlayStation / Xbox pad.
PS_LABEL = ['Cross', 'Circle', 'Square', 'Triangle', 'Share', 'PS', 'Options', 'L3', 'R3', 'L1', 'R1',
            'D-pad up', 'D-pad down', 'D-pad left', 'D-pad right', 'Mute / Create', 'Paddle 1', 'Paddle 2',
            'Paddle 3', 'Paddle 4', 'Touchpad']
XBOX_LABEL = ['A', 'B', 'X', 'Y', 'View', 'Xbox', 'Menu', 'LS', 'RS', 'LB', 'RB', 'D-pad up', 'D-pad down',
              'D-pad left', 'D-pad right', 'Share', 'P1', 'P2', 'P3', 'P4', 'Touchpad']
# Drawing part lit by each SDL button.
DRAWING = {0: 'ButtonCross', 1: 'ButtonCircle', 2: 'ButtonSquare', 3: 'ButtonTriangle', 4: 'ShareButton',
           5: 'PSButton', 6: 'OptionsButton', 9: 'LeftShoulder', 10: 'RightShoulder', 11: 'DpadButtonTop',
           12: 'DpadButtonBottom', 13: 'DpadButtonLeft', 14: 'DpadButtonRight', 20: 'Touchpad'}
# Controller combos (tlg.ini pad_combo_*, tlg_settings.cpp ComboNames): name -> bit. Bits 0-20 are the
# SDL buttons, L2/R2 (the triggers) are bits 24/25, as in the game.
COMBO_BITS = {'cross': 0, 'circle': 1, 'square': 2, 'triangle': 3, 'l1': 9, 'r1': 10, 'l2': 24, 'r2': 25,
              'l3': 7, 'r3': 8, 'share': 4, 'options': 6, 'touchpad': 20, 'ps': 5, 'up': 11, 'down': 12,
              'left': 13, 'right': 14}
COMBO_LABELS = {'share': 'Share', 'options': 'Options', 'touchpad': 'Touchpad', 'ps': 'PS', 'cross': 'Cross',
                'circle': 'Circle', 'square': 'Square', 'triangle': 'Triangle', 'up': 'Up', 'down': 'Down',
                'left': 'Left', 'right': 'Right'}
# The same buttons on an Xbox pad (as XBOX_LABEL and the game's own names, tlg_settings.cpp ComboNames).
XBOX_COMBO_LABELS = dict(COMBO_LABELS, share='View', options='Menu', ps='Xbox', cross='A', circle='B',
                         square='X', triangle='Y', l1='LB', r1='RB', l2='LT', r2='RT', l3='LS', r3='RS')
COMBOS = (('pad_combo_quit', 'combo_quit', 'share+options'), ('pad_combo_menu', 'combo_menu', 'l2+r3'),
          ('pad_combo_qa', 'combo_qa', 'l1+l3'),
          ('pad_combo_photo', 'combo_photo', 'l3+r3'))
# Photo mode buttons (tlg.ini pad_photo_*, tlg_settings.h photo_*): one button each.
PHOTO_BUTTONS = (('pad_photo_shot', 'photo_shot', 'cross'), ('pad_photo_up', 'photo_up', 'r2'),
                 ('pad_photo_down', 'photo_down', 'l2'), ('pad_photo_fast', 'photo_fast', 'r1'),
                 ('pad_photo_slow', 'photo_slow', 'l1'), ('pad_photo_help', 'photo_help_key', 'up'),
                 ('pad_photo_world', 'photo_world_key', 'down'), ('pad_photo_sticks', 'photo_sticks_key', 'left'))


def parse_combo(text, fallback):
    bits = 0
    for part in (text or '').lower().split('+'):
        if part.strip() in COMBO_BITS:
            bits |= 1 << COMBO_BITS[part.strip()]
    if not bits and fallback:
        return parse_combo(fallback, '')
    return bits


def combo_text(bits):
    return '+'.join(name for name, bit in COMBO_BITS.items() if bits & (1 << bit))


# Keyboard quit key (tlg.ini quit_key, default ctrl+x): same rule as tlg_settings.cpp QuitKeyAllowed.
QUIT_KEY_DEFAULT = 'ctrl+x'


def quit_key_allowed(mods, key):
    if len(key) > 1 and key[0] == 'f' and key[1:].isdigit() and 1 <= int(key[1:]) <= 12:
        return key not in ('f9', 'f10') or bool(mods)
    return len(key) == 1 and key.isalnum() and key.isascii() and bool({'ctrl', 'alt'} & set(mods))


def parse_quit_key(text):
    # (mods, key), or None for off / not valid
    parts = [p for p in (text or '').replace(' ', '').lower().split('+') if p]
    mods = [m for m in ('ctrl', 'alt', 'shift') if m in parts]
    keys = [p for p in parts if p not in ('ctrl', 'alt', 'shift')]
    if len(keys) != 1 or not quit_key_allowed(mods, keys[0]):
        return None
    return mods, keys[0]


def quit_key_label(text):
    parsed = parse_quit_key(text)
    if not parsed:
        return None
    mods, key = parsed
    return '+'.join([m.capitalize() for m in mods] + [key.upper()])


def combo_label(bits, xbox=False):
    labels = XBOX_COMBO_LABELS if xbox else COMBO_LABELS
    return ' + '.join(labels.get(n, n.upper()) for n in combo_text(bits).split('+') if n)


# The game's PS4 buttons that take gamepad buttons, with their default SDL source (runtime_pad.c pad_map).
REMAP = [('cross', 'Cross', 'a'), ('circle', 'Circle', 'b'), ('square', 'Square', 'x'),
         ('triangle', 'Triangle', 'y'), ('l1', 'L1', 'leftshoulder'), ('r1', 'R1', 'rightshoulder'),
         ('l3', 'L3', 'leftstick'), ('r3', 'R3', 'rightstick'), ('options', 'Options', 'start'),
         ('touchpad_left', 'Touchpad (left)', 'misc1'), ('touchpad_right', 'Touchpad (right)', 'back'),
         ('up', 'D-pad up', 'dpup'),
         ('down', 'D-pad down', 'dpdown'), ('left', 'D-pad left', 'dpleft'), ('right', 'D-pad right', 'dpright')]
# Rows that also name what the button does in the game (TEXT keys).


class PadTool:
    """Runs tlg-pad-tool and turns its lines into a queue the page polls."""

    def __init__(self):
        self.lines = queue.Queue()
        self.process = None
        path = tlg_run.pad_tool()
        if not path:
            return
        flags = getattr(subprocess, 'CREATE_NO_WINDOW', 0)
        try:
            self.process = subprocess.Popen([str(path)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                            stderr=subprocess.DEVNULL, text=True, bufsize=1,
                                            env=tlg_run.pad_tool_env(), creationflags=flags)
        except OSError:
            self.process = None
            return
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        for line in self.process.stdout:
            self.lines.put(line.rstrip('\n'))

    def send(self, command):
        try:
            self.process.stdin.write(command + '\n')
            self.process.stdin.flush()
        except (OSError, AttributeError, ValueError):
            pass

    def stop(self):
        if self.process and self.process.poll() is None:
            self.send('quit')
            try:
                self.process.wait(1)
            except subprocess.TimeoutExpired:
                self.process.kill()
        self.process = None

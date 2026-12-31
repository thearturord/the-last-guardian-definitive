"""buttons.py: the Buttons page: which button or key does what. The controller is read through the port's own helper (out/tlg-pad-tool, the
game's SDL3), so it is laid out exactly as in the game; keys come from the window (Main.qml) as Qt keys and are stored by their SDL names."""
import queue

from PySide6.QtCore import Property, QObject, Qt, QTimer, Signal, Slot

import backend_paths  # noqa: F401
import pad_core
import tlg_run

# the game's buttons, sticks and motions, and what they do in this game when we know it
ACTIONS = [
    ("cross", "Cross", "jump"), ("circle", "Circle", ""), ("square", "Square", ""), ("triangle", "Triangle", "grab, hold on"), ("l1", "L1", ""), ("r1", "R1", "call Trico"),
    ("l2", "L2", ""), ("r2", "R2", ""), ("l3", "L3", ""), ("r3", "R3", ""), ("options", "Options", "menu"), ("touchpad_left", "Touchpad left", "photo mode"),
    ("touchpad_right", "Touchpad right", "pause"), ("up", "D-pad up", ""), ("down", "D-pad down", ""), ("left", "D-pad left", ""), ("right", "D-pad right", ""),
    ("move_up", "Left stick up", "walk"), ("move_down", "Left stick down", "walk back"), ("move_left", "Left stick left", "walk left"),
    ("move_right", "Left stick right", "walk right"), ("camera_up", "Right stick up", "camera"), ("camera_down", "Right stick down", "camera"),
    ("camera_left", "Right stick left", "camera"), ("camera_right", "Right stick right", "camera"), ("tilt_right", "Tilt right", ""), ("tilt_left", "Tilt left", ""),
    ("shake", "Shake", ""), ("walk", "Walk slowly", "hold"),
]
COMBO_TEXT = {"pad_combo_quit": "Quit the game (hold 2 seconds)", "pad_combo_menu": "Our menu in the game", "pad_combo_qa": "Test menu", "pad_combo_photo": "Photo mode"}
PHOTO_TEXT = {"pad_photo_shot": "Take a photo", "pad_photo_up": "Fly up", "pad_photo_down": "Fly down", "pad_photo_fast": "Fast (hold)", "pad_photo_slow": "Slow (hold)",
              "pad_photo_help": "Show or hide the help", "pad_photo_world": "Freeze the world", "pad_photo_sticks": "Sticks: camera or boy"}
K = Qt.Key
SPECIAL = {K.Key_Space: "Space", K.Key_Return: "Return", K.Key_Enter: "Return", K.Key_Tab: "Tab", K.Key_Backtab: "Tab", K.Key_Backspace: "Backspace", K.Key_Up: "Up",
           K.Key_Down: "Down", K.Key_Left: "Left", K.Key_Right: "Right", K.Key_Delete: "Delete", K.Key_Insert: "Insert", K.Key_Home: "Home", K.Key_End: "End",
           K.Key_PageUp: "PageUp", K.Key_PageDown: "PageDown", K.Key_CapsLock: "CapsLock", K.Key_Comma: "Comma", K.Key_Period: ".", K.Key_Minus: "-", K.Key_Equal: "=",
           K.Key_Slash: "/", K.Key_Semicolon: ";", K.Key_Apostrophe: "'", K.Key_BracketLeft: "[", K.Key_BracketRight: "]", K.Key_Backslash: "\\", K.Key_QuoteLeft: "`"}
KEYPAD = {K.Key_Enter: "Keypad Enter", K.Key_Return: "Keypad Enter", K.Key_Plus: "Keypad +", K.Key_Minus: "Keypad -", K.Key_Asterisk: "Keypad *", K.Key_Slash: "Keypad /",
          K.Key_Period: "Keypad .", K.Key_Comma: "Keypad .", K.Key_Delete: "Keypad .", K.Key_Insert: "Keypad 0", K.Key_End: "Keypad 1", K.Key_Down: "Keypad 2", K.Key_PageDown: "Keypad 3",
          K.Key_Left: "Keypad 4", K.Key_Clear: "Keypad 5", K.Key_Right: "Keypad 6", K.Key_Home: "Keypad 7", K.Key_Up: "Keypad 8", K.Key_PageUp: "Keypad 9"}
MODIFIER = {K.Key_Shift: "Shift", K.Key_Control: "Ctrl", K.Key_Alt: "Alt", K.Key_AltGr: "Alt"}
RIGHT_SCANCODES = {"Shift": (0x36, 62), "Ctrl": (0x11d, 105), "Alt": (0x138, 108)}     # Windows, X11 / Wayland
MOUSE = {Qt.MouseButton.LeftButton: "Mouse Left", Qt.MouseButton.MiddleButton: "Mouse Middle", Qt.MouseButton.RightButton: "Mouse Right",
         Qt.MouseButton.BackButton: "Mouse X1", Qt.MouseButton.ForwardButton: "Mouse X2"}


def key_name(key, modifiers=0, scancode=0):
    """The SDL name of a Qt key, or None (Esc cancels; the F keys are the port's own)."""
    try:
        key = Qt.Key(key)
    except ValueError:
        return None
    if modifiers & Qt.KeyboardModifier.KeypadModifier.value:
        if K.Key_0.value <= key.value <= K.Key_9.value:
            return f"Keypad {key.value - K.Key_0.value}"
        if key in KEYPAD:
            return KEYPAD[key]
    if key in MODIFIER:
        name = MODIFIER[key]
        return ("Right " if key == K.Key_AltGr or scancode in RIGHT_SCANCODES[name] else "Left ") + name
    if key in SPECIAL:
        return SPECIAL[key]
    if K.Key_A.value <= key.value <= K.Key_Z.value or K.Key_0.value <= key.value <= K.Key_9.value:
        return chr(key.value)
    return None


class Buttons(QObject):
    changed = Signal()
    padChanged = Signal()
    stateChanged = Signal()

    def __init__(self, launcher):
        super().__init__()
        self.launcher = launcher
        self.tool = None
        self.keep = False          # the Steam Deck's window: the controller moves through it, so the helper stays when this page closes
        self._pads, self._pending, self._expect, self._last = {}, None, 0, None
        self._state = {}
        self._waiting = ""         # what the next press sets: 'key:cross', 'pad:cross', 'combo:pad_combo_menu', 'photo:pad_photo_up', 'quit'
        self._mask, self._held = 0, 0
        self._drift = None
        self._note = ""
        self.timer = QTimer(self); self.timer.setInterval(33); self.timer.timeout.connect(self._poll)
        launcher.pads = lambda: list(self._pads.values())

    # ---------------------------------------------------------------- the lists
    @Slot(result="QVariantList")
    def actions(self):
        keys, pads = self.launcher.settings.get("key_map") or {}, self.launcher.settings.get("pad_map") or {}
        source = {button: default for button, _label, default in pad_core.REMAP}
        out = []
        for button, label, what in ACTIONS:
            pad = pads.get(button) or source.get(button, "")
            out.append({"id": button, "label": label, "what": what, "key": (keys.get(button) or tlg_run.DEFAULT_KEYS[button]).replace("|", " or "), "ownKey": bool(keys.get(button)),
                        "pad": self._pad_label(pad) if button in source else "", "ownPad": bool(pads.get(button)), "canPad": button in source})
        return out

    def _xbox(self):
        pad = self._pads.get(self._shown())
        return bool(pad) and pad["type"].startswith(("xbox", "generic"))

    def _pad_label(self, names):
        labels = pad_core.XBOX_LABEL if self._xbox() else pad_core.PS_LABEL
        return " or ".join(labels[pad_core.SDL_BUTTONS.index(n)] if n in pad_core.SDL_BUTTONS else n for n in names.split("|"))

    @Slot(result="QVariantList")
    def combos(self):
        ini = self.launcher._ini()
        rows = [{"id": "combo:" + key, "label": COMBO_TEXT[key], "value": pad_core.combo_label(pad_core.parse_combo(ini.get(key, default), default), self._xbox()),
                 "own": key in ini and ini[key] != default} for key, _text, default in pad_core.COMBOS]
        quit_key = ini.get("quit_key", pad_core.QUIT_KEY_DEFAULT)
        return rows + [{"id": "quit", "label": "Quit the game (keyboard)", "value": pad_core.quit_key_label(quit_key) or "Off", "own": quit_key != pad_core.QUIT_KEY_DEFAULT}]

    @Slot(result="QVariantList")
    def photo(self):
        ini = self.launcher._ini()
        return [{"id": "photo:" + key, "label": PHOTO_TEXT[key], "value": pad_core.combo_label(pad_core.parse_combo(ini.get(key, default), default), self._xbox()),
                 "own": key in ini and ini[key] != default} for key, _text, default in pad_core.PHOTO_BUTTONS]

    def _get_waiting(self): return self._waiting
    waiting = Property(str, _get_waiting, notify=changed)
    def _get_note(self): return self._note
    note = Property(str, _get_note, notify=changed)

    # ---------------------------------------------------------------- setting one
    @Slot(str)
    def listen(self, what):
        self._waiting = "" if what == self._waiting else what
        state = self._state.get(self._shown())
        self._mask, self._held = self._pressed(state) if state else 0, 0
        self._note = ""
        self.changed.emit()

    def _done(self):
        self._waiting = ""; self.changed.emit()

    def _set_key(self, button, name):
        keys = {k: v for k, v in (self.launcher.settings.get("key_map") or {}).items() if k != button}
        if name and name != tlg_run.DEFAULT_KEYS[button]:
            keys[button] = name
        self.launcher.settings["key_map"] = keys; tlg_run.save_settings(self.launcher.settings)
        self.launcher.write_ini({"key_map": tlg_run.key_map_spec(keys)})      # tlg.ini wins (tlg_run.INI_KEYS)

    @Slot(int, int, int, result=bool)
    def keyPressed(self, key, modifiers, scancode):
        """A key went down while the page listens; True when it was taken."""
        if not self._waiting:
            return False
        if key == K.Key_Escape.value:
            self._done(); return True
        if self._waiting.startswith("key:"):
            name = key_name(key, modifiers, scancode)
            if name:
                self._set_key(self._waiting[4:], name); self._done()
            return True
        if self._waiting == "quit":
            if key in (k.value for k in MODIFIER):
                return True
            letter = f"f{key - K.Key_F1.value + 1}" if K.Key_F1.value <= key <= K.Key_F12.value else (key_name(key) or "").lower()
            mods = [name for name, flag in (("ctrl", Qt.KeyboardModifier.ControlModifier), ("alt", Qt.KeyboardModifier.AltModifier), ("shift", Qt.KeyboardModifier.ShiftModifier))
                    if modifiers & flag.value]
            if pad_core.quit_key_allowed(mods, letter):
                self.launcher.write_ini({"quit_key": "+".join([*mods, letter])}); self._done()
            else:
                self._note = "Take Ctrl or Alt with a letter or number, or an F key."; self.changed.emit()
            return True
        return False

    @Slot(int, result=bool)
    def mousePressed(self, button):
        if not self._waiting.startswith("key:"):
            return False
        name = MOUSE.get(Qt.MouseButton(button))
        if name:
            self._set_key(self._waiting[4:], name); self._done()
        return True

    @Slot(int, int, result=bool)
    def wheelTurned(self, x, y):
        if not self._waiting.startswith("key:"):
            return False
        self._set_key(self._waiting[4:], ("Wheel Up" if y > 0 else "Wheel Down") if y else ("Wheel Left" if x > 0 else "Wheel Right")); self._done()
        return True

    @Slot(str)
    def reset(self, what):
        """Back to how it was: 'key:cross', 'pad:cross', a combo, or 'all'."""
        s = self.launcher.settings
        if what == "all":
            s["key_map"], s["pad_map"] = {}, {}; tlg_run.save_settings(s)
            tlg_run.drop_ini_keys(self.launcher.ini_path(), ("key_map", "quit_key", *(c[0] for c in pad_core.COMBOS), *(p[0] for p in pad_core.PHOTO_BUTTONS)))
            self.launcher._ini_stamp = None
        elif what.startswith("key:"):
            self._set_key(what[4:], "")
        elif what.startswith("pad:"):
            s["pad_map"] = {k: v for k, v in (s.get("pad_map") or {}).items() if k != what[4:]}; tlg_run.save_settings(s)
        else:
            tlg_run.drop_ini_keys(self.launcher.ini_path(), (what.split(":")[-1] if ":" in what else "quit_key",)); self.launcher._ini_stamp = None
        self._done()

    # ---------------------------------------------------------------- the controller
    @Slot()
    def start(self):
        if self.tool is None:
            self.tool = pad_core.PadTool()
        self.timer.start()

    @Slot()
    def stop(self):
        """The Buttons page closes."""
        if self.keep:
            self.cancel()
        else:
            self.release()

    def release(self):
        """Stops the helper: the controller is not read any more."""
        self.timer.stop(); self._waiting = ""
        if self.tool:
            self.tool.stop(); self.tool = None
        self._state = {}
        self.changed.emit()

    @Slot()
    def cancel(self):
        """No longer waiting for a press."""
        self._done()

    def held(self):
        """[(pressed bits, left stick x, left stick y)] of every controller."""
        return [(self._pressed(s), s[1] / 32767, s[2] / 32767) for s in self._state.values()]

    def _shown(self):
        guid = self.launcher.settings.get("pad_guid", "auto")
        if guid not in ("", "auto"):
            return next((pid for pid, p in self._pads.items() if p["guid"] == guid), None)
        return self._last if self._last in self._pads else next(iter(self._pads), None)

    def _pressed(self, state):
        point = int(self.launcher.settings.get("trigger_threshold", 12)) / 100
        return state[0] | (1 << 24 if state[5] / 32767 > point else 0) | (1 << 25 if state[6] / 32767 > point else 0)

    def _poll(self):
        if not self.tool or not self.tool.process:
            return
        changed = False
        while True:
            try:
                line = self.tool.lines.get_nowait()
            except queue.Empty:
                break
            if line.startswith("pads "):
                self._pending, self._expect = {}, int(line.split()[1])
                if self._expect == 0:
                    self._pads, self._pending, changed = {}, None, True
            elif line.startswith("pad ") and self._pending is not None:
                pid, kind, guid, gyro, rumble, name = line[4:].split("\t", 5)
                self._pending[int(pid)] = dict(type=kind, guid=guid, gyro=gyro == "1", rumble=rumble == "1", name=name)
                if len(self._pending) == self._expect:
                    self._pads, self._pending, changed = self._pending, None, True
            elif line.startswith("state "):
                parts = line.split(); pid = int(parts[1])
                now = (int(parts[2], 16), *map(int, parts[3:9])); before = self._state.get(pid); self._state[pid] = now
                if before and self._last != pid and (now[0] & ~before[0] or any(abs(v) > 16000 for v in now[1:5])):
                    self._last, changed = pid, True
        if changed:
            self._state = {pid: s for pid, s in self._state.items() if pid in self._pads or self._pending is not None}
            self.padChanged.emit(); self.changed.emit(); self.launcher._bump()
        state = self._state.get(self._shown())
        if state:
            self._take(state)
        self.stateChanged.emit()

    def _take(self, state):
        pressed = self._pressed(state)
        if self._drift:
            self._drift[1] = max(self._drift[1], abs(state[1]) / 32767, abs(state[2]) / 32767)
            self._drift[2] = max(self._drift[2], abs(state[3]) / 32767, abs(state[4]) / 32767)
            self._drift[0] -= 1
            if self._drift[0] <= 0:
                _, left, right = self._drift; self._drift = None
                zones = [min(50, max(5, int(v * 100 * 1.25 + 2.999))) for v in (left, right)]   # a margin over the drift
                self.launcher.settings["stick_deadzone"], self.launcher.settings["stick_deadzone_right"] = zones
                tlg_run.save_settings(self.launcher.settings); self.launcher._bump()
                self._note = f"Drift at rest: left {left * 100:.1f} %, right {right * 100:.1f} %. Dead zones are now {zones[0]} % and {zones[1]} %."; self.changed.emit()
        if not self._waiting:
            return
        new = pressed & ~self._mask; self._mask &= pressed
        if self._waiting.startswith("pad:"):
            bit = next((b for b in range(len(pad_core.SDL_BUTTONS)) if new & (1 << b) and b != 5), None)       # the PS / Xbox button stays the port's own
            if bit is not None:
                button = self._waiting[4:]; default = next(d for b, _l, d in pad_core.REMAP if b == button); s = self.launcher.settings
                pads = {k: v for k, v in (s.get("pad_map") or {}).items() if k != button}
                if pad_core.SDL_BUTTONS[bit] != default:
                    pads[button] = pad_core.SDL_BUTTONS[bit]
                s["pad_map"] = pads; tlg_run.save_settings(s); self._done()
        elif self._waiting.startswith(("combo:", "photo:")):
            key = self._waiting.split(":")[1]; single = self._waiting.startswith("photo:")
            allowed = sum(1 << b for b in pad_core.COMBO_BITS.values())
            self._held |= new & allowed
            if self._held and not pressed & self._held:          # all let go: what was held together is the combo
                count = bin(self._held).count("1")
                if single or count >= 2:
                    bits = self._held if not single else self._held & -self._held
                    self.launcher.write_ini({key: pad_core.combo_text(bits)}); self._done()
                else:
                    self._held = 0; self._note = "Press two or more buttons together."; self.changed.emit()

    @Slot()
    def rumble(self):
        if self.tool and self._shown() is not None:
            self.tool.send(f"rumble {self._shown()}")

    @Slot()
    def checkDrift(self):
        if self._state.get(self._shown()):
            self._drift = [90, 0.0, 0.0]; self._note = "Leave both sticks alone…"; self.changed.emit()    # about 3 s of samples

    def _get_pad(self):
        pad = self._pads.get(self._shown())
        if not tlg_run.pad_tool():
            return {"name": "", "text": "The controller helper (tlg-pad-tool) is missing: build the port again."}
        if not pad:
            return {"name": "", "text": "No controller found. Connect one; it shows up here at once."}
        return {"name": pad["name"], "text": pad_core.KINDS.get(pad["type"], pad["type"]), "rumble": pad["rumble"]}
    pad = Property("QVariantMap", _get_pad, notify=padChanged)

    def _get_state(self):
        s = self._state.get(self._shown())
        if not s:
            return {"on": False}
        bits = self._pressed(s)
        return {"on": True, "lx": s[1] / 32767, "ly": s[2] / 32767, "rx": s[3] / 32767, "ry": s[4] / 32767, "l2": s[5] / 32767, "r2": s[6] / 32767,
                "pressed": pad_core.combo_label(bits & ((1 << 21) - 1 | 3 << 24), self._xbox())}
    state = Property("QVariantMap", _get_state, notify=stateChanged)

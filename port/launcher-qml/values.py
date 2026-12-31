"""values.py: reads and writes one setting of the launcher by its row key (rows.py), and knows its choices. A plain class the Launcher object
(backend.py) inherits: settings.json through tlg_run, tlg.ini (shared with the game's own menu) through tlg_run.read_ini / update_ini."""
import backports_table
import langpack
import pad_core
import tlg_run

ITEMS = {item.key: item for item in backports_table.ITEMS}
FLAGS = {flag[0]: flag for flag in tlg_run.DEBUG_FLAGS}
# on/off keys of tlg.ini that are not in backports_table, with the game's default (tlg_settings.h)
INI_SWITCH = {"audio_mute": 0, "audio_surround": 0, "hide_hints": 0, "photo_invert_y": 1, "photo_hdr": 1, "trophy_popup": 0}
INI_NUMBER = {"lod_bias": -4}
SETTINGS_NUMBER = ("stick_deadzone", "stick_deadzone_right", "trigger_threshold", "vram_budget_mb")
# Shadows far away: three keys of tlg.ini in one row. Under 100 % distance everything farther away has no shadow at all, so no preset goes there
FAR = {"full": {"shadow_distance": 100, "shadow_lite": 0, "shadow_stagger": 0}, "lighter": {"shadow_distance": 100, "shadow_lite": 1, "shadow_stagger": 1}, "shorter": {"shadow_distance": 75, "shadow_lite": 0, "shadow_stagger": 0},
       "shortest": {"shadow_distance": 50, "shadow_lite": 1, "shadow_stagger": 1}}
FAR_DEFAULT = {"shadow_distance": 100, "shadow_lite": 0, "shadow_stagger": 0}
SHORT = {  # shorter words than the table's, for a row of choices
    "lamp_turns": [("1", "Every picture"), ("2", "Every 2nd"), ("3", "Every 3rd")],
    "feather_count": [("100", "All"), ("50", "Half"), ("33", "A third")],
    "fog_detail": [("100", "Full"), ("50", "Half")],
    "frames_queued": [("1", "1"), ("2", "2"), ("0", "Any")],
    "slow_motion": [("0", "Keep"), ("1", "Skip")],
    "credits_fps": [("30", "30 (best)"), ("60", "60"), ("0", "No limit")],
    "fps_limit": [("0", "No limit"), ("30", "30"), ("60", "60"), ("90", "90"), ("120", "120"), ("240", "240")],
}
FIXED = {
    "menu_confirm": [("cross", "Cross"), ("circle", "Circle")],
    "button_icons": [("0", "Automatic"), ("1", "PlayStation"), ("2", "Xbox"), ("3", "Keyboard and mouse")],
    "gpu_readbacks": [("2", "Precise"), ("1", "Relaxed"), ("0", "Off")],
    "soundtrack_speakers": [("stereo", "Stereo"), ("surround", "5.1")],
}


class Values:
    """What the rows show and set beyond backend.Launcher's own special rows."""

    def ini_path(self):
        path = tlg_run.user_dir() / "tlg.ini"
        path.parent.mkdir(parents=True, exist_ok=True)
        return path

    def _ini(self):
        """tlg.ini, read again only when the file changed (every row asks for it)."""
        path = tlg_run.user_dir() / "tlg.ini"
        try:
            stat = path.stat(); stamp = (str(path), stat.st_mtime_ns, stat.st_size)
        except OSError:
            stamp = (str(path), 0, 0)
        if getattr(self, "_ini_stamp", None) != stamp:
            self._ini_values, self._ini_stamp = tlg_run.read_ini(path), stamp
        return dict(self._ini_values)

    def write_ini(self, values):
        tlg_run.update_ini(self.ini_path(), values)
        self._ini_stamp = None      # two writes within one tick of the file clock

    # ------------------------------------------------------------------ reading
    def row_value(self, key):
        """The value of a row, or None when it is one of the Launcher's own."""
        ini, s = self._ini(), self.settings
        if key.startswith("on:"):
            name = key[3:]
            return tlg_run.ini_int(ini, name, int(ITEMS[name].default)) != 0
        if key.startswith("flag:"):
            return tlg_run.debug_flag_on(s, key[5:])
        if key == "shadows_far":
            now = {k: tlg_run.ini_int(ini, k, d) for k, d in FAR_DEFAULT.items()}
            return next((name for name, want in FAR.items() if want == now), "custom")
        if key == "draw_size":
            return s.get("draw_size") if s.get("draw_size") in ("ps4pro", "three_quarters") else ""
        if key == "monitor":
            return f"{s.get('display_name', '')}|{int(s.get('display_index', -1))}" if s.get("display_name") else ""
        if key == "texture_pack":
            packs = tlg_run.texture_packs(tlg_run.texpack_dir(s)); current = ini.get("texture_pack", "off")
            if current.isdigit():        # older tlg.ini: a 1-based index
                current = packs[int(current) - 1] if 0 < int(current) <= len(packs) else "off"
            return current if current in packs else "off"
        if key == "audio_device":
            return ini.get("audio_device", "")
        if key in ("button_icons",):
            return str(tlg_run.ini_int(ini, key, 0))
        if key in INI_SWITCH:
            return tlg_run.ini_int(ini, key, INI_SWITCH[key]) != 0
        if key in INI_NUMBER:
            return tlg_run.ini_int(ini, key, INI_NUMBER[key])
        if key == "pad_guid":
            return str(s.get("pad_guid") or "auto")
        if key in ITEMS and key not in ("upscaler", "preset", "frame_generation", "shadow_scale", "engine_preset"):
            item = ITEMS[key]
            stored = (None if s.get(key) is None else "1" if s.get(key) else "0") if item.store == "launcher" else ini.get(key)
            value = backports_table.normalize(item, stored)
            value = item.default if value is None else value
            if item.vtype == "bool":
                return value not in (None, "0")
            return float(value) if item.vtype in ("int", "float") else value
        return None

    # ------------------------------------------------------------------ writing
    def set_row(self, key, val):
        """Writes a row; False when it is one of the Launcher's own."""
        s = self.settings
        if key.startswith("on:"):
            name = key[3:]
            if val:
                back = int(s.get("strength", {}).get(name, 100))
                self.write_ini({name: back or 100})
            else:
                now = tlg_run.ini_int(self._ini(), name, int(ITEMS[name].default))
                if now:         # the strength comes back when it is switched on again
                    s["strength"] = {**(s.get("strength") or {}), name: now}; tlg_run.save_settings(s)
                self.write_ini({name: 0})
        elif key.startswith("flag:"):
            name = key[5:]
            s["debug_flags"] = {**(s.get("debug_flags") or {}), name: bool(val)}
            tlg_run.save_settings(s)
        elif key == "shadows_far":
            if val in FAR:
                self.write_ini(FAR[val])
        elif key == "draw_size":
            s["draw_size"] = val if val in ("ps4pro", "three_quarters") else ""; tlg_run.save_settings(s)
        elif key == "monitor":
            name, _, index = str(val).rpartition("|")
            s["display_name"], s["display_index"] = (name, int(index)) if name else ("", -1)
            tlg_run.save_settings(s)
        elif key in ("texture_pack", "audio_device", "button_icons"):
            self.write_ini({key: val})
        elif key in INI_SWITCH:
            self.write_ini({key: 1 if val else 0})
        elif key in INI_NUMBER:
            self.write_ini({key: int(round(float(val)))})
        elif key in SETTINGS_NUMBER:
            s[key] = int(round(float(val))); tlg_run.save_settings(s)
        elif key in ("mouse_enabled", "mouse_invert_y"):
            s[key] = bool(val); tlg_run.save_settings(s); self.write_ini({key: int(bool(val))})   # tlg.ini wins for the mouse (tlg_run.INI_KEYS)
        elif key == "menu_confirm":
            s[key] = "circle" if val == "circle" else "cross"; tlg_run.save_settings(s); self.write_ini({key: s[key]})
        elif key in ITEMS and key not in ("upscaler", "preset", "frame_generation", "shadow_scale", "engine_preset"):
            item = ITEMS[key]
            if item.vtype == "bool":
                text = "1" if val else "0"
            elif item.vtype == "float":
                text = f"{float(val):.2f}"
            elif item.vtype == "int":
                text = str(int(round(float(val))))
            else:
                text = str(val)
            if item.store == "launcher":
                s[key] = text != "0"; tlg_run.save_settings(s)
            else:
                self.write_ini({key: text})
        else:
            return False
        return True

    # ------------------------------------------------------------------ choices
    def row_options(self, key):
        s = self.settings
        if key == "shadows_far":
            rows = [["full", "Full"], ["lighter", "Lighter"], ["shorter", "75 %"], ["shortest", "50 %"]]
            return rows + [["custom", "Own mix"]] if self.row_value(key) == "custom" else rows
        if key == "draw_size":
            size = tlg_run.console_render_resolution({**s, "draw_size": "ps4pro"}, {"aa_row": "1", "dlaa": "0"})
            less = tlg_run.console_render_resolution({**s, "draw_size": "three_quarters"}, {"aa_row": "1", "dlaa": "0"})
            return [["", "Full size"]] + ([["ps4pro", f"As on PS4 Pro ({size.replace('x', ' × ')})" if size else "As on PS4 Pro"]] if size or s.get("draw_size") == "ps4pro" else []) + [["three_quarters", f"Three quarters ({less.replace('x', ' × ')})"]]
        if key == "monitor":
            rows = [["", "Main display"]]
            for d in self._displays or []:
                details = f"{d['size']}, {d['hz']} Hz" if d["hz"] else d["size"]
                rows.append([f"{d['name']}|{d['index']}", f"{d['index'] + 1}: {d['name']} ({details})"])
            now = self.row_value(key)
            if now and now not in [r[0] for r in rows]:
                rows.append([now, f"{s.get('display_name')} (not connected)"])
            return rows
        if key == "texture_pack":
            return [["off", "Off"]] + [[p, p] for p in tlg_run.texture_packs(tlg_run.texpack_dir(s))]
        if key == "audio_device":
            try:
                names = [n for n in (tlg_run.user_dir() / "audio_devices.txt").read_text(encoding="utf-8").splitlines() if n]
            except OSError:
                names = []
            now = self.row_value(key)
            return [["", "System default"]] + [[n, n] for n in names + ([now] if now and now not in names else [])]
        if key == "ui_language":
            return [["auto", "System language"]] + [[code, name] for code, (name, _path) in sorted(langpack.available().items(), key=lambda x: (x[0] != "en", x[1][0]))]
        if key == "pad_guid":
            rows = [["auto", "Automatic (the one used last)"]]
            for pad in self.pads():
                rows.append([pad["guid"], f"{pad['name']}  ·  {pad_core.KINDS.get(pad['type'], pad['type'])}"])
            now = self.row_value(key)
            return rows if now in [r[0] for r in rows] else rows + [[now, "Your controller (not connected)"]]
        if key in FIXED:
            return [list(x) for x in FIXED[key]]
        if key in SHORT:
            return [list(x) for x in SHORT[key]]
        if key in ITEMS:
            return [list(x) for x in ITEMS[key].choices]
        return None

    def pads(self):
        return []

    def shown(self, when):
        """Is a row of rows.py with this condition shown now?"""
        if when == "upscaler":
            return self._upscaler() != "off"
        if when == "no_upscaler":
            return self._upscaler() == "off"
        if when == "draw_size":        # an upscaler has its own row for it
            return self._upscaler() == "off"
        return True

    def usable(self, when):
        """Is it usable (else greyed)?"""
        if when == "not30":
            return tlg_run.frame_rate(self.settings) != "30"
        if when == "new_renderer":
            return self._renderer() == "vulkan"
        return True

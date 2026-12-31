"""backend.py: what the new launcher's controls do. The game logic is the port's own (port/launcher: tlg_run.py and its
helpers): the same settings.json, tlg.ini and start-up steps as the old launcher, so both launchers can be used side by side.
QML reads values with value(key) and option lists with options(key), and writes with setValue(key, value)."""
import json
import os
import sys
import threading
import time
from pathlib import Path

from PySide6.QtCore import Property, QObject, QUrl, Signal, Slot
from PySide6.QtGui import QDesktopServices

from backend_paths import PORT  # noqa: E402,F401  (puts the port's launcher/ and scripts/ on sys.path)
import tlg_run  # noqa: E402
import game_image  # noqa: E402
import preset_share  # noqa: E402
import game_check  # noqa: E402
import game_merge  # noqa: E402
import gameart  # noqa: E402
import logtail  # noqa: E402
import savemanager  # noqa: E402
import start_points  # noqa: E402
import practice_save  # noqa: E402
import gfxlogic  # noqa: E402
import presets  # noqa: E402
import rows  # noqa: E402
import values  # noqa: E402

LANGUAGE_NAMES = {
    "auto": "System language", "en": "English", "fr": "Français", "fr_CA": "Français (Canada)", "de": "Deutsch", "it": "Italiano",
    "es_ES": "Español (España)", "es_LA": "Español (Latinoamérica)", "pt_PT": "Português (Portugal)", "pt_BR": "Português (Brasil)",
    "nl": "Nederlands", "ru": "Русский", "fi": "Suomi", "sv": "Svenska", "da": "Dansk", "no": "Norsk", "pl": "Polski", "tr": "Türkçe",
    "ar": "العربية", "ko": "한국어", "zh_TW": "繁體中文", "zh_CN": "简体中文", "ja": "日本語",
}
DISPLAY = [("Fullscreen", "Fullscreen"), ("Borderless", "Borderless"), ("Windowed", "Window")]
FRAME_RATES = [("30", "30"), ("60", "60"), ("120", "120"), ("unlocked", "Max")]
# Anti-aliasing: the plain (non-AI) ones. tlg.ini holds them as dlaa=0 + game_smaa (the game's own SMAA, or none) and dlaa=1 + upscaler=taa
# (the port's TAA). Off = no AA at all on both renderers (Classic clears the game's SMAA; the new engine runs the engine's own "no AA" mode 0).
AA_PLAIN = [("off", "Off"), ("smaa", "SMAA"), ("taa", "TAA")]
# Upscaler: the AI / temporal upscalers (dlaa=1 + upscaler=dlss / fsr3 / fsr4). While one runs the plain anti-aliasing is off: the upscaler is the AA.
# FSR 3.1 and FSR 4 are two choices (owner 2026-12-09): both renderers run FSR 4 (the Vulkan renderer's native_vkb_fsr4.cpp, Classic's vk_fsr4.cpp)
UPSCALERS = [("off", "Off"), ("dlss", "DLSS"), ("fsr3", "FSR 3.1"), ("fsr4", "FSR 4")]
PRESETS = [("0", "DLAA"),("1", "Quality"), ("2", "Balanced"), ("3", "Performance"), ("4", "Ultra performance")]
RENDERERS = [("default", "Classic"), ("vulkan", "Vulkan")]
# Frame generation (tlg.ini frame_generation: 0 off, 1 DLSS, 2 FSR, as the in-game menu): one made-up image between two game frames. Options carry a
# third and fourth item when they can be greyed: usable, and why not (the files they need are missing)
FRAME_GENERATION = [("0", "Off"), ("1", "DLSS"), ("2", "FSR")]
# NVIDIA Reflex (settings.json reflex -> TLG_REFLEX, Vulkan renderer only): Auto = on while DLSS frame generation runs
REFLEX = [("auto", "Auto"), ("on", "On"), ("boost", "Boost"), ("off", "Off")]
# Engine mode (issue 88, tlg.ini engine_preset, read at the start): how the engine spreads its work, never the look. Automatic: by the graphics card in use
ENGINE_MODES = [("auto", "Automatic"), ("dedicated", "Dedicated"), ("integrated", "Integrated")]
# the test switches (tlg_run.DEBUG_FLAGS) in words
FLAG_NAMES = {
    "log_gpu": "GPU messages", "log_vk_fault": "GPU crash report", "log_writes": "Game memory writes", "log_page_history": "Page history", "log_perf_diag": "GPU wait report",
    "log_stop_report": "Slow frame report", "flag_hdr_hint_rule": "HDR hint box rule", "flag_bind_guard": "Bind guard", "flag_reinit_lock": "Re-init lock",
    "flag_fault_nodrain": "Fault no-drain", "flag_pipeline_binaries": "Pipeline binaries", "flag_object_motion": "Object motion", "flag_granule": "Group buffer memory",
    "flag_sema_fast": "Faster thread signals", "flag_vk_validation": "Vulkan validation", "game_tail_climb": "Tail climb fix", "game_trophy_test": "Trophy test",
    "rdna_memory_priority": "RDNA2: memory priority", "rdna_wave64": "RDNA2: wave64", "rdna_sem_spin": "RDNA2: short spin-wait", "rdna_submit_draws": "RDNA2: early draw submit",
    "deck_job_sleep": "Steam Deck: workers sleep", "deck_sr2_edge": "Steam Deck: order with sleeping workers",
}
# Shadow sharpness and texture filtering: tlg.ini numbers with their own words
STEPS = {
    "shadow_scale": (1, [("0", "Low"), ("1", "Medium"), ("2", "High")]),
    "aniso": (16, [("0", "Game"), ("2", "2×"), ("4", "4×"), ("8", "8×"), ("16", "16×")]),
}
# keys kept in tlg.ini (the game's own file, also changed by the in-game menu); everything else is in settings.json
INI_KEYS = ("aa", "upscaler", "preset", "frame_generation")


def pretty_point(stage, area):
    s = stage.split("_", 1)[-1]; a = area.strip("_").split("_", 1)[-1].replace("_001", "")
    return f"{s}: {a.replace('_', ' ')}"


class Launcher(values.Values, QObject):
    statusChanged = Signal()
    busyChanged = Signal()
    valuesChanged = Signal()
    artChanged = Signal()
    problemsChanged = Signal()     # the game folder check (and the update merge offer) changed; declared before the properties that use it

    def __init__(self, deck=False, game_mode=False):
        """deck: the Steam Deck's window is shown; game_mode: in Steam's Game Mode, where no file chooser or browser can be used."""
        QObject.__init__(self)
        presets.DECK = self._deck = deck
        self._game_mode = game_mode
        self._fresh = not tlg_run.config_path().is_file() and not (tlg_run.user_dir() / "tlg.ini").is_file()
        self.settings = tlg_run.load_settings()
        self._card = None         # (vendor, device, name) of the graphics card in use, found in the background
        self._card_kind = ""      # 'integrated' / 'discrete'
        self._vram = None         # MB
        self._displays = None     # the monitors, found in the background
        if not self._fresh and (off := presets.no_upscaler_yet(self._ini())):
            self.write_ini(off)   # an upscaler is the player's own choice: without this Play would pick one (tlg_run.select_first_aa)
        self._dev_rows = rows.developer(values.ITEMS, tlg_run.DEBUG_FLAGS, FLAG_NAMES)
        self._status = ""
        self._busy = False
        self._point = ""          # developer tools: a start point for the next Play ('' = from the save)
        self._gpus = None
        self._art = {}            # art.json of the pictures read from the player's game (gameart.py)
        self._problems = []       # game_check.Problem list of the current game folder
        self._merge_offer = {}    # base + update found in two folders: what merging them would do (game_merge.py)
        self._revision = 0        # bumped when the resolution or the anti-aliasing changes (the upscaling row reads both)
        self._art_lock = threading.Lock()
        threading.Thread(target=self._first_look, daemon=True).start()
        threading.Thread(target=self._look_at_pc, daemon=True).start()

    # ---------------------------------------------------------------- the game's own pictures (never shipped)
    ART_DIR = tlg_run.config_path().parent / "art"

    def load_art(self):
        """Uses the pictures already read from this game, or reads them in the background (logos first, then the
        loading engravings); the window shows each as soon as it exists."""
        game = self.settings.get("game_dir", "")
        try:
            archive = game_image.game_path(game, gameart.ARCHIVE) if game else None
            present = archive is not None and archive.stat().st_size > 0
        except (OSError, RuntimeError):        # RuntimeError: a .zar the game's own program cannot open
            present = False
        if not present:
            self._art = {}; self.artChanged.emit(); return
        if gameart.is_current(self.ART_DIR, archive):
            try:
                self._art = json.loads((self.ART_DIR / "art.json").read_text(encoding="utf-8"))
                self.artChanged.emit(); return
            except (OSError, ValueError):
                pass
        threading.Thread(target=self._read_art, args=(archive,), daemon=True).start()

    def _read_art(self, archive):
        if not self._art_lock.acquire(blocking=False):
            return                      # already reading
        try:
            def progress(done, total, name):
                self._set_status(f"Reading the game's pictures… {done} of {total}")
                if done == len(gameart.LOGOS):      # the logos are written: show them while the pictures follow
                    self._art = {"logos": {k: f"{k}.png" for k in gameart.LOGOS if (self.ART_DIR / f"{k}_ink.png").is_file()},
                                 "loading": []}
                    self.artChanged.emit()
            self._art = gameart.extract(archive, self.ART_DIR, progress)
            self.refresh_status()
            self.artChanged.emit()
        except RuntimeError as error:
            if "deleted" not in str(error):     # "Signal source has been deleted": the window closed while reading; nothing to show
                raise
        except Exception as error:  # noqa: BLE001  a damaged or unexpected archive: the launcher just has no pictures
            self._art = {}
            self._set_status(f"Could not read the game's pictures: {error}")
            self.artChanged.emit()
        finally:
            self._art_lock.release()

    def _art_url(self, name):
        return QUrl.fromLocalFile(str(self.ART_DIR / name)).toString() if name else ""

    def _logo_name(self):
        logos = self._art.get("logos", {})
        key = "title_ja" if self.settings.get("game_language") == "ja" else "title_en"
        return logos.get(key) or logos.get("title_en") or ""

    def _get_logo(self):        # white, as the game shows it (over the vignette's dark corner)
        return self._art_url(self._logo_name())

    def _get_logo_ink(self):    # in the engravings' ink, for plain paper
        name = self._logo_name()
        return self._art_url(name.replace(".png", "_ink.png")) if name else ""

    def _get_pictures(self):
        return [self._art_url(name) for name in self._art.get("loading", [])]

    def _get_papers(self):
        return list(self._art.get("paper", []))

    def _get_mask(self):
        return self._art_url(self._art.get("mask", ""))

    logo = Property(str, _get_logo, notify=artChanged)
    logoInk = Property(str, _get_logo_ink, notify=artChanged)
    pictures = Property("QVariantList", _get_pictures, notify=artChanged)
    papers = Property("QVariantList", _get_papers, notify=artChanged)     # each picture's paper colour (its top-left pixel)
    mask = Property(str, _get_mask, notify=artChanged)

    # ---------------------------------------------------------------- state for QML
    def _get_status(self): return self._status
    def _get_busy(self): return self._busy
    status = Property(str, _get_status, notify=statusChanged)
    busy = Property(bool, _get_busy, notify=busyChanged)

    def _get_deck(self): return self._deck
    def _get_game_mode(self): return self._game_mode
    deck = Property(bool, _get_deck, constant=True)
    gameMode = Property(bool, _get_game_mode, constant=True)

    revisionChanged = Signal()

    def _get_revision(self):
        return self._revision

    revision = Property(int, _get_revision, notify=revisionChanged)    # rows whose options depend on other settings re-read on a change

    def _bump(self):
        self._revision += 1
        self.revisionChanged.emit()

    def _set_status(self, text):
        self._status = text; self.statusChanged.emit()

    def _set_busy(self, on):
        self._busy = on; self.busyChanged.emit()

    def _look_at_pc(self):
        """The graphics card and the monitors (each a small program: not in the window's thread), and on a fresh install the first preset."""
        try:
            self._gpus = tlg_run.gpu_list()
            self._card = tlg_run.gpu_card(self.settings)
            name = self._card[2] if self._card else ""
            kinds = {n: k for n, k in self._gpus}
            self._card_kind = kinds.get(name) or next((k for k in ("discrete", "integrated") if k in kinds.values()), "")
            if self._fresh and presets.CHOSEN not in self.settings:
                if self._deck:       # the Deck's window has no row for it
                    self.settings["display_mode"] = "Fullscreen"
                self._apply_preset(presets.first_choice(self._card_kind))
            self._bump()
            self._vram = gfxlogic.detect_vram_mb(name or None)
            self._displays = tlg_run.display_list()
            self._bump()
        except RuntimeError as error:
            if "deleted" not in str(error):
                raise

    def _first_look(self):
        """Is the game running already? Asked before anything reads the game folder: a .zar is read by the game's own program, and Windows'
        process list does not tell the two apart. While it runs Play stays off; when it ends the launcher is as if just opened."""
        running = tlg_run.game_running()
        if running:
            self._set_busy(True); self._set_status("The game is already running")
        self.load_art()
        if not running:
            self.refresh_status()
            return
        while os.name != "nt" and tlg_run.game_running():
            time.sleep(2)
        if os.name != "nt":
            self._set_busy(False); self.refresh_status()

    def refresh_status(self):
        """Checks the game folder in the background (game_check: missing files, the update, cut-off archives, the version,
        the disc); the window lists the problems with their fixes above Play, and Play stays off while one is an error."""
        if not tlg_run.PROBE.is_file():
            self._set_status("Game not built yet: " + tlg_run.PROBE.name)
        elif not self.settings.get("game_dir"):
            self._set_status("Choose the game folder in Advanced settings")
        else:
            self._set_status("Checking the game folder…")
        threading.Thread(target=self._check_folder, args=(self.settings.get("game_dir", ""),), daemon=True).start()

    def _check_folder(self, game_dir):
        try:
            found = game_check.check(game_dir)
        except Exception as error:  # noqa: BLE001  the check itself failed: say so, do not block Play on it
            found = [game_check.Problem("check_failed", "warning", "The game folder could not be checked", str(error))]
        if game_dir != self.settings.get("game_dir", ""):
            return                      # the folder changed meanwhile: its own check reports
        self._problems = [p for p in found if p.key != "no_folder"]     # no folder: the status line says it
        self._merge_offer = self._find_merge(game_dir, {p.key for p in found})
        self.problemsChanged.emit()
        if not tlg_run.PROBE.is_file() or not game_dir or self._busy:
            return                      # those keep their own status line ("not built", "choose…", "Playing")
        errors = [p for p in found if p.level == "error"]
        self._set_status("The game folder needs a fix" if errors else "Ready")

    # ---------------------------------------------------------------- update in its own folder: merging it (game_merge.py)
    @staticmethod
    def _offer(p):
        return {"found": True, "base": str(p.base), "update": str(p.update), "files": p.files,
                "size": f"{p.size / 2**30:.1f} GB" if p.size >= 2**30 else f"{p.size / 2**20:.0f} MB",
                "sameDrive": p.same_drive, "enough": p.enough, "backup": str(p.backup)}

    def _find_merge(self, game_dir, keys):
        """The merge the window offers for this folder: base + update found next to each other, or what to pick by hand."""
        if not keys & {"no_update", "update_only"}:
            return {}
        try:
            pair = game_merge.find_pair(game_dir)
            if pair:
                return self._offer(game_merge.plan(*pair))
        except OSError:
            pass
        return {"found": False, "need": "base" if "update_only" in keys else "update"}

    def _get_merge_offer(self):
        return dict(self._merge_offer)

    mergeOffer = Property("QVariantMap", _get_merge_offer, notify=problemsChanged)

    @Slot(QUrl)
    def chooseUpdateFolder(self, url):
        """The player points at the update folder by hand (it was not next to the game)."""
        base, update = self.settings.get("game_dir", ""), url.toLocalFile()
        reason = game_merge.check_update_folder(base, update)
        if reason:
            self._set_status(reason); return
        try:
            self._merge_offer = self._offer(game_merge.plan(base, update))
        except OSError as error:
            self._set_status(f"Cannot read the update folder: {error}"); return
        self.problemsChanged.emit()

    @Slot()
    def mergeUpdate(self):
        offer = self._merge_offer
        if self._busy or not offer.get("found"):
            return
        self._set_busy(True)
        threading.Thread(target=self._merge, args=(offer["base"], offer["update"]), daemon=True).start()

    def _merge(self, base, update):
        try:
            game_merge.merge(base, update, lambda done, total, name: self._set_status(f"Merging the update… {done} of {total}"))
            self._set_busy(False)
            self._merge_offer = {}
            if self.settings.get("game_dir") != base:
                self.setValue("game_dir", base)        # the update folder was chosen: the merged game is the base folder now
            else:
                self.refresh_status()
            self.valuesChanged.emit()
        except OSError as error:
            self._set_busy(False)
            self._set_status(f"Merge stopped: {error}. Run it again to carry on.")
        except RuntimeError as error:
            if "deleted" not in str(error):
                raise

    def _get_problems(self):
        return [{"level": p.level, "title": p.title, "fix": p.fix} for p in self._problems]

    def _get_has_errors(self):
        return any(p.level == "error" for p in self._problems) or not self.settings.get("game_dir")

    problems = Property("QVariantList", _get_problems, notify=problemsChanged)
    hasErrors = Property(bool, _get_has_errors, notify=problemsChanged)

    # ---------------------------------------------------------------- values
    # ---------------------------------------------------------------- anti-aliasing and upscaler (one tlg.ini model: dlaa, upscaler, game_smaa)
    def _upscaler(self):
        """The upscaler tlg.ini runs: dlss, fsr3 or fsr4 (dlaa=1 with that upscaler, as the game loads it), else off."""
        up = tlg_run.loaded_upscaler(self._ini())
        return up if up in ("dlss", "fsr3", "fsr4", "xess") else "off"

    def _plain_choice(self):
        """The plain anti-aliasing: what tlg.ini runs when no upscaler does, else the one remembered for when the upscaler goes off."""
        ini = self._ini()
        if self._upscaler() == "off":
            if tlg_run.loaded_upscaler(ini) == "taa":
                choice = "taa"
            else:
                choice = "smaa" if tlg_run.ini_int(ini, "game_smaa", 1) != 0 else "off"
        else:
            choice = self.settings.get("aa_plain", "smaa")
        return choice if choice in ("off", "smaa", "taa") else "smaa"

    @staticmethod
    def _plain_ini(choice):
        if choice == "taa":
            return {"aa_row": 1, "dlaa": 1, "upscaler": "taa", "game_smaa": 1}
        return {"aa_row": 1, "dlaa": 0, "game_smaa": 0 if choice == "off" else 1}

    def _renderer(self):
        r = str(self.settings.get("renderer", tlg_run.DEFAULT_SETTINGS.get("renderer", "default")))
        return r if r in ("default", "vulkan") else "default"

    def _fsr4_option(self):
        """FSR 4, greyed out while it cannot run: its model files (fsr4_shaders) are missing, or the game's last check of the graphics card
        (tlg.ini fsr4_supported, written by both renderers) said no. No check yet (a fresh tlg.ini): offered. The game falls back to FSR 3.1
        itself when FSR 4 fails, so a greyed choice is only a hint."""
        if not tlg_run.fsr4_installed():
            return ["fsr4", "FSR 4", False, "the FSR 4 model files (fsr4_shaders) are not next to the launcher"]
        if tlg_run.ini_int(self._ini(), "fsr4_supported", -1) == 0:
            return ["fsr4", "FSR 4", False, "the game found that this graphics card cannot run FSR 4"]
        return ["fsr4", "FSR 4", True, ""]

    @staticmethod
    def _needs_files(value, name, files):
        """An option greyed out (third item false, the fourth says why) while a file it loads is not next to the game."""
        missing = tlg_run.missing_files(files)
        if not missing:
            return [value, name, True, ""]
        return [value, name, False, f"{', '.join(missing)} {'is' if len(missing) == 1 else 'are'} not in the game folder"]

    # ---------------------------------------------------------------- the presets of the start screen (presets.py)
    def _apply_preset(self, name):
        ini = self._ini()
        write, gone = presets.apply(name, self.settings, ini)
        tlg_run.save_settings(self.settings)
        path = self.ini_path()
        tlg_run.drop_ini_keys(path, gone)
        self.write_ini(write)

    @Slot(str)
    def pickPreset(self, name):
        if name in presets.ORDER and not self._busy:
            self._apply_preset(name); self.valuesChanged.emit(); self._bump()

    @Slot(result="QVariantList")
    def presets(self):
        best = presets.best_for(self._card_kind, self._vram)
        return [{"id": n, "name": presets.name_of(n), "what": presets.what_of(n), "best": n == best, "gpu": presets.LOAD[n][0], "cpu": presets.LOAD[n][1],
                 "look": presets.LOAD[n][2]} for n in presets.ORDER]

    @Slot(result=str)
    def preset(self):
        return presets.current(self.settings, self._ini())

    def _differing_rows(self):
        name = self.preset()
        if not name:
            return []
        keys = presets.differing(name, self.settings, self._ini())
        found = []
        for r in rows.all_rows():
            behind = set(r["keys"]) | ({r["key"][3:]} if r["key"].startswith("on:") else set())
            if r["fold"] and r["key"] in ("ssao", "ssr", "motion_blur", "bloom"):
                continue           # its on/off row stands for it
            if behind & keys:
                found.append(r["key"]); keys = keys - behind
        return found

    @Slot(result="QVariantList")
    def changedRows(self):
        """The rows that are not what the chosen preset set."""
        return self._differing_rows()

    # ---------------------------------------------------------------- the rows (rows.py)
    @Slot(str, result="QVariantList")
    def rows(self, group):
        found = self._dev_rows if group == "developer" else rows.START if group == "start" else rows.BY_GROUP.get(group, [])
        return [r for r in found if r["key"] not in rows.DECK_HIDDEN] if self._deck else found

    @Slot(result="QVariantList")
    def groups(self):
        return [list(g) for g in rows.GROUPS]

    @Slot(result=str)
    def inGameNote(self):
        return rows.IN_GAME

    @Slot(str, result=bool)
    def rowShown(self, when):
        return self.shown(when)

    @Slot(str, result=bool)
    def rowUsable(self, when):
        return self.usable(when)

    @Slot(str, result="QVariant")
    def value(self, key):
        s = self.settings
        if key == "aa":
            return self._plain_choice()
        if key == "upscaler":
            return self._upscaler()
        if key == "preset":
            return str(tlg_run.quality_preset(self._ini()))
        if key == "frame_generation":
            v = str(self._ini().get("frame_generation", "0"))
            return v if v in ("0", "1", "2") else "0"
        if key == "hdr":
            # tlg.ini hdr10 (off by default, as the game: TlgSettings hdr{false}); the game outputs HDR10 only while Windows HDR is on for the screen
            return tlg_run.ini_int(self._ini(), "hdr10", 0) != 0
        if key == "engine_preset":
            v = str(self._ini().get("engine_preset", "auto"))
            return v if v in dict(ENGINE_MODES) else "auto"
        if key in STEPS:
            # the nearest offered value at or below the file's (the game rounds the same way: 3 filters as 2x, 3 shadows as 4096)
            default, choices = STEPS[key]
            n = tlg_run.ini_int(self._ini(), key, default)
            offered = [v for v, _name in choices if int(v) <= n]
            return offered[-1] if offered else choices[0][0]
        found = self.row_value(key)
        if found is not None:
            return found
        if key == "gpu_id":
            return str(s.get("gpu_id", -1))
        if key == "start_point":
            return self._point
        if key == "game_language":
            return s.get("game_language", "auto")
        if key == "last_save":
            return self.last_save()
        v = s.get(key, tlg_run.DEFAULT_SETTINGS.get(key))
        return v if isinstance(v, (bool, int, float)) else str(v)

    @Slot(str, "QVariant")
    def setValue(self, key, val):
        if key == "start_point":
            self._point = str(val); return
        if key == "hdr":
            self.write_ini({"hdr10": 1 if val else 0}); self._bump()
            return
        if key == "engine_preset":
            self.write_ini({"engine_preset": val if val in dict(ENGINE_MODES) else "auto"}); self._bump()
            return
        if key in STEPS:
            self.write_ini({key: int(val)}); self._bump(); return
        if self.set_row(key, val):
            self._bump(); return
        if key in INI_KEYS:
            if key == "preset":
                self.write_ini({"preset": int(val)})
            elif key == "frame_generation":
                self.write_ini({"frame_generation": int(val)})
            elif key == "aa":
                # the plain anti-aliasing: remembered apart (an upscaler takes tlg.ini's upscaler slot), written while no upscaler runs
                self.settings["aa_plain"] = str(val); tlg_run.save_settings(self.settings)
                if self._upscaler() == "off":
                    self.write_ini(self._plain_ini(str(val)))
            elif val == "off":
                # upscaler off: the plain anti-aliasing comes back, at the native size (no upscaler: a smaller frame would only get the game's
                # own bilinear enlarge)
                self.write_ini({**self._plain_ini(self._plain_choice()), "preset": 0})
            else:
                up = val if val in ("dlss", "fsr3", "fsr4", "xess") else "fsr3"
                first = presets.FIRST_QUALITY.get(self.preset(), presets.FIRST_QUALITY_ELSE) if self._upscaler() == "off" else None
                self.write_ini({"aa_row": 1, "dlaa": 1, "upscaler": up, **({} if first is None else {"preset": first})})
            self._bump()
            return
        if key == "gpu_id":
            val = int(val)
        elif key in ("mouse_sensitivity",):
            val = round(float(val), 2)
        self.settings[key] = val
        tlg_run.save_settings(self.settings)
        if key == "mouse_sensitivity":      # tlg.ini wins over settings.json for the mouse (the in-game menu changes it there too)
            self.write_ini({"mouse_sensitivity": f"{val:.2f}"})
        if key == "game_dir":
            self.refresh_status(); self.valuesChanged.emit(); self.load_art()
        if key == "game_language":
            self.artChanged.emit()          # Japanese shows the Japanese title
        self._bump()                        # render sizes follow the screen size, made-up pictures are off at 30 FPS, the preset's line counts the changes

    @Slot(str, result="QVariantList")
    def options(self, key):
        """[[value, label], ...] for a choice"""
        if key == "display_mode": return [list(x) for x in DISPLAY]
        if key == "frame_rate": return [list(x) for x in FRAME_RATES]
        if key == "aa":
            return [list(x) for x in AA_PLAIN]
        if key == "upscaler":
            rows = []
            for value, name in UPSCALERS:
                if value == "dlss" and self._deck and self._upscaler() != "dlss":
                    continue            # no NVIDIA card in a Deck (kept while chosen, so it can be switched away from)
                if value == "dlss":
                    rows.append(self._needs_files(value, name, tlg_run.DLSS_FILES))
                elif value == "fsr3":
                    rows.append([value, f"FSR {tlg_run.FSR_VERSION.get(self._renderer(), '3.1')}" if self._renderer() == "vulkan" else name])
                elif value == "fsr4":
                    rows.append(self._fsr4_option())
                else:
                    rows.append([value, name])
            if os.name == "nt" or self._upscaler() == "xess":     # Intel's XeSS is Windows only; where it cannot run the game takes FSR 3.1 itself
                rows.append(["xess", "XeSS"])
            return rows
        if key == "reflex": return [list(x) for x in REFLEX]
        if key == "engine_preset": return [list(x) for x in ENGINE_MODES]
        if key == "shadow_scale" and self._renderer() != "vulkan":
            # the Classic Engine has no 1024 shadow maps (it keeps 2048 for them)
            return [[v, name, v != "0", "New engine only" if v == "0" else ""] for v, name in STEPS[key][1]]
        if key in STEPS: return [list(x) for x in STEPS[key][1]]
        if key == "frame_generation":
            rows = []
            for value, name in FRAME_GENERATION:
                if value == "1" and self._deck and self.value(key) != "1":
                    continue
                if value == "1":
                    rows.append(self._needs_files(value, name, tlg_run.DLSS_FG_FILES))
                elif value == "2":
                    rows.append([value, f"FSR {tlg_run.FSR_VERSION.get(self._renderer(), '3.1')}"])
                else:
                    rows.append([value, name])
            return rows
        if key == "preset":
            # the render size each level gives at the chosen output size (tlg_run.render_resolution: what the launcher patches the game to)
            size = tlg_run.resolution(self.settings)
            rows = []
            for value, name in PRESETS:
                if value == "0":
                    # the upscaler as anti-aliasing only, at the output size: DLAA for DLSS (owner: not "Native")
                    name = "DLAA" if self._upscaler() == "dlss" else "FSR AA"
                render = tlg_run.render_resolution(size, int(value))
                rows.append([value, f"{name}  ·  {render.replace('x', ' × ')}" if render else f"{name}  ·  {size.replace('x', ' × ')}"])
            return rows
        if key == "renderer": return [list(x) for x in RENDERERS]
        if key == "resolution": return [[r, tlg_run.resolution_label(r).replace(" (16:9)", "")] for r in tlg_run.RESOLUTIONS]
        if key == "game_language":
            return [[k, LANGUAGE_NAMES.get(k, k)] for k in tlg_run.game_language_choices(self.settings)]
        if key == "gpu_id":
            if self._gpus is None:
                self._gpus = tlg_run.gpu_list()
            return [["-1", "Automatic"]] + [[str(i), name] for i, (name, _kind) in enumerate(self._gpus)]
        if key == "start_point":
            return [["", "From the save"]] + [[f"{s}:{a}", pretty_point(s, a)] for s, a in start_points.POINTS]
        return self.row_options(key) or []

    def last_save(self):
        try:
            slots = savemanager.list_slots(tlg_run.user_dir())
        except Exception:
            return ""
        if not slots:
            return "No save yet"
        t = max(s["time"] for s in slots)
        age = time.time() - t
        hours = int(age // 3600)
        when = ("just now" if age < 120 else f"{int(age // 60)} minutes ago" if age < 3600
                else f"{hours} hour{'s' if hours > 1 else ''} ago" if age < 86400
                else time.strftime("%d %b %Y", time.localtime(t)))
        return f"Last played {when}"

    # ---------------------------------------------------------------- buttons
    @Slot()
    def openLogs(self):
        tlg_run.LOG_DIR.mkdir(parents=True, exist_ok=True); tlg_run.open_external(tlg_run.LOG_DIR)

    @Slot()
    def openLastLog(self):
        logs = sorted(tlg_run.LOG_DIR.glob("run-*.log"))
        if logs: tlg_run.open_external(logs[-1])
        else: self._set_status("No game log yet")

    @Slot()
    def openUserFolder(self):
        tlg_run.user_dir().mkdir(parents=True, exist_ok=True); tlg_run.open_external(tlg_run.user_dir())

    @Slot(QUrl)
    def setGameFolder(self, url):
        self.setValue("game_dir", url.toLocalFile())

    @Slot()
    def play(self):
        if self._busy:
            return
        problems = tlg_run.check_game(self.settings.get("game_dir", ""))
        if tlg_run.blocking(problems) or self._get_has_errors():
            self.refresh_status(); return
        self._set_busy(True)
        threading.Thread(target=self._run, args=(self._point,), daemon=True).start()

    def _run(self, point):
        practice = False
        try:
            self._set_status("Preparing the game…")
            tlg_run.prepare(self.settings, log=lambda line: None)
            header = [f"Frame rate: requested {tlg_run.frame_rate(self.settings)}, applied {tlg_run.applied_frame_rate}", "Launcher: new (QML)"]
            if point:
                practice_save.begin(tlg_run.user_dir(), point); practice = True
            process, log = tlg_run.launch(self.settings, header=header, detached=True,
                                          extra_env={"TLG_START_POINT": point} if point else None)
            self._set_status("Playing")
            while process.poll() is None:
                time.sleep(0.5)
            code = process.returncode
            self._set_status("Ready" if code == 0 else f"The game stopped with code {code}: see the log")
        except Exception as error:  # shown in the window, the launcher keeps running
            self._set_status(f"Could not start: {error}")
        finally:
            if practice:
                try: practice_save.end(tlg_run.user_dir())
                except OSError as error: self._set_status(f"Practice save not restored: {error}")
            self._set_busy(False)
            self.valuesChanged.emit()

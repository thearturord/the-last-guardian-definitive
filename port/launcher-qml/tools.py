"""tools.py: what stands behind the pages of Extras and Developer: own presets, saves, soundtrack, trophies, help, benchmark. The work is done by
the port's own helpers (port/launcher); this object runs them off the window's thread and tells the window how it goes.
One line of text (`message`) at a time, shown on the page that asked."""
import subprocess
import tempfile
import threading
import time
from pathlib import Path

from PySide6.QtCore import Property, QObject, QUrl, Signal, Slot

import backend_paths  # noqa: F401  (puts the port's launcher/ on sys.path)
import benchmark
import disc_check
import game_image
import preset_share
import report
import savemanager
import soundtrack
import tlg_run
import trophy_key
import update_check

# report.py's rows ask the launcher for their words
REPORT_TEXT = {
    "rep_unknown": "unknown", "rep_yes": "yes", "rep_no": "no", "rep_row_version": "Port version", "rep_row_game": "Game", "rep_row_os": "System", "rep_row_cpu": "CPU",
    "rep_row_ram": "RAM", "rep_row_gpu": "GPU", "rep_row_driver": "Driver", "rep_gpu_none": "not detected (vulkaninfo missing or no Vulkan driver)", "rep_h_hw": "Hardware and version",
    "rep_h_log": "Log summary", "rep_h_known": "Known problems for this GPU", "rep_no_log": "No log attached.",
    "rep_footer": "Report generated locally by the launcher; user names in paths were replaced by <user>.",
    "rep_attach_zip": "The full report is long: please attach the .zip saved by the launcher to this issue.", "rep_fps": "FPS: average {avg} (lowest {lo}, highest {hi}; {n} samples)",
    "rep_worst": "Worst frame: {ms} ms", "rep_no_fps": 'FPS: no "Frame stats" lines in this log', "rep_no_events": "No Fault:, STOP: or FREEZE: lines in this log.",
    "rep_issue_title": "Problem report: {gpu}",
}
TROPHY_TEXT = {"ok": "The key works: {names} trophy names found. Saved.", "wrong": "This key does not open the trophy file. Not saved.",
               "format": "A key is 32 letters and digits (0-9, A-F). Not saved.", "nofile": "Saved, but not checked: there is no trophy file in the game folder.",
               "cleared": "Key removed: the trophies are numbered."}
SAVE_TEXT = {"save_game_running": "Close the game first.", "save_backup_no_space": "There is not enough free space for a backup.", "save_backup_failed": "The backup failed: {0}",
             "save_restore_failed": "Putting it back failed: {0}", "save_backup_missing": "This backup is gone."}


def words(key, **fmt):
    return REPORT_TEXT.get(key, key).format(**fmt) if fmt else REPORT_TEXT.get(key, key)


def size_text(count):
    return f"{count / 2**30:.1f} GB" if count >= 2**30 else f"{count / 2**20:.0f} MB" if count >= 2**20 else f"{max(1, count // 1024)} KB"


def clock(seconds):
    return f"{int(seconds) // 60}:{int(seconds) % 60:02d}"


class Tools(QObject):
    messageChanged = Signal()
    workingChanged = Signal()
    listsChanged = Signal()
    musicChanged = Signal()
    benchChanged = Signal()
    updateChanged = Signal()

    def __init__(self, launcher):
        super().__init__()
        self.launcher = launcher
        self._message, self._working, self._page = "", False, ""
        self._tracks, self._tracks_game = None, None
        self._music, self._track, self._paused, self._at, self._length = None, -1, False, 0.0, 0.0
        self._bench, self._bench_text, self._bench_at, self._bench_zip = None, "", 0.0, None
        self._stop = threading.Event()
        self._update = None
        if launcher.settings.get("update_check", True):
            threading.Thread(target=self._look_for_update, daemon=True).start()

    # ---------------------------------------------------------------- the message line and work in the background
    def _get_message(self): return self._message
    def _get_working(self): return self._working
    message = Property(str, _get_message, notify=messageChanged)
    working = Property(bool, _get_working, notify=workingChanged)

    def _say(self, text):
        self._message = text; self.messageChanged.emit()

    @Slot(str)
    def enter(self, page):
        """A page opened: what another page had to say does not belong here."""
        self._page = page; self._say("")

    def _do(self, text, work):
        """Runs work() in the background; its answer (a text) is the message."""
        if self._working:
            return
        self._working = True; self.workingChanged.emit(); self._say(text)
        page = self._page

        def run():
            try:
                answer = work()
            except savemanager.SaveError as error:
                answer = SAVE_TEXT.get(error.key, error.key).format(getattr(error, "detail", ""))
            except RuntimeError as error:
                if "deleted" in str(error):
                    return                # the window closed meanwhile
                answer = f"That did not work: {error}"
            except Exception as error:  # noqa: BLE001  shown, the launcher keeps running
                answer = f"That did not work: {error}"
            self._working = False; self.workingChanged.emit()
            if page == self._page:
                self._say(answer or "")
            self.listsChanged.emit()
        threading.Thread(target=run, daemon=True).start()

    def _game_dir(self):
        return self.launcher.settings.get("game_dir", "")

    # ---------------------------------------------------------------- own presets
    def _preset_folder(self):
        return tlg_run.user_dir() / "presets"

    @Slot(result="QVariantList")
    def ownPresets(self):
        folder = self._preset_folder()
        return [p.stem for p in sorted(folder.glob("*.ini"))] if folder.is_dir() else []

    @Slot(str)
    def savePreset(self, name):
        saved = preset_share.save_game_preset(self._preset_folder(), name, self.launcher._ini())
        self._say(f"Saved as “{saved}”. It is in the game menu too." if saved else "Use another name: letters, digits, spaces, - or _.")
        self.listsChanged.emit()

    @Slot()
    def savePresetNow(self):
        """A preset named after the date and time: on a Steam Deck nothing needs typing."""
        name = time.strftime("%Y-%m-%d %H-%M")
        if name in self.ownPresets():
            name = time.strftime("%Y-%m-%d %H-%M-%S")
        self.savePreset(name)

    @Slot(str)
    def loadPreset(self, name):
        found = dict(preset_share.game_presets(self._preset_folder())).get(name)
        if found:
            self.launcher.write_ini(found); self.launcher._bump(); self._say(f"“{name}” is set.")

    @Slot(str)
    def deletePreset(self, name):
        path = self._preset_folder() / f"{name}.ini"
        if path.is_file() and path.parent == self._preset_folder():
            path.unlink(); self._say(f"“{name}” is deleted.")
        self.listsChanged.emit()

    @Slot(QUrl)
    def exportPreset(self, url):
        states = tlg_run.experimental_states(self.launcher.settings)
        path = Path(url.toLocalFile())
        name = path.name[:-len(preset_share.SUFFIX)] if path.name.endswith(preset_share.SUFFIX) else path.stem
        try:
            made = preset_share.write_preset(preset_share.export_preset(self.launcher.settings, states, name, port_version=update_check.shown_version(tlg_run.PORT_DIR) or ""), path)
            self._say(f"Saved: {made.name}. Nothing of your PC is in it.")
        except OSError as error:
            self._say(f"That did not work: {error}")

    @Slot(QUrl)
    def importPreset(self, url):
        preset, problems = preset_share.read_preset(url.toLocalFile())
        if preset is None:
            self._say("This file is no preset of this game."); return
        settings = self.launcher.settings
        states = tlg_run.experimental_states(settings)
        preset_share.apply_preset(preset, settings, states)
        tlg_run.save_experimental(settings, states); self.launcher._ini_stamp = None
        if "upscaler" in self.launcher._ini():     # the file names the upscaler only; tlg.ini also wants to know that one runs
            self.launcher.write_ini({"aa_row": 1, "dlaa": 0 if self.launcher._ini()["upscaler"] == "off" else 1})
        self.launcher._bump()
        self._say(f"“{preset.get('name') or 'The preset'}” is set." + (f" {len(problems)} entries of it are unknown here and were left out." if problems else ""))

    # ---------------------------------------------------------------- saves
    @Slot(result="QVariantList")
    def backups(self):
        try:
            return [{"name": b["name"], "when": time.strftime("%d %b %Y, %H:%M", time.localtime(b["time"])), "size": size_text(b["size"])}
                    for b in savemanager.list_backups(tlg_run.user_dir())]
        except OSError:
            return []

    @Slot()
    def backup(self):
        def work():
            made = savemanager.backup_now(tlg_run.user_dir())
            return "There are no saves yet." if made["path"] is None else "Your saves are the same as in the newest backup." if made["reused"] else "Your saves are backed up."
        self._do("Backing up…", work)

    @Slot(str)
    def restore(self, name):
        def work():
            savemanager.restore_backup(tlg_run.user_dir(), name)
            self.launcher.valuesChanged.emit()
            return "The backup is back in place. What was there before is kept as a backup too."
        self._do("Putting the backup back…", work)

    @Slot()
    def openSaves(self):
        folder = tlg_run.user_dir() / "savedata"
        folder.mkdir(parents=True, exist_ok=True); tlg_run.open_external(folder)

    # ---------------------------------------------------------------- soundtrack
    @Slot()
    def readMusic(self):
        game = self._game_dir()
        if self._tracks is not None and self._tracks_game == game:
            return
        self._tracks_game = game

        def work():
            self._tracks = soundtrack.scan(game, tlg_run.user_dir() / "cache") if game else []
            self.musicChanged.emit()
            return "" if self._tracks else "No music found. Choose the game folder first."
        self._do("Reading the music from your game…", work)

    @Slot(result="QVariantList")
    def tracks(self):
        out, stage = [], None
        for i, t in enumerate(self._tracks or []):
            if t["stage"] != stage:            # a heading for each part of the story
                stage = t["stage"]; out.append({"index": -1, "head": soundtrack.readable(stage) if "_" in stage else stage, "name": "", "length": ""})
            name = soundtrack.readable(t["name"]) if t.get("name") else f"Soldier fight, layer {t['layer']}" if t.get("layer") else ""
            out.append({"index": i, "head": "", "name": f"Piece {t['number']}" + (f"  ·  {name}" if name else ""),
                        "length": clock(t["seconds"])})
        return out

    def _send(self, command):
        try:
            if self._music:
                self._music.stdin.write(command + "\n"); self._music.stdin.flush()
        except (OSError, ValueError):
            pass

    @Slot(int)
    def playTrack(self, index):
        tracks = self._tracks or []
        tool = tlg_run.music_tool()
        self.stopMusic()
        if not 0 <= index < len(tracks) or self.launcher.busy:
            return
        out = Path(tempfile.gettempdir()) / "tlg-soundtrack.at9"
        try:
            soundtrack.extract(self._tracks_game, tracks[index], out)
            self._music = subprocess.Popen([str(tool), str(out), str(int(self.launcher.settings.get("soundtrack_volume", 80))), "--track",
                                            self.launcher.settings.get("soundtrack_speakers", "stereo")], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                           stderr=subprocess.DEVNULL, env=tlg_run.pad_tool_env(), text=True, bufsize=1, creationflags=tlg_run.NO_WINDOW) if tool else None
        except Exception:  # noqa: BLE001  a damaged archive: this piece only
            self._music = None
        if not self._music:
            self._say("This piece could not be played."); return
        self._track, self._paused, self._at, self._length = index, False, 0.0, float(tracks[index]["seconds"])
        self.musicChanged.emit()
        threading.Thread(target=self._listen, args=(self._music, index), daemon=True).start()

    def _listen(self, process, index):
        try:
            for line in process.stdout:
                if process is not self._music:
                    return
                parts = line.split()
                if parts[:1] == ["pos"] and len(parts) == 3:
                    self._at, self._length = float(parts[1]), float(parts[2]); self.musicChanged.emit()
                elif parts[:1] == ["end"]:
                    self.playTrack(index + 1)      # on to the next piece, like an album
                    return
            if process is self._music:
                self.stopMusic()
        except (RuntimeError, ValueError):
            pass

    @Slot()
    def pauseMusic(self):
        if self._music:
            self._paused = not self._paused
            self._send("pause" if self._paused else "resume"); self.musicChanged.emit()

    @Slot(float)
    def seekMusic(self, to):
        self._at = to; self._send(f"seek {to:.2f}"); self.musicChanged.emit()

    @Slot(int)
    def setVolume(self, value):
        self.launcher.settings["soundtrack_volume"] = int(value); tlg_run.save_settings(self.launcher.settings); self._send(f"volume {int(value)}")

    @Slot(str)
    def setSpeakers(self, mode):
        self.launcher.settings["soundtrack_speakers"] = mode; tlg_run.save_settings(self.launcher.settings)
        if self._music:
            at, index = self._at, self._track
            self.playTrack(index); self.seekMusic(at)

    @Slot()
    def stopMusic(self):
        process, self._music = self._music, None
        self._track, self._at = -1, 0.0
        self.musicChanged.emit()
        if process:
            try:
                process.stdin.write("quit\n"); process.stdin.flush(); process.wait(1)
            except (OSError, ValueError, subprocess.TimeoutExpired):
                process.kill()

    def _get_music(self):
        tracks = self._tracks or []
        return {"track": self._track, "paused": self._paused, "at": self._at, "length": max(self._length, 0.1), "clock": f"{clock(self._at)} / {clock(self._length)}",
                "count": len(tracks), "minutes": round(sum(t["seconds"] for t in tracks) / 60), "volume": int(self.launcher.settings.get("soundtrack_volume", 80)),
                "speakers": self.launcher.settings.get("soundtrack_speakers", "stereo")}
    music = Property("QVariantMap", _get_music, notify=musicChanged)

    # ---------------------------------------------------------------- trophies
    @Slot(result=bool)
    def hasTrophyKey(self):
        return bool(self.launcher._ini().get("trophy_key"))

    @Slot(str)
    def saveTrophyKey(self, text):
        """The key is checked against the game's own trophy file first; it stays in tlg.ini and the launcher settings and is never shown again."""
        folder = Path(game_image.safe_files_dir(self._game_dir())) / "sce_sys" if self._game_dir() else Path("")
        result, names = trophy_key.check(folder, text)
        if result not in ("format", "wrong"):
            key = "".join(text.split())
            self.launcher.settings["trophy_key"] = key  # the copy for a new version (tlg_run.keep_trophy_key); without it a removed key would come back
            self.launcher.write_ini({"trophy_key": key}); tlg_run.save_settings(self.launcher.settings)
        self._say(TROPHY_TEXT[result].format(names=names)); self.listsChanged.emit()

    # ---------------------------------------------------------------- help
    @Slot()
    def reportProblem(self):
        """report.py: PC, a summary of the newest log and known problems; user names are taken out. The form on GitHub opens filled in, nothing is sent
        by itself; the full report goes into a .zip in the logs folder, for the player to attach."""
        def work():
            names = report.own_names(); logs = report.list_logs(tlg_run.LOG_DIR)
            log_text, log_name = (report.read_log(logs[0])[0], logs[0].name) if logs else (None, "")
            try:
                info = report.gather((tlg_run.PORT_DIR, tlg_run.REPO_DIR), tlg_run.LOG_DIR, self._game_dir(), savemanager.read_sfo,
                                     {"cpu": lambda: report.cpu_info(lambda: tlg_run.cpu_missing_sets(lambda line: None))})
            except Exception:  # noqa: BLE001  the report still goes out, with fewer rows
                info = None
            rows = report.hardware_rows(info, words) if info else []
            summary = report.summary_lines(report.summarize_log(log_text), words) if log_text else []
            gpu = info.get("gpu") if info else None
            known = report.known_for(report.load_known_issues(), gpu)
            for k in known:
                k["title"] = k["title"]["en"]
            full = report.redact(report.markdown_report(rows, summary, log_name, known, "", words), names)[0]
            short = report.redact(report.short_report(rows, summary, words), names)[0]
            url = report.issue_url(words("rep_issue_title", gpu=gpu["name"] if gpu else "unknown"), full, short)[0]
            clean = report.redact(log_text, names)[0] if log_text else None
            try:
                disc = report.redact(disc_check.report(self._game_dir()), names)[0] if self._game_dir() else None
            except Exception:  # noqa: BLE001
                disc = None
            name = "report-" + time.strftime("%Y%m%d-%H%M%S") + ".zip"
            if report.leftover_home_paths((clean or "") + full + (disc or ""), names):
                return "The report still held a folder name of yours, so it was not saved. Please report this by hand."
            tlg_run.LOG_DIR.mkdir(parents=True, exist_ok=True)
            report.write_zip(tlg_run.LOG_DIR / name, full, clean, log_name, disc)
            tlg_run.open_external(tlg_run.LOG_DIR); tlg_run.open_external(url)
            return f"The form is open in your browser. Attach {name} from the folder that opened."
        self._do("Collecting the report…", work)

    @Slot()
    def checkDisc(self):
        def work():
            game = self._game_dir()
            if not game:
                return "Choose the game folder first."
            text = report.redact(disc_check.report(game), report.own_names())[0]
            name = f"disc-check-{disc_check.disc(game)[0] or 'unknown'}-" + time.strftime("%Y%m%d-%H%M%S") + ".txt"
            tlg_run.LOG_DIR.mkdir(parents=True, exist_ok=True)
            (tlg_run.LOG_DIR / name).write_text(text, encoding="utf-8"); tlg_run.open_external(tlg_run.LOG_DIR / name)
            return f"Done: {name} in the logs folder. It holds no game content."
        self._do("Checking the game files. This takes a while…", work)

    @Slot(result=str)
    def cacheSize(self):
        try:
            size = tlg_run.shader_cache_size(self.launcher.settings)
        except OSError:
            size = 0
        return size_text(size) if size else ""

    @Slot()
    def clearCache(self):
        def work():
            if tlg_run.game_running():
                return "Close the game first."
            freed, failed = tlg_run.clear_shader_cache(self.launcher.settings)
            return f"{size_text(freed)} freed." + (f" {len(failed)} files are in use and stay." if failed else " The next start takes longer.")
        self._do("Clearing…", work)

    @Slot(result=bool)
    def canPack(self):
        return bool(self._game_dir()) and Path(self._game_dir()).is_dir()

    @Slot(QUrl)
    def packGame(self, url):
        folder, path = self._game_dir(), url.toLocalFile()
        if not path.endswith(".zar"):
            path += ".zar"

        def work():
            game_image.pack(folder, path, lambda line: self._say(line))
            self.launcher.setValue("game_dir", path); self.launcher.valuesChanged.emit()
            return "Packed. The launcher uses the new file now; the folder is still there."
        self._do("Packing the game…", work)

    # ---------------------------------------------------------------- a newer release
    def _look_for_update(self):
        found = update_check.check(tlg_run.PORT_DIR)
        if found:
            self._update = found
            try: self.updateChanged.emit()
            except RuntimeError: pass

    def _get_update(self): return self._update[0] if self._update else ""
    update = Property(str, _get_update, notify=updateChanged)

    @Slot()
    def openUpdate(self):
        if self._update:
            tlg_run.open_external(self._update[1])

    # ---------------------------------------------------------------- benchmark
    @Slot(result=str)
    def benchPoints(self):
        return self.launcher.settings.get("bench_custom_points") or "\n".join(benchmark.EXAMPLE_POINTS)

    @Slot(str, int, result=str)
    def benchEstimate(self, text, seconds):
        points, bad = (benchmark.default_points(), []) if text == "all" else benchmark.parse_points(text)
        return f"Not in the scene list: {', '.join(bad[:3])}" if bad else f"{len(points)} scenes, about {benchmark.estimate_minutes(len(points), seconds)} minutes"

    @Slot(str, int)
    def startBench(self, text, seconds):
        if self._bench or self.launcher.busy or tlg_run.game_running():
            self._bench_text = "Close the game first."; self.benchChanged.emit(); return
        points, bad = (benchmark.default_points(), []) if text == "all" else benchmark.parse_points(text)
        if bad or not points:
            return
        if text != "all":
            self.launcher.settings["bench_custom_points"] = "" if text.strip() == "\n".join(benchmark.EXAMPLE_POINTS) else text.strip()
            tlg_run.save_settings(self.launcher.settings)
        self.stopMusic(); self._stop.clear(); self._bench_zip = None

        def notify(kind, **data):
            if kind == "point":
                self._bench_at = data["index"] / data["total"]; self._bench_text = f"Scene {data['index'] + 1} of {data['total']}: {data['stage']}:{data['area']}"
            elif kind == "error":
                self._bench_text = data["text"]
            elif kind == "done":
                self._bench, self._bench_zip, self._bench_at = None, data.get("zip"), 0.0
                self.launcher._set_busy(False); self.launcher.refresh_status()
                if self._bench_zip:
                    self._bench_text = ("Stopped. " if self._stop.is_set() else "") + f"Done: {Path(self._bench_zip).name}"
            try: self.benchChanged.emit()
            except RuntimeError: pass
        self._bench = benchmark.Sweep(self.launcher.settings, points, seconds, notify, self._stop)
        self._bench_text = "Starting…"; self.launcher._set_busy(True); self.benchChanged.emit()
        threading.Thread(target=self._bench.run, daemon=True).start()

    @Slot()
    def stopBench(self):
        self._stop.set()

    @Slot()
    def openBench(self):
        folder = tlg_run.user_dir() / "benchmark"
        folder.mkdir(parents=True, exist_ok=True); tlg_run.open_external(folder)

    def _get_bench(self):
        return {"running": self._bench is not None, "text": self._bench_text, "at": self._bench_at, "done": self._bench_zip is not None}
    bench = Property("QVariantMap", _get_bench, notify=benchChanged)

    @Slot()
    def shutdown(self):
        """The window closes: no music and no benchmark game stays behind."""
        self.stopMusic()
        if self._bench:
            self._stop.set(); self._bench.kill_game()

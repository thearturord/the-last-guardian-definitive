"""needs.py: what each option needs before it can do anything: a file next to the game, a graphics card, a screen, another option. No Qt here, so the tests can run it.
One place for both windows (PC and Steam Deck): option() greys single choices, state() a whole row; both say why in a few words.

Greyed is only what surely cannot work. A failed check of an earlier start (tlg.ini xess_supported and its like) is told but does not grey: the game writes it anew only when
the choice is tried, so a greyed one would never come back after a new driver or a file put back."""
import os
import re
import sys
from pathlib import Path

import savemanager
import tlg_run

SCREEN_NAMES = {"sharpen": "Sharpening", "on:ssao": "Ambient occlusion", "on:bloom": "Bloom", "on:ssr": "Reflections", "on:motion_blur": "Motion blur", "color_adjust": "Own colours",
                "show_fps": "Show FPS", "mouse_enabled": "Mouse turns the camera", "hdr": "HDR", "close_on_play": "Close while playing"}
# row -> the switch it hangs on (off: the row does nothing)
SWITCH = {"sharpness": "sharpen", "ssao": "on:ssao", "bloom": "on:bloom", "ssr": "on:ssr", "motion_blur": "on:motion_blur",
          **{k: "color_adjust" for k in ("color_brightness", "color_contrast", "color_saturation", "color_gamma")},
          **{k: "show_fps" for k in ("overlay_fps", "overlay_low1", "overlay_frametime", "overlay_gpu", "overlay_cpu", "overlay_vram", "overlay_ram", "overlay_upscaler",
                                     "overlay_scale", "overlay_corner", "overlay_opacity", "overlay_layout")},
          "mouse_sensitivity": "mouse_enabled", "mouse_invert_y": "mouse_enabled", "photo_hdr": "hdr", "reopen_launcher": "close_on_play"}
NEW_RENDERER = ("engine_preset", "reflex", "lamp_turns", "feather_count", "fog_detail")     # the classic one ignores them


def _exe(name):
    return name + (".exe" if os.name == "nt" else "")


def _dlss():
    missing = tlg_run.missing_files(tlg_run.DLSS_FILES)
    if os.name != "nt" and not list(tlg_run.OUT_DIR.glob("libnvidia-ngx-dlss.so.*")):
        missing.append("libnvidia-ngx-dlss.so")
    return missing


def _dlss_fg():
    if os.name == "nt":
        return [n for n in tlg_run.missing_files(tlg_run.DLSS_FG_FILES) if n not in tlg_run.DLSS_FILES]
    return [] if list(tlg_run.OUT_DIR.glob("libnvidia-ngx-dlssg.so.*")) else ["libnvidia-ngx-dlssg.so"]


def shader_list():
    return tlg_run.PORT_DIR / "shader-list" / "shaders.tlgsl"


# id -> (name, what it is for, what is missing of it, the folder it belongs in, how somebody who builds the port gets it)
PARTS = {
    "dlss": ("DLSS", "NVIDIA's upscaler, for RTX cards", _dlss, lambda: tlg_run.OUT_DIR,
             "packaging/windows/build_dlss.sh" if os.name == "nt" else "packaging/linux/build_dlss.sh"),
    "dlssg": ("DLSS frame generation", "Made-up pictures between the real ones, for RTX 40 and newer", _dlss_fg, lambda: tlg_run.OUT_DIR,
              "packaging/windows/build_dlss.sh" if os.name == "nt" else "packaging/linux/build_dlss.sh"),
    "fsr4": ("FSR 4", "AMD's newer upscaler", lambda: [] if tlg_run.fsr4_installed() else ["fsr4_shaders (a folder)"], lambda: tlg_run.PORT_DIR, "tools/fetch_fsr4_assets.sh"),
    "xess": ("XeSS", "Intel's upscaler, for newer cards of every brand", lambda: tlg_run.missing_files(["libxess.dll"]) if os.name == "nt" else [], lambda: tlg_run.OUT_DIR,
             "tools/fetch_xess.sh"),
    "pads": ("Controller and screen helper", "Lists your controllers and monitors", lambda: [] if tlg_run.pad_tool() else [_exe("tlg-pad-tool")], lambda: tlg_run.OUT_DIR, "build.sh"),
    "cards": ("Graphics card helper", "Lists your graphics cards", lambda: tlg_run.missing_files([_exe("tlg-gpu-capabilities")]), lambda: tlg_run.OUT_DIR, "build.sh"),
    "music": ("Music player", "Plays the soundtrack in this window", lambda: [] if tlg_run.music_tool() else [_exe("tlg-music-tool")], lambda: tlg_run.OUT_DIR, "build.sh"),
    "shaders": ("List of shaders", "Prepares the graphics at the start, so new places stutter less", lambda: [] if shader_list().is_file() else ["shaders.tlgsl"],
                lambda: shader_list().parent, ""),
}
ROW_PART = {"pad_guid": "pads", "monitor": "pads", "gpu_id": "cards", "page:music": "music", "shader_prebuild": "shaders"}
# choice of an upscaler or of frame generation -> its part, who it is for
CHOICES = {("upscaler", "dlss"): ("dlss", "NVIDIA RTX"), ("upscaler", "fsr3"): ("", "any card"), ("upscaler", "fsr4"): ("fsr4", "newer cards"), ("upscaler", "xess"): ("xess", "newer cards"),
           ("frame_generation", "1"): ("dlssg", "RTX 40 and newer"), ("frame_generation", "2"): ("", "any card")}


def missing(part):
    return PARTS[part][2]()


def card_refuses(part, card):
    """Why this graphics card can never run it ('' when it can, or when the card is not known yet). card: (vendor, device, name) or None."""
    if not card or not card[2]:
        return ""
    nvidia, name = card[0] == 0x10de, card[2]
    if part in ("dlss", "dlssg") and not (nvidia and "RTX" in name.upper()):
        return "needs an NVIDIA RTX card"
    if part == "dlssg" and re.search(r"GeForce RTX [23]0\d0", name, re.I):
        return "needs an RTX 40 or newer"
    if part == "reflex" and not nvidia:
        return "needs an NVIDIA card"
    return ""


def option(key, value, label, card):
    """[value, label, usable, why not (a sentence), a few words]: a choice of the upscaler or of frame generation."""
    part, who = CHOICES.get((key, value), ("", ""))
    if part:
        if why := card_refuses(part, card):
            return [value, label, False, f"{label} {why}", why]
        gone = missing(part) or (missing("dlss") if part == "dlssg" else [])
        if gone:
            return [value, label, False, f"Missing: {', '.join(gone)}", "file missing" if len(gone) == 1 else "files missing"]
    return [value, label, True, "", who]


def missing_parts(card):
    """What the window of missing files lists: every part with a file gone, but none this graphics card could not use anyway."""
    source = (tlg_run.PORT_DIR / "gpu" / "CMakeLists.txt").is_file()      # built by the player, not a download
    found = []
    for part, (name, what, _gone, place, script) in PARTS.items():
        files = [] if card_refuses(part, card) else missing(part)
        if files:
            found.append({"id": part, "name": name, "what": what, "files": files, "place": str(place()), "build": script if source else ""})
    return found


def windows_hdr():
    """Is HDR switched on in Windows for any screen? None: cannot be told (another system, an error)."""
    if sys.platform != "win32":
        return None
    try:
        import ctypes
        import struct
        user32 = ctypes.windll.user32
        paths, modes = ctypes.c_uint32(), ctypes.c_uint32()
        if user32.GetDisplayConfigBufferSizes(2, ctypes.byref(paths), ctypes.byref(modes)) != 0:      # 2: the active ones
            return None
        path_info, mode_info = (ctypes.c_ubyte * (72 * paths.value))(), (ctypes.c_ubyte * (64 * modes.value))()      # DISPLAYCONFIG_PATH_INFO, _MODE_INFO
        if user32.QueryDisplayConfig(2, ctypes.byref(paths), path_info, ctypes.byref(modes), mode_info, None) != 0:
            return None
        seen = False
        for i in range(paths.value):
            adapter, target = struct.unpack_from("<8sI", bytes(path_info), 72 * i + 20)      # targetInfo: adapterId, id
            ask = ctypes.create_string_buffer(struct.pack("<II8sIIII", 9, 32, adapter, target, 0, 0, 0), 32)      # GET_ADVANCED_COLOR_INFO
            if user32.DisplayConfigGetDeviceInfo(ask) == 0:
                seen = True
                if struct.unpack_from("<I", ask.raw, 20)[0] & 2:      # advancedColorEnabled
                    return True
        return False if seen else None
    except (OSError, AttributeError, ValueError):
        return None


def _no_save():
    try:
        return not savemanager.list_slots(tlg_run.user_dir())
    except Exception:  # noqa: BLE001  a save folder that cannot be read is told elsewhere
        return False


def state(launcher, key, card):
    """(usable, words under the row, are files missing). Words with usable True: it works, but not yet or not here."""
    if part := ROW_PART.get(key):
        if gone := missing(part):
            return False, f"Missing: {', '.join(gone)}.", True
    if key in NEW_RENDERER and launcher._renderer() != "vulkan":
        return False, "Only with the new renderer (Game, Developer settings).", False
    if key == "reflex" and (why := card_refuses("reflex", card)):
        return False, why[0].upper() + why[1:] + ".", False
    if (switch := SWITCH.get(key)) and launcher.value(switch) is not True:
        return False, f"Does something only with \"{SCREEN_NAMES[switch]}\" on.", False
    if key in ("frame_generation", "credits_fps") and tlg_run.frame_rate(launcher.settings) == "30":
        return False, "Not at 30 FPS: choose a higher frame rate first." if key == "frame_generation" else "The whole game runs at 30 FPS now.", False
    if key in ("page:music", "page:benchmark") and not launcher.settings.get("game_dir"):
        return False, "Choose the game folder first.", False
    if key in ("upscaler", "frame_generation"):
        return _choice_state(launcher, key)
    if key == "hdr" and launcher.value("hdr") is True and windows_hdr() is False:
        return True, "HDR is off in Windows right now, so the game stays normal.", False
    if key == "texture_pack" and len(launcher.options("texture_pack")) < 2:
        return True, f"No pack installed. Packs go into {tlg_run.texpack_dir(launcher.settings)}", False
    if key in ("auto_continue", "start_point") and _no_save():
        return True, "There is no save yet.", False
    if key == "audio_device" and not (tlg_run.user_dir() / "audio_devices.txt").is_file():
        return True, "Start the game once, then your devices are listed here.", False
    return True, "", False


def _choice_state(launcher, key):
    now = str(launcher.value(key))
    offered = launcher.options(key)
    chosen = next((o for o in offered if str(o[0]) == now), None)
    if chosen and len(chosen) > 2 and not chosen[2]:
        instead = "FSR 3.1 runs instead" if key == "upscaler" else "none are made"
        return True, f"{chosen[1]} is chosen but cannot run here ({chosen[4]}): {instead}.", "missing" in chosen[4]
    failed = {"dlss": "dlss_supported", "fsr4": "fsr4_supported", "xess": "xess_supported", "1": "dlss_fg_supported"}.get(now)
    if failed and tlg_run.ini_int(launcher._ini(), failed, -1) == 0:
        return True, f"{chosen[1]} could not run at the last start of the game. After a new driver or new files it is tried again.", False
    gone = [o[1] for o in offered if len(o) > 4 and not o[2] and "missing" in o[4]]
    if gone:
        return True, f"{', '.join(gone[:-1])}{' and ' if gone[:-1] else ''}{gone[-1]}: files are missing.", True
    return True, "", False

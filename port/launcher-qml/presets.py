"""presets.py: the five presets of the start screen (Integrated graphics, Balanced, Original, High, Ultra). No Qt here, so the tests can run it. The first one is
called "laptop" in the code and in the game's own menu; the launcher shows it as Integrated graphics (owner, 30 December 2026).

A preset is what it puts into tlg.ini (the look: every key of preset_share's looks, the upscaler, the anti-aliasing) and into settings.json (only
Laptop and Original: frame rate, VSync, the drawn size; Laptop also the screen size). What the player had there is kept in settings.json
(KEPT) while such a preset is on and comes back when another one is picked, unless they changed it since.

Laptop leaves the upscaler to the player (owner, 30 December 2026): off until they choose one; what they chose with it is remembered (OWN_UPSCALER).

Original is the default: the game as on the PS4 Pro, which has the look of the normal PS4 (no better shadows, distances or effects) and draws
3360 x 1890 on a 4K screen (tlg_run.console_render_resolution)."""
import preset_share
import tlg_run

ORDER = ("laptop", "balanced", "original", "high", "ultra")
DEFAULT = "original"
CHOSEN = "launcher_preset"         # settings.json: the preset picked last
UPSCALER = "launcher_preset_upscaler"  # settings.json: the upscaler this card got with it
KEPT = "before_launcher_preset"    # settings.json: the player's own values a preset covers

NAMES = {"laptop": "Integrated graphics", "balanced": "Balanced", "original": "Original", "high": "High", "ultra": "Ultra"}
WHAT = {
    "laptop": "Runs on weak PCs: 720p, 30 FPS",
    "balanced": "Smooth first, still pretty",
    "original": "As on the PS4 Pro, 30 FPS",
    "high": "Original with sharper edges and textures",
    "ultra": "High with the sharpest shadows",
}
# How much each asks for, compared with the others (1 to 4), and how it looks. An order, not a measurement
LOAD = {"laptop": (1, 1, 1), "balanced": (2, 2, 2), "original": (2, 1, 2), "high": (3, 2, 3), "ultra": (4, 3, 4)}

OWN_UPSCALER = "own_upscaler"      # settings.json: the tlg.ini values of the upscaler the player had with Laptop when they left it
UPSCALER_KEYS = ("aa_row", "dlaa", "upscaler", "preset")
# the quality an upscaler starts with when it is switched on under a preset (tlg.ini "preset"): while it is off the quality is 0 (full size), and
# an upscaler at full size makes a weak PC slower, not faster
FIRST_QUALITY = {"laptop": int(preset_share.LAPTOP_INI["preset"])}

SETTINGS_KEYS = ("frame_rate", "vsync", "resolution", "draw_size")
INI_KEPT = ("frame_generation",)
_NO_UPSCALER = {"aa_row": "1", "dlaa": "0", "game_smaa": "1", "preset": "0"}
# the look keys a preset leaves to the player: a texture pack is theirs (Laptop and Original take it out)
_KEEP_PACK = {k: v for k, v in preset_share.GAME_RECOMMENDED.items() if k != "texture_pack"}


def _upscaled(upscaler, quality):
    return {"aa_row": "1", "dlaa": "1", "upscaler": upscaler, "game_smaa": "1", "preset": quality}


def settings_of(name):
    """settings.json values the preset forces."""
    if name == "laptop":
        return {k: v for k, v in preset_share.LAPTOP_SETTINGS.items() if k in SETTINGS_KEYS} | {"draw_size": ""}
    if name == "original":
        return {"frame_rate": "30", "vsync": True, "draw_size": "ps4pro"}
    return {"draw_size": ""}


def ini_of(name, upscaler="fsr3"):
    """tlg.ini values the preset sets. `upscaler`: the one for this card (tlg_run.first_aa_pick)."""
    if name == "laptop":
        return {**{k: v for k, v in preset_share.LAPTOP_INI.items() if k not in UPSCALER_KEYS}, "game_smaa": "1"}
    if name == "original":
        return {**preset_share.GAME_STOCK, **_NO_UPSCALER, "frame_generation": "0"}
    if name == "balanced":
        return {**_KEEP_PACK, "shadow_distance": "75", **_upscaled(upscaler, "1")}
    if name == "high":
        return {**_KEEP_PACK, **_upscaled(upscaler, "0")}
    if name == "ultra":
        return {**_KEEP_PACK, "shadow_scale": "2", **_upscaled(upscaler, "0")}
    raise KeyError(name)


def same_setting(settings, key, wanted):
    return str(settings.get(key, tlg_run.DEFAULT_SETTINGS.get(key))).lower() == str(wanted).lower()


def same_ini(ini, key, wanted):
    """tlg.ini holds this value (a key that is not there is the game's default)."""
    if key == "upscaler":
        return tlg_run.loaded_upscaler(ini) == wanted
    if key == "dlaa":
        return (tlg_run.loaded_upscaler(ini) != "off") == (wanted == "1")
    if key == "aa_row":
        return True                # only says which generation of the file it is
    default = {**preset_share.GAME_RECOMMENDED, "game_smaa": "1", "preset": "0", "frame_generation": "0"}.get(key)
    return preset_share._same_ini_value(key, ini.get(key, default), wanted)


def differing(name, settings, ini, upscaler=None):
    """The settings and tlg.ini keys that are not what the preset set (empty: the preset as it is)."""
    upscaler = upscaler or settings.get(UPSCALER) or "fsr3"
    out = {k for k, v in settings_of(name).items() if not same_setting(settings, k, v)}
    wanted = ini_of(name, upscaler)
    if wanted.get("dlaa") == "0":
        wanted.pop("upscaler", None)
    return out | {k for k, v in wanted.items() if not same_ini(ini, k, v)}


def current(settings, ini, upscaler=None):
    """The preset picked last; without one (a player of the old launcher) the one that fits exactly, else ''."""
    name = settings.get(CHOSEN)
    if name in ORDER:
        return name
    return next((n for n in ORDER if not differing(n, settings, ini, upscaler)), "")


def _own_upscaler(old, settings, ini):
    """tlg.ini values for a preset that leaves the upscaler to the player: what they chose themself, else off. `old`: the preset before."""
    off = {k: _NO_UPSCALER[k] for k in ("aa_row", "dlaa", "preset")}
    if tlg_run.ini_int(ini, "aa_row", 0) == 0:                  # never chosen
        return off
    now = {k: ini[k] for k in UPSCALER_KEYS if k in ini}
    if old in ORDER and "dlaa" in ini_of(old):                  # that preset chose one: theirs only if they changed it since
        set_by_it = ini_of(old, settings.get(UPSCALER) or "fsr3")
        if all(same_ini(ini, k, set_by_it[k]) for k in UPSCALER_KEYS if k in set_by_it):
            return {**off, **(settings.get(OWN_UPSCALER) or {})}
    return now


def apply(name, settings, ini, upscaler):
    """Puts the preset into `settings` (in place) and returns (tlg.ini values to write, tlg.ini keys to remove)."""
    old = settings.get(CHOSEN)
    back, gone = {}, ()
    if settings.get(preset_share.BEFORE_LAPTOP):       # set up by the first Laptop entry (30 December 2026): undone its own way first
        back, gone = preset_share.leave_laptop(settings, ini)
        ini = {**{k: v for k, v in ini.items() if k not in gone}, **back}
        old = None
    leaves_upscaler = "dlaa" not in ini_of(name)
    own_upscaler = _own_upscaler(old, settings, ini) if leaves_upscaler else {}
    if old == "laptop" and not leaves_upscaler:
        settings[OWN_UPSCALER] = {k: ini[k] for k in UPSCALER_KEYS if k in ini}
    kept = settings.pop(KEPT, None) or {}
    forced_old = {**settings_of(old), **{k: ini_of(old)[k] for k in INI_KEPT if k in ini_of(old)}} if old in ORDER else {}
    forced = {**settings_of(name), **{k: v for k, v in ini_of(name, upscaler).items() if k in INI_KEPT}}
    keep, write = {}, {}
    for key in (*SETTINGS_KEYS, *INI_KEPT):
        in_ini = key in INI_KEPT
        now = ini.get(key, "0") if in_ini else settings.get(key, tlg_run.DEFAULT_SETTINGS.get(key))
        covered = key in forced_old and str(now).lower() == str(forced_old[key]).lower()
        own = kept.get(key, now) if covered else now   # what the player themself wants there
        value = forced.get(key, own)
        if key != "draw_size" and key in forced and str(own).lower() != str(value).lower():
            keep[key] = own
        if in_ini:
            write[key] = value
        else:
            settings[key] = value
    if keep:
        settings[KEPT] = keep
    if name == "laptop":
        settings["renderer"] = "vulkan"
    settings[CHOSEN], settings[UPSCALER] = name, upscaler
    return {**back, **ini_of(name, upscaler), **own_upscaler, **write}, gone


def best_for(kind, vram_mb):
    """The preset the launcher marks for a card: 'integrated' / 'discrete' (tlg_run.gpu_list), its memory in MB or None. Never Ultra by itself:
    its 4096 shadow maps want up to half a GB more."""
    if kind and "integrated" in kind.lower():
        return "laptop"
    if vram_mb and vram_mb <= 8 * 1024 + 256:
        return "balanced"
    return "high" if kind or vram_mb else ""


def first_choice(kind):
    """What a fresh install starts with: Original, on graphics inside the processor Laptop (Original is too heavy there)."""
    return "laptop" if kind and "integrated" in kind.lower() else DEFAULT

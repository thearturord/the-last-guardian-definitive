"""presets.py: the five presets of the start screen (Integrated graphics, Balanced, Original, High, Ultra). No Qt here, so the tests can run it. The first one is
called "laptop" in the code and in the game's own menu; the launcher shows it as Integrated graphics (owner, 30 December 2026).

A preset is what it puts into tlg.ini (the look: every key of preset_share's looks, the game's own anti-aliasing) and into settings.json (the
drawn size; Laptop and Original also frame rate and VSync, Laptop the screen size). What the player had there is kept in settings.json
(KEPT) while such a preset is on and comes back when another one is picked, unless they changed it since.

No preset touches the upscaler (owner, 30 December 2026: DLSS and its like change the picture by AI, so they are always the player's own choice):
off until they choose one (no_upscaler_yet), and their choice stays whatever preset they pick.

On a Steam Deck (DECK, set by the window) the first preset is shown as Steam Deck, draws the Deck's own screen (1280x800) and is what a
fresh start takes.

Original is the default: the game as on the PS4 Pro, which has the look of the normal PS4 (no better shadows, distances or effects) and draws
3360 x 1890 on a 4K screen (tlg_run.console_render_resolution)."""
import preset_share
import tlg_run

ORDER = ("laptop", "balanced", "original", "high", "ultra")
DEFAULT = "original"
CHOSEN = "launcher_preset"         # settings.json: the preset picked last
KEPT = "before_launcher_preset"    # settings.json: the player's own values a preset covers

NAMES = {"laptop": "Integrated graphics", "balanced": "Balanced", "original": "Original", "high": "High", "ultra": "Ultra"}
WHAT = {
    "laptop": "Runs on weak PCs: 720p, 30 FPS",
    "balanced": "Smooth first, still pretty",
    "original": "As on the PS4 Pro, 30 FPS",
    "high": "Original at full size, sharper textures",
    "ultra": "High with the sharpest shadows",
}
# How much each asks for, compared with the others (1 to 4), and how it looks. An order, not a measurement
LOAD = {"laptop": (1, 1, 1), "balanced": (2, 2, 2), "original": (2, 1, 2), "high": (3, 2, 3), "ultra": (4, 3, 4)}

UPSCALER_KEYS = ("aa_row", "dlaa", "upscaler", "preset")
# the quality an upscaler starts with when it is switched on under a preset (tlg.ini "preset"): while it is off the quality is 0 (full size), and
# an upscaler at full size makes the game slower, not faster
FIRST_QUALITY = {"laptop": int(preset_share.LAPTOP_INI["preset"])}     # Performance; the others: Quality
FIRST_QUALITY_ELSE = 1

SETTINGS_KEYS = ("frame_rate", "vsync", "resolution", "draw_size")
INI_KEPT = ("frame_generation",)
_NO_UPSCALER = {"aa_row": "1", "dlaa": "0", "preset": "0"}


DECK = False      # the Steam Deck's window is shown (backend.Launcher sets it)
DECK_NAME, DECK_WHAT, DECK_SIZE = "Steam Deck", "Made for this screen", "1280x800"


def name_of(name):
    return DECK_NAME if DECK and name == "laptop" else NAMES[name]


def what_of(name):
    return DECK_WHAT if DECK and name == "laptop" else WHAT[name]


def _look(values, *without):
    """A look of preset_share without its upscaler, with the game's own anti-aliasing."""
    return {**{k: v for k, v in values.items() if k not in UPSCALER_KEYS and k not in without}, "game_smaa": "1"}


_FULL = _look(preset_share.GAME_RECOMMENDED, "texture_pack")           # a texture pack is the player's own (Laptop and Original take it out)


def no_upscaler_yet(ini):
    """tlg.ini values that say "no upscaler" where none was ever chosen ({} otherwise): the game's and tlg_run's own first pick would be one."""
    return {} if tlg_run.ini_int(ini, "aa_row", 0) != 0 or ini.get("dlaa", "1") in ("0", "") else dict(_NO_UPSCALER)


def settings_of(name):
    """settings.json values the preset forces."""
    if name == "laptop":
        forced = {k: v for k, v in preset_share.LAPTOP_SETTINGS.items() if k in SETTINGS_KEYS} | {"draw_size": ""}
        return forced | {"resolution": DECK_SIZE} if DECK else forced
    if name == "original":
        return {"frame_rate": "30", "vsync": True, "draw_size": "ps4pro"}
    return {"draw_size": "ps4pro" if name == "balanced" else ""}


def ini_of(name):
    """tlg.ini values the preset sets."""
    if name == "laptop":
        return _look(preset_share.LAPTOP_INI)
    if name == "original":
        return {**_look(preset_share.GAME_STOCK), "frame_generation": "0"}
    if name == "balanced":
        return {**_FULL, "shadow_distance": "75", "fog_detail": "50"}
    if name == "high":
        return dict(_FULL)
    if name == "ultra":
        return {**_FULL, "shadow_scale": "2"}
    raise KeyError(name)


def same_setting(settings, key, wanted):
    return str(settings.get(key, tlg_run.DEFAULT_SETTINGS.get(key))).lower() == str(wanted).lower()


def same_ini(ini, key, wanted):
    """tlg.ini holds this value (a key that is not there is the game's default)."""
    default = {**preset_share.GAME_RECOMMENDED, "game_smaa": "1", "frame_generation": "0"}.get(key)
    return preset_share._same_ini_value(key, ini.get(key, default), wanted)


def differing(name, settings, ini):
    """The settings and tlg.ini keys that are not what the preset set (empty: the preset as it is)."""
    return {k for k, v in settings_of(name).items() if not same_setting(settings, k, v)} | {k for k, v in ini_of(name).items() if not same_ini(ini, k, v)}


def current(settings, ini):
    """The preset picked last; without one (a player of the old launcher) the one that fits exactly, else ''."""
    name = settings.get(CHOSEN)
    if name in ORDER:
        return name
    return next((n for n in ORDER if not differing(n, settings, ini)), "")


def apply(name, settings, ini):
    """Puts the preset into `settings` (in place) and returns (tlg.ini values to write, tlg.ini keys to remove)."""
    old = settings.get(CHOSEN)
    back, gone = {}, ()
    if settings.get(preset_share.BEFORE_LAPTOP):       # set up by the first Laptop entry (30 December 2026): undone its own way first
        back, gone = preset_share.leave_laptop(settings, ini)
        ini = {**{k: v for k, v in ini.items() if k not in gone}, **back}
        old = None
    kept = settings.pop(KEPT, None) or {}
    forced_old = {**settings_of(old), **{k: ini_of(old)[k] for k in INI_KEPT if k in ini_of(old)}} if old in ORDER else {}
    forced = {**settings_of(name), **{k: v for k, v in ini_of(name).items() if k in INI_KEPT}}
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
    settings[CHOSEN] = name
    return {**back, **no_upscaler_yet(ini), **ini_of(name), **write}, gone


def best_for(kind, vram_mb):
    """The preset the launcher marks for a card: 'integrated' / 'discrete' (tlg_run.gpu_list), its memory in MB or None. Never Ultra by itself:
    its 4096 shadow maps want up to half a GB more."""
    if DECK or kind and "integrated" in kind.lower():
        return "laptop"
    if vram_mb and vram_mb <= 8 * 1024 + 256:
        return "balanced"
    return "high" if kind or vram_mb else ""


def first_choice(kind):
    """What a fresh install starts with: Original, on graphics inside the processor and on a Steam Deck Laptop (Original is too heavy there)."""
    return "laptop" if DECK or kind and "integrated" in kind.lower() else DEFAULT

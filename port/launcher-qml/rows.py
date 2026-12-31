"""rows.py: every setting of the new launcher, one row each: where it stands, its words, and what it costs. No Qt here.
The groups, their headings and the order within them are LAYOUT.

A row: key (what backend.value / options / setValue take), label, kind, cost, text, and
  keys   the settings.json / tlg.ini keys behind it, when they are not just `key` (tests/test_launcher_rows.py checks that none is missing)
  head   the heading it stands under in its group ('' = none)
  fold   the title of the folded part it stands in ('' = always open)
  when   a condition the window asks for (backend.shown)
kind: seg (a row of choices), pick (a list), toggle, slider (lo, hi, step, unit, decimals), action (a button that opens a page)

Cost: only a measured setting gets dots. 1 dot: up to about 5 % FPS, 2 dots: up to about 15 %, 3 dots: more.
  gpu / cpu / both + dots, 'free' (no difference we could measure, or nothing that takes time), 'open' (not measured yet), 'memory', '' (no label)
`source` says where the label comes from; the numbers stay out of the window."""

FINE = "Fine sliders"


AMOUNT = {1: "a little", 2: "clearly", 3: "a lot"}


def cost_text(cost, dots):
    """The label in one sentence, for the line that explains a setting."""
    if cost == "gpu" and dots:
        return f"Loads the graphics card {AMOUNT[dots]}. Lowering it helps when the graphics card holds the game back."
    if cost == "cpu" and dots:
        return f"Loads the processor {AMOUNT[dots]}. Lowering it helps when the processor holds the game back."
    if cost == "both":
        return "Loads graphics card and processor."
    return {"free": "Makes no difference to the speed.", "open": "We have not measured yet what it costs.", "memory": "Takes video memory."}.get(cost, "")


def row(key, label, kind, cost, text, dots=0, note="", source="", keys=None, fold="", when="", head="", **more):
    return dict(costText=more.pop("costText", None) or cost_text(cost, dots), key=key, label=label, kind=kind, cost=cost, dots=dots, note=note, text=text, source=source,
                head=head, keys=(key,) if keys is None else tuple(keys), fold=fold, when=when, **more)


def slider(key, label, lo, hi, step, unit, cost, text, decimals=0, **more):
    return row(key, label, "slider", cost, text, lo=lo, hi=hi, step=step, unit=unit, decimals=decimals, **more)


# the rows of the start screen; each also stands in its group below, but for START_ONLY (the size and what goes with it belong together, owner 31 December 2026)
START = [
    row("frame_rate", "Frame rate", "seg", "both", "How many pictures a second. The game was made for 30. Twice the pictures is twice the work for the whole PC.", 3,
        source="by its nature"),
    row("display_mode", "Screen", "seg", "", "Full screen, a window without a frame, or a normal window."),
    row("resolution", "Size", "pick", "gpu", "The size of the picture. Bigger is sharper and much more work for the graphics card. Too slow? Try an upscaler "
        "below before you go smaller here.", 3, source="RTX 4090, canyon: 4K against DLSS Quality +13 to 18 %"),
    row("upscaler", "Upscaler", "pick", "gpu", "Draws a smaller picture and lets DLSS, FSR or XeSS fill in the rest, most of them by AI. Off until you choose it: no preset switches it on.", 3,
        source="RTX 4090, canyon, 4K: DLSS Quality +13 to 18 %, Performance +25 to 30 %", keys=("upscaler", "dlaa"),
        costText="Takes a lot of work off the graphics card."),
    row("preset", "Upscaler quality", "pick", "gpu", "How small the picture is drawn. Quality looks best, Performance is fastest.", 3, source="see upscaler", when="upscaler",
        costText="The smaller it is drawn, the less work for the graphics card."),
    row("game_language", "Language", "pick", "free", "Voices and texts of the game.", source="by its nature"),
]
_START = {r["key"]: r for r in START}
START_ONLY = ("upscaler", "preset")


def part(head, rows, fold="", folded=()):
    """One heading of a group: the rows always open, then the folded part with its title."""
    return [{**r, "head": head, "fold": ""} for r in rows] + [{**r, "head": head, "fold": fold} for r in folded]


# Tweak: group, its name, its headings in the order shown (a heading "" is not drawn)
LAYOUT = [
    ("display", "Display", [
        part("Screen", [
            _START["display_mode"],
            _START["resolution"],
            row("draw_size", "Drawn at", "pick", "open", "Smaller is faster and edges get coarser; the game makes the picture big again by itself, no AI. On a 4K screen the PS4 Pro draws 3360 × 1890.",
                source="three quarters of 720p: about 20 % (laptop); PS4 Pro size not measured", when="draw_size"),
            row("aa", "Anti-aliasing", "seg", "open", "SMAA is the game's own. TAA is calmer in motion and a little softer. With an upscaler this is done by the upscaler.",
                keys=("smaa", "aa_row", "game_smaa"), when="no_upscaler"),
            row("monitor", "Monitor", "pick", "", "The screen the game opens on.", keys=("display_name", "display_index")),
            row("hdr", "HDR", "toggle", "open", "Brighter lights and deeper colours on an HDR screen. Works only while HDR is on in Windows.", keys=("hdr10",)),
            row("photo_hdr", "Photos also in HDR", "toggle", "free", "With HDR on, photo mode saves a second picture for HDR screens.", source="only when a photo is taken"),
        ]),
        part("Performance", [
            row("engine_preset", "Engine mode", "seg", "cpu", "How the game spreads its work, never how it looks. Automatic goes by your graphics card.", 1,
                source="+5 % on the laptop with the normal engine",
                costText="Changes how the work is spread over the processor."),
            row("gpu_id", "Graphics card", "pick", "", "Automatic takes the one with the most memory."),
            row("shader_prebuild", "Prepare the graphics at the start", "toggle", "", "The first start after an update takes longer; then new places stutter less.",
                note="longer first start"),
        ]),
        part("Frame rate", [
            _START["frame_rate"],
            row("vsync", "VSync", "toggle", "", "Waits for the screen, so the picture never tears. On a PC that is a little too slow it can cost a third of the pictures: "
                "then switch it off.", note="depends on your PC", source="laptop: a third of the frame rate lost"),
            row("frame_generation", "Frame generation", "seg", "open", "Shows one made-up picture between two real ones: twice as smooth to look at. Your buttons react a little later. "
                "Not at 30 FPS.", note="slower reaction"),
            row("reflex", "NVIDIA Reflex", "seg", "", "Your buttons react faster. Auto switches it on together with DLSS frame generation.", note="faster reaction"),
            row("frames_queued", "Frames queued", "seg", "", "How many finished pictures may wait. More is steadier, but your buttons react later. 1 is best for most.", note="slower reaction"),
        ], "More", [
            row("fps_limit", "Frame rate limit", "pick", "", "Shows never more pictures than this."),
            row("credits_fps", "Frame rate of the end credits", "pick", "", "30 is best: above it the credits hitch at every cut."),
        ]),
    ]),
    ("graphics", "Graphics", [
        part("Textures", [
            row("aniso", "Texture filtering", "seg", "free", "Keeps ground and walls sharp when you look along them.", source="no difference (laptop)"),
            row("texture_pack", "Texture pack", "pick", "memory", "Sharper textures made from your own game. Needs a lot of video memory.", source="old launcher's text; speed not measured",
                keys=("texture_pack", "texpack_dir")),
            row("sharpen", "Sharpening", "toggle", "open", "Sharpens the finished picture."),
        ], FINE, [
            slider("sharpness", "Sharpening: strength", 0, 4, 0.05, "", "open", "1.75 is our default. Above 1 it takes one more step for each whole number.", 2),
            slider("game_sharpen", "The game's own sharpening", 0, 100, 5, " %", "free", "100 % is the original.", source="by its nature"),
            slider("lod_bias", "Fine texture detail", -12, 4, 1, "", "free", "Lower brings out fine detail, but it can flicker. Works with DLAA.", source="by its nature"),
        ]),
        part("Shadows", [
            row("shadow_scale", "Shadow resolution", "seg", "gpu", "How fine the shadows are drawn. High makes shadows of leaves calmer and needs up to half a GB more "
                "video memory. Game too slow? Lower this first.", 2, source="1024 against 2048: 3 to 11 % on a weak AMD laptop; 4096 not measured"),
            row("shadows_far", "Shadows far away", "seg", "cpu", "Lighter keeps all shadows: close ones a little softer, far ones redrawn less often. At 75 % and 50 % things farther away have no shadow at all. Helps older processors.", 2,
                source="distance 50 %: 3 to 10 %, lite 6 % (processor with 4 cores); timing alone not measured", keys=("shadow_distance", "shadow_lite", "shadow_stagger")),
            row("lamp_turns", "Lamp shadows redrawn", "seg", "gpu", "How often the shadows of lamps are drawn anew. Less often: shadows of moving things in lamp light come a little late. For graphics inside the processor.", 1,
                source="every 2nd: about 8 %, every 3rd: about 11 % in the heaviest place (laptop)"),
            row("on:ssao", "Ambient occlusion", "toggle", "gpu", "Soft shadows in corners and under grass. Off looks flatter.", 1, source="about 5 % (laptop)", keys=()),
            row("leaf_ao", "Shade inside trees", "pick", "open", "Darkens the light inside tree crowns, which look flat and too bright in the original."),
        ], FINE, [
            slider("ssao", "Ambient occlusion: strength", 0, 200, 10, " %", "free", "100 % is the original. The strength costs nothing extra; only off saves work.",
                source="by its nature"),
        ]),
        part("Light and fog", [
            row("on:bloom", "Bloom", "toggle", "free", "The glow around bright light.", source="about 0 (laptop)", keys=()),
            row("on:ssr", "Reflections", "toggle", "gpu", "Reflections on water and wet stone.", 1, source="about 5 % together with motion blur (laptop)", keys=()),
            row("fog_detail", "Fog detail", "seg", "gpu", "How finely fog and light shafts are worked out. Half makes light shafts softer.", 1, source="about 4 % (laptop)"),
        ], FINE, [
            slider("bloom", "Bloom: strength", 0, 200, 10, " %", "free", "100 % is the original.", source="by its nature"),
            slider("ssr", "Reflections: strength", 0, 200, 10, " %", "free", "100 % is the original.", source="by its nature"),
            slider("fog_distance", "Fog distance", 25, 400, 25, " %", "free", "100 % is the original. Less brings the fog closer.", source="by its nature"),
            slider("haze_fringe", "Colour edges in haze", 0, 100, 5, " %", "free", "Yellow and blue edges around things in the fog. 100 % is the original, 0 % is clean.",
                source="by its nature"),
        ]),
        part("Trico and nature", [
            row("feather_count", "Feathers", "seg", "gpu", "How many of Trico's feathers are drawn. With half of them Trico looks thinner. For graphics inside the processor.", 1,
                source="4 % and 6 % (laptop)"),
            row("grass_smooth", "Grass moves in every picture", "toggle", "open", "The original moves most grass only in every 4th picture."),
        ], FINE, [
            slider("trico_feathers", "Wind on Trico", 0, 400, 10, " %", "free", "100 % is the original.", source="by its nature"),
            slider("boy_wind", "Wind on the boy", 0, 100, 5, " %", "free", "Hair and clothes. 100 % is the original.", source="by its nature"),
            slider("tree_wind", "Wind in the trees", 0, 200, 10, " %", "free", "100 % is the original.", source="by its nature"),
        ]),
        part("Camera and colours", [
            row("on:motion_blur", "Motion blur", "toggle", "gpu", "Blurs the picture while the camera turns. Many like it off.", 1, source="see reflections", keys=()),
            slider("fov", "Field of view", 50, 110, 1, "°", "open", "70° is the original. More shows more around the boy, and there is more to draw."),
        ], FINE, [
            slider("motion_blur", "Motion blur: strength", 0, 200, 10, " %", "free", "100 % is the original.", source="by its nature"),
            slider("vignette_add", "Vignette", 0, 100, 5, " %", "free", "Darkens the corners of the picture. 0 % is the original.", source="by its nature"),
            row("color_adjust", "Own colours", "toggle", "free", "Switches the four sliders below on. Off is the game's own colours.", source="by its nature"),
            slider("color_brightness", "Brightness", -0.5, 0.5, 0.05, "", "free", "0 is the original.", 2, source="by its nature"),
            slider("color_contrast", "Contrast", 0.5, 1.5, 0.05, "", "free", "1 is the original.", 2, source="by its nature"),
            slider("color_saturation", "Saturation", 0, 2, 0.05, "", "free", "1 is the original, 0 is black and white.", 2, source="by its nature"),
            slider("color_gamma", "Gamma", 0.5, 1.5, 0.05, "", "free", "1 is the original. 0.75 calms bright outdoor scenes.", 2, source="by its nature"),
        ]),
    ]),
    ("sound", "Sound", [
        part("", [
            row("audio_device", "Sound comes from", "pick", "free", "The list fills after the game ran once.", source="by its nature"),
            row("audio_surround", "Always send 7.1 sound", "toggle", "free", "For headphones with Windows Sonic or Dolby Atmos.", source="by its nature"),
            row("audio_mute", "Mute the game", "toggle", "free", "No sound at all.", source="by its nature"),
            row("page:music", "Soundtrack", "action", "", "Listen to the game's music, read from your own game.", button="Open", keys=("soundtrack_volume", "soundtrack_speakers")),
        ]),
    ]),
    ("controls", "Controls", [
        part("Buttons", [
            row("page:buttons", "Buttons", "action", "free", "Choose which button or key does what, for controller and keyboard. Also the button combos and photo mode.",
                button="Change buttons", source="by its nature",
                keys=("pad_map", "key_map", "quit_key", "pad_combo_menu", "pad_combo_photo", "pad_combo_qa", "pad_combo_quit", "pad_photo_up", "pad_photo_down", "pad_photo_fast",
                "pad_photo_slow", "pad_photo_shot", "pad_photo_help", "pad_photo_world", "pad_photo_sticks")),
            row("menu_confirm", "Confirm in menus with", "seg", "free", "Cross as in the West, Circle as in Japan.", source="by its nature"),
        ]),
        part("Controller", [
            row("pad_guid", "Controller", "pick", "free", "Automatic takes the one you used last.", source="by its nature"),
            slider("stick_deadzone", "Left stick: dead zone", 0, 50, 1, " %", "free", "Raise it when the boy walks by himself.", source="by its nature"),
            slider("stick_deadzone_right", "Right stick: dead zone", 0, 50, 1, " %", "free", "Raise it when the camera turns by itself.", source="by its nature"),
            slider("trigger_threshold", "L2 / R2: press point", 1, 90, 1, " %", "free", "How far you press before it counts.", source="by its nature"),
        ]),
        part("Mouse", [
            row("mouse_enabled", "Mouse turns the camera", "toggle", "free", "Esc releases the mouse, a click in the game takes it back.", source="by its nature"),
            slider("mouse_sensitivity", "Mouse speed", 0.1, 5, 0.05, "", "free", "How far the camera turns.", 2, source="by its nature"),
            row("mouse_invert_y", "Mouse: swap up and down", "toggle", "free", "Up looks down.", source="by its nature"),
        ]),
        part("Photo mode", [
            row("photo_invert_y", "Photo mode: swap up and down", "toggle", "free", "For the right stick in photo mode.", source="by its nature"),
        ]),
    ]),
    ("interface", "Interface", [
        part("FPS display", [
            row("show_fps", "Show FPS", "toggle", "free", "A small display in the corner. F10 shows and hides it while you play.", source="by its nature"),
        ], "What it shows", [
            *[row(k, label, "toggle", "free", text, source="by its nature") for k, label, text in (
                ("overlay_fps", "FPS", "Pictures a second."), ("overlay_low1", "Slowest 1 %", "How low it falls in the slowest moments."),
                ("overlay_frametime", "Time of each picture", "In milliseconds."), ("overlay_gpu", "Graphics card", "Its name and how busy it is."),
                ("overlay_cpu", "Processor", "How busy the game keeps it."), ("overlay_vram", "Video memory", "Used and free."), ("overlay_ram", "Memory", "Used and all."),
                ("overlay_upscaler", "Upscaler", "Which one is running."))],
            slider("overlay_scale", "Text size", 50, 300, 10, " %", "free", "Size of the text.", source="by its nature"),
            row("overlay_corner", "Corner", "pick", "free", "Where it stands.", source="by its nature"),
            slider("overlay_opacity", "Background", 0, 100, 5, " %", "free", "0 % is no background.", source="by its nature"),
            row("overlay_layout", "Layout", "pick", "free", "Side by side or one under the other.", source="by its nature"),
        ]),
        part("Button hints", [
            row("button_icons", "Button pictures", "pick", "free", "The pictures in the game's hints.", source="by its nature"),
            row("hide_hints", "Hide button hints", "toggle", "free", "The tutorial still runs, nothing is skipped.", source="by its nature"),
        ]),
        part("Languages", [
            _START["game_language"],
            row("ui_language", "Language of the game menu", "pick", "free", "For our menu in the game (Insert). This window is English for now.", source="by its nature"),
        ]),
    ]),
    ("game", "Game", [
        part("When it starts", [
            row("skip_logos", "Skip the logos", "toggle", "", "Goes straight to the title.", note="faster start"),
            row("auto_continue", "Continue at once", "toggle", "", "Skips the title too and loads your last save.", note="faster start"),
            row("slow_motion", "Slow motion scenes", "seg", "", "Two moments of the story play in slow motion. You can skip the slow motion, not the moments."),
        ]),
        part("Yours", [
            row("page:presets", "Your own presets", "action", "", "Save how everything is set now, load it again, or share it as a file.", button="Open", keys=()),
            row("page:saves", "Saves", "action", "", "Back up your saves and put a backup back.", button="Open", keys=()),
            row("page:trophies", "Trophies", "action", "", "Names of the trophies and the pop-up when you get one.", button="Open", keys=("trophy_key", "trophy_popup")),
        ]),
        part("Game files", [
            row("game_dir", "Game folder", "folder", "", "Your dump of the game, version 01.03: the folder with eboot.bin, or one .zar file."),
            row("page:help", "Help", "action", "", "Report a problem, check your game files, clear the graphics cache, pack the game into one file.", button="Open", keys=()),
        ]),
        part("This launcher", [
            row("update_check", "Look for updates", "toggle", "", "Asks GitHub once when this window opens."),
            row("close_on_play", "Close while playing", "toggle", "free", "This window goes away when the game has started.", source="by its nature"),
            row("reopen_launcher", "Come back after playing", "toggle", "free", "Opens this window again when the game ends.", source="by its nature"),
        ]),
    ]),
]
GROUPS = [(group, name) for group, name, _parts in LAYOUT]
BY_GROUP = {group: [r for rows in parts for r in rows] for group, _name, parts in LAYOUT}

IN_GAME = ("Helmet, horns, outfits, Trico's moods and the other fun things are in the game: press Insert, or hold L2 and press R3.")

# keys only the game menu shows (the owner: tricks belong in the game, not in the launcher)
GAME_ONLY = ("trico_helmet", "mod_horns", "mod_foxtail", "boy_look", "boy_tattoos", "trico_drool", "mod_plays", "mod_throw_up", "mod_treasures", "mod_hints", "mod_mischief",
             "trust_meter", "trico_fur")
# not options: what the game notes for itself, values the launcher keeps, a page of another program's settings, the old launcher's own
NOT_ROWS = {"menu_music": "the old launcher's own background music", "recomp_start": "RecompLauncher's settings page", "bench_custom_points": "the benchmark page's list"}

DEVELOPER_FOLDS = [("Reading back from the card", ("gpu_readbacks", "readback_batch", "deferred_readback", "rb_hot", "fast_read_fault", "readback_linear", "stale_readback",
                                                   "gc_batch_download", "async_fences")),
                   ("Video memory", ("vram_budget_mb", "texture_cleanup", "keep_gpu_textures", "arena_release", "gc_live_budget")),
                   ("Shaders and drivers", ("direct_memory_access", "background_warmup", "block1d", "pipeline_binaries", "input_timing"))]


def developer(items, flags, flag_names):
    """The Developer page: a few rows of its own, then the technical switches of backports_table (`items`: key -> Item) and the test switches
    (`flags`: tlg_run.DEBUG_FLAGS, `flag_names`: name -> label)."""
    rows = [
        row("renderer", "Renderer", "seg", "", "The engine that draws. Classic is kept for comparison."),
        row("start_point", "Start at", "pick", "", "Starts at a scene. Your saves are put back when the game closes. Needs a save."),
        row("level_select", "Level select and QA menu", "toggle", "", "The game's own test menu: hold L1 and press L3."),
        row("debug_logging", "Full logging", "toggle", "", "For bug reports. Makes the game slower."),
        row("page:benchmark", "Benchmark", "action", "", "Visits scenes by itself and measures them. Your saves are put back.", button="Open", keys=()),
    ]
    for title, keys in DEVELOPER_FOLDS:
        for key in keys:
            if key == "gpu_readbacks":
                rows.append(row(key, "GPU readback mode", "seg", "", "How strictly the game waits for results of the card. Keep Precise.", fold=title))
            elif key == "vram_budget_mb":
                rows.append(slider(key, "Texture cache", 2000, 24000, 100, " MB", "", "Video memory for textures. 7000 is right for cards with 8 GB or more.", fold=title))
            else:
                item = items[key]
                rows.append(row(key, item.name, "toggle" if item.vtype == "bool" else "pick", "", item.what, fold=title))
    for flag in flags:
        rows.append(row("flag:" + flag[0], flag_names.get(flag[0], flag[0]), "toggle", "", f"Test switch {flag[1]}. Default: {'on' if flag[4] else 'off'}.", fold="Test switches",
                        keys=("debug_flags",)))
    return rows


# rows the Steam Deck's window leaves out: no mouse, one screen of its own, one controller, no window to close or bring back
DECK_HIDDEN = ("display_mode", "monitor", "gpu_id", "reflex", "mouse_enabled", "mouse_sensitivity", "mouse_invert_y", "close_on_play", "reopen_launcher", "pad_guid")


def all_rows(developer_rows=()):
    """Every row once (the start screen's rows stand in their groups too, but for START_ONLY)."""
    return [*(_START[k] for k in START_ONLY), *(r for g in BY_GROUP.values() for r in g), *developer_rows]


def deck_display():
    """The Deck's Display group: its start screen has no room for the quality, so the upscaler stands here too, behind the size."""
    found = list(BY_GROUP["display"])
    at = next(i for i, r in enumerate(found) if r["key"] == "resolution") + 1
    return found[:at] + [{**_START[k], "head": "Screen", "fold": ""} for k in START_ONLY] + found[at:]


def covered(developer_rows=()):
    """Every settings.json / tlg.ini key that has a place."""
    return {k for r in all_rows(developer_rows) for k in r["keys"]} | set(GAME_ONLY) | set(NOT_ROWS)

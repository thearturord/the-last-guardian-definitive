# The new launcher (PySide6 + QML)

Three levels, so nobody sees more than they need:

1. **Start screen:** five presets side by side under the picture (Integrated graphics, Balanced, Original, High, Ultra); beside it the chosen one in words,
   frame rate, screen, size, language, Play. A fresh install starts with
   **Original**: the game as on the PS4 Pro (its look is the normal PS4's; on a 4K screen it is drawn at 3360 x 1890 and enlarged by the game's own
   pass, `tlg_run.console_render_resolution`). On graphics inside the processor it starts with that preset. No preset touches the upscaler (DLSS, FSR, XeSS): it is off until the player chooses one, and their choice stays.
2. **Tweak:** every setting in six groups (Display, Graphics, Sound, Controls, Interface, Game), with headings that are always visible and the rarely
   used rows folded under them, a search field, "Undo changes". The start screen's rows stand there too. Each row says what it costs: graphics card,
   processor, free, or not measured yet. Dots are given to measured settings only.
3. **Developer:** behind a switch: renderer, start points, logs, benchmark, test switches.

## On a Steam Deck

A window of its own (`DeckMain.qml`, 1280 x 800, full screen) with the same rows and presets, everything with the Deck's buttons or a finger: A choose /
open / Play, B back / close, X undo changes (start screen: Help), Y Tweak, L1 / R1 the group, left / right the value, the menu button Play. Play has the
focus at the start. The line at the bottom says what the buttons do at that moment. The keys do the same (arrows, Enter, Esc, X, Y, Page Up / Down, M).
The controller is read through the port's helper (`deckpad.py`); it is stopped while the game runs.

It opens on a Deck (DMI product `Jupiter` / `Galileo`, or `SteamDeck=1`); `--deck` forces it (1280 x 800 window on a PC) and `--no-deck` the PC window.
Differences: the first preset is called **Steam Deck** and draws 1280 x 800 (a fresh start takes it, full screen); rows that have no use there are left
out (`rows.DECK_HIDDEN`), DLSS too. In Game Mode there is no file chooser, folder window or browser: those places say that Desktop Mode is needed.
A preset of your own is named after the date and time. No upscaler is switched on by any preset, here as on a PC.

It replaces the look of the Tk launcher (`port/launcher/tlg_launcher.py`), not its logic: every setting, the start steps and Play go through the
port's own `launcher/tlg_run.py`, so both launchers read and write the same `settings.json` and `tlg.ini` and can be used side by side. Tricks and fun
things (helmet, horns, outfits) are in the game's own menu, not here.

| File | What |
|---|---|
| `rows.py` | every setting: its place (group and heading, `LAYOUT`), words, control, cost label and where the label comes from. **A new setting gets its row here** (`tests/test_launcher_qml_settings.py` fails without one) |
| `needs.py` | What each option needs before it can work (a file, a graphics card, another option), for both windows: greys it and says why. A new option that hangs on something gets its rule here. |
| `presets.py` | the five presets, and how a player's own values come back when one is left |
| `values.py`, `backend.py` | reading and writing a row; the game folder, the pictures, Play |
| `tools.py`, `buttons.py` | the pages that open from Tweak (presets, saves, soundtrack, trophies, help, benchmark, buttons) |
| `DeckMain.qml`, `Deck*.qml`, `deck.py`, `deckpad.py` | the Steam Deck window; `DeckFocus` moves the controller's focus over the PC window's pages |
| `Main.qml` | the window; `StartPage`, `PresetBar`, `TweakPage`, and one file per page; `Seg`, `Pick`, `Toggle`, `Level`, `Cost`, `SettingLine` are the building blocks; colours in `Theme.qml` |

`python main.py --shots DIR` saves a picture of every view (with `--deck`: of the Deck window). `tests/test_launcher_qml_window.py` clicks through the
PC window without a screen, `tests/test_launcher_qml_deck.py` drives the Deck window with keys, controller lines and touch.

## Run and build (Windows)

```
python -m venv .venv
.venv\Scripts\python -m pip install -r requirements.txt
run.cmd          # from source
build.cmd        # dist\The Last Guardian\The Last Guardian.exe (PyInstaller, launcher.spec)
```

The exe from `build.cmd` is a **test build**: it loads the port's Python (`launcher/`, `scripts/`) from the port folder above it
at run time and runs the preparation scripts itself (`<exe> script.py`), so it only works inside this checkout.

## In the release package (beta)

`packaging/*/package.sh` builds it as **"The Last Guardian (beta launcher)"** next to the Tk launcher: `packaging/launcher.spec`
(`TLG_SPEC_QML`) adds a second exe to the same PyInstaller folder, sharing `_internal`, with the port's Python frozen in. At the
package root (`out/` and `scripts/` beside it, `backend_paths.RELEASE`) tlg_run sees it as the packaged launcher, and it takes the
same roles as the Tk one: `--script <file>` (the preparation scripts), `--play` (the in-game restart and the Play shortcut) and
`--clear-shader-cache`. The Tk launcher stays in the package; it still has the texture pack builder and the built-in updater.
On Linux the CI installs Qt's xcb libraries (`libxcb-cursor0` and others) so PyInstaller can bundle them.

## No game art ships

The pictures are the player's own: when a game folder is set, `gameart.py` reads from `trico_boot.psarc` (once, ~7 s; read again
when the archive changes) into `art/` next to `settings.json`:

- the title logos `textures/ui/menu/title_logo_effect_en.gnf` / `title_logo_effect.gnf` (Japanese when the language is `ja`),
- the 65 loading engravings `textures/ui/loading/loading_NN.gnf` and each one's paper colour (its top-left pixel),
- the loading screen's vignette `textures/effects/holemask_op_cl.gnf` (one quarter, mirrored into the four corners: inferred).

Before a game folder is chosen the title is set in Cormorant Garamond (`fonts/`, SIL Open Font License, `fonts/OFL.txt`).

## The loading screen

`Main.qml` replays the game's own loading screen (overlay mode ContinueLoading, `OverlayScreen_TickBody` @0127f180 in the
1.03 eboot): the pictures in a shuffled order that never repeats the one on screen, each shown 8 - c s (c random in -1.5..1.5),
the next fading in over it linearly in 2 s while both keep moving. About half stand still; the others take one of six moves
(rotations of +-5 deg, zooms 1.3 -> 1.0, pans of +-250 px, a 10-20 deg tilt) driven by p = t / 8, with the constants from the code.
Whether the rotation pivots are measured from the centre or the corner is inferred.

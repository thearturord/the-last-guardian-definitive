"""deck.py: is this a Steam Deck, and is it in Steam's Game Mode? No Qt here, so the tests can run it."""
import os
from pathlib import Path

PRODUCT_NAME = "/sys/devices/virtual/dmi/id/product_name"
MODELS = ("Jupiter", "Galileo")     # the Deck (LCD) and the Deck OLED


def is_deck(args, environ=None, product_name=PRODUCT_NAME):
    """Should the Steam Deck's window open? --deck and --no-deck (a docked Deck) decide; else the machine and Steam's own word for it."""
    if "--no-deck" in args:
        return False
    environ = os.environ if environ is None else environ
    if "--deck" in args or environ.get("SteamDeck") == "1":
        return True
    try:
        return Path(product_name).read_text(encoding="utf-8").strip() in MODELS
    except (OSError, UnicodeDecodeError):
        return False


def game_mode(environ=None):
    """In Game Mode (Steam's gamescope) no file chooser, folder window or browser can be used: that needs Desktop Mode."""
    environ = os.environ if environ is None else environ
    return bool(environ.get("GAMESCOPE_WAYLAND_DISPLAY")) or "gamescope" in environ.get("XDG_CURRENT_DESKTOP", "").lower() or environ.get("SteamGamepadUI") == "1"

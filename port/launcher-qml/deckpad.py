"""deckpad.py: the controller as the Steam Deck window's input. It reads the same helper as the Buttons page (buttons.py, pad_core.PadTool) and
turns what is held into actions: up, down, left, right (they repeat), a, b, x, y, l1, r1, menu. While the game runs the helper is stopped."""
import time

from PySide6.QtCore import QObject, Signal, Slot

BITS = {"a": 0, "b": 1, "x": 2, "y": 3, "menu": 6, "l1": 9, "r1": 10, "up": 11, "down": 12, "left": 13, "right": 14}   # pad_core.SDL_BUTTONS
REPEATS = ("up", "down", "left", "right")
FIRST_REPEAT, NEXT_REPEAT = 0.4, 0.11      # seconds a direction is held before it comes again
STICK = 0.5                                # how far the left stick counts as a direction
WAIT = 5.0                                 # the Buttons page stops waiting for a press after this
SAME = 0.12                                # in Desktop Mode Steam sends a key for a button too: the second of the two is dropped


class DeckPad(QObject):
    action = Signal(str)

    def __init__(self, buttons, launcher, clock=time.monotonic):
        super().__init__()
        self.buttons, self.launcher, self.clock = buttons, launcher, clock
        buttons.keep = True             # leaving the Buttons page must not stop the helper
        self._down = {}                 # action -> when it repeats (inf: held, but not ours)
        self._fresh = True              # what is down at the first look is not a press
        self._waiting, self._since = "", 0.0
        self._from_pad, self._from_key = {}, {}
        buttons.stateChanged.connect(self._tick)
        launcher.busyChanged.connect(self._busy)

    @Slot()
    def start(self):
        self._busy()

    def close(self):
        self.buttons.keep = False
        self.buttons.stop()

    @Slot()
    def _busy(self):
        """The game has the controller to itself while it runs."""
        if self.launcher.busy:
            self.buttons.release()
        else:
            self._down, self._fresh = {}, True
            self.buttons.start()

    @Slot(str, result=bool)
    def fromKey(self, name):
        """A key arrived that stands for `name`: act on it?"""
        now = self.clock()
        if now - self._from_pad.get(name, -SAME * 2) < SAME:
            return False
        self._from_key[name] = now
        return True

    def _held(self):
        held = set()
        for bits, lx, ly in self.buttons.held():
            held |= {name for name, bit in BITS.items() if bits & (1 << bit)}
            held |= {name for name, on in (("left", lx < -STICK), ("right", lx > STICK), ("up", ly < -STICK), ("down", ly > STICK)) if on}
        return held

    @Slot()
    def _tick(self):
        if self.launcher.busy or not self.buttons.held():
            return
        now, held = self.clock(), self._held()
        waiting, was = self.buttons.waiting, self._waiting
        if waiting != was:
            self._waiting, self._since = waiting, now
        if waiting or was or self._fresh:      # these presses are for the Buttons page, or were down before we looked
            self._down, self._fresh = {name: float("inf") for name in held}, False
            if waiting and now - self._since > WAIT:
                self.buttons.cancel()
            return
        self._down = {name: at for name, at in self._down.items() if name in held}
        for name in sorted(held, key=list(BITS).index):
            if name not in self._down:
                self._down[name] = now + FIRST_REPEAT
            elif name in REPEATS and now >= self._down[name]:
                self._down[name] = now + NEXT_REPEAT
            else:
                continue
            if now - self._from_key.get(name, -SAME * 2) >= SAME:
                self._from_pad[name] = now
                self.action.emit(name)

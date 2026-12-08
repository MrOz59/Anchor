"""Emit only the mod's six keypad pulses while the verified DAI window owns focus."""
import asyncio
from dataclasses import dataclass
from pathlib import Path
import time


class NotFocused(ValueError):
    def __init__(self):
        super().__init__("jogo sem foco")


@dataclass
class Preview:
    async def pulse(self, channel):
        if not 1 <= channel <= 6:
            raise ValueError("Canal inválido")
        return "simulated"


class GameInput:
    def __init__(self, game, patience=0.0):
        from Xlib import X, XK, display
        from Xlib.ext import xtest

        self.game = game
        self.patience = patience  # seconds an order waits for the game window to get focus
        self.x = X
        self.xtest = xtest
        self.display = display.Display(game.display)  # None falls back to this process's DISPLAY
        self.root = self.display.screen().root
        self.send_lock = asyncio.Lock()
        self.codes = {i: self.display.keysym_to_keycode(XK.string_to_keysym(f"KP_{i}")) for i in range(1, 7)}
        if not self.display.has_extension("XTEST") or not all(self.codes.values()):
            raise ValueError("XWayland/X11 não oferece XTEST ou o mapa do teclado numérico")

    def ready(self):
        from Xlib import error
        proc = Path("/proc") / str(self.game.pid)
        try:
            if (proc / "comm").read_text().strip().lower() != "dragonageinquis":
                return False
            win = self.display.get_input_focus().focus
            # Wine can focus a child of the top-level window.
            for _ in range(16):
                if not hasattr(win, "get_full_property") or win.id == self.root.id:
                    return False
                prop = win.get_full_property(self.display.intern_atom("_NET_WM_PID"), self.x.AnyPropertyType)
                if prop is not None:
                    return bool(len(prop.value) and prop.value[0] == self.game.pid)
                win = win.query_tree().parent
        except (OSError, error.XError):
            return False
        return False

    async def pulse(self, channel):
        deadline = time.monotonic() + self.patience
        while True:
            try:
                return await self.press(channel)
            except NotFocused:
                if time.monotonic() >= deadline:
                    raise
                await asyncio.sleep(0.1)

    async def press(self, channel):
        code = self.codes[channel]
        async with self.send_lock:
            # Check the recipient and enqueue key-down before another X client can change focus.
            self.display.grab_server()
            try:
                if not self.ready():
                    raise NotFocused
                if self.display.query_keymap()[code // 8] & (1 << (code % 8)):
                    raise ValueError("tecla ocupada")
                self.xtest.fake_input(self.display, self.x.KeyPress, code)
            finally:
                self.display.ungrab_server()
                self.display.sync()
            try:
                await asyncio.sleep(0.09)
            finally:
                self.xtest.fake_input(self.display, self.x.KeyRelease, code)
                self.display.sync()
        return "sent"

    def close(self):
        self.display.close()

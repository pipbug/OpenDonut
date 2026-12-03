#!/usr/bin/env python3
"""Echo Dot 3 buttons + LED ring <-> Linux Voice Assistant (peripheral API v2).

- Volume up/down   -> volume_up / volume_down (LVA's shared volume; HA in sync)
- Action, short    -> listening_start (talk without the wake word; stops ringing timers)
- Action, >= 0.8 s -> listening_stop (stop the reply)
- Mic mute switch  -> hardware_mute_type/status (read-only: only the button clears
                      it) and LVA's own mute (muted_on/off) so Home Assistant shows it
- LED ring (12 RGB segments, sysfs) follows LVA: listening blue, thinking cyan,
  speaking light blue, error orange flash, muted red, volume bar on changes.

Input: /dev/input/event0 (gpio-keys: KEY_VOLUMEUP, KEY_VOLUMEDOWN, KEY_PROPS,
SW_MUTE_DEVICE). Runs as root (input device + LED sysfs) with LVA's venv Python
for `websockets`. LED_SCALE (0..1, default 0.25) dims the whole ring.
"""
import asyncio
import fcntl
import json
import os
import struct
import time

import websockets

DEV = "/dev/input/event0"
LVA = "ws://127.0.0.1:6055/v2"
SCALE = float(os.environ.get("LED_SCALE", "0.25"))

EV_KEY, EV_SW = 0x01, 0x05
KEY_VOLUMEDOWN, KEY_VOLUMEUP, KEY_PROPS = 114, 115, 130
SW_MUTE_DEVICE = 0x0E
EVENT = struct.Struct("llHHi")  # struct input_event (64-bit timeval)
LONG_PRESS = 0.8
REPEAT_MIN = 0.15               # throttle auto-repeat of held volume keys


def eviocgsw(length):
    """_IOR('E', 0x1b, length): read the switch state bitmap."""
    return (2 << 30) | (length << 16) | (ord("E") << 8) | 0x1B


def mute_switch_on(fd):
    buf = bytearray(8)
    fcntl.ioctl(fd, eviocgsw(len(buf)), buf)
    return bool(buf[SW_MUTE_DEVICE // 8] & (1 << (SW_MUTE_DEVICE % 8)))


class Ring:
    """12 RGB segments as sysfs LEDs <color>:indicator-<n> (segment 0 next to Mute)."""

    def __init__(self):
        self.f = {c: [open(f"/sys/class/leds/{c}:indicator-{n}/brightness", "w")
                      for n in range(12)] for c in ("red", "green", "blue")}

    def set(self, colors):
        for n, (r, g, b) in enumerate(colors):
            for c, v in zip(("red", "green", "blue"), (r, g, b)):
                f = self.f[c][n]
                f.seek(0)
                f.write(str(int(v * SCALE)))
                f.flush()

    def fill(self, rgb, count=12):
        self.set([rgb if n < count else (0, 0, 0) for n in range(12)])


STATE_COLOR = {
    "wake_word": (0, 0, 255), "listening": (0, 0, 255), "speech_detected": (0, 0, 255),
    "thinking": (0, 160, 255), "tts": (60, 120, 255), "announce": (60, 120, 255),
}


class Bridge:
    def __init__(self):
        self.ws = None
        self.ring = Ring()
        self.state = "idle"
        self.muted = False
        self.overlay_until = 0.0  # volume bar shown until this time
        self.volume = 0

    async def send(self, kind, name, data=None):
        if self.ws is None:
            return
        msg = {kind: name}
        if data is not None:
            msg["data"] = data
        try:
            await self.ws.send(json.dumps(msg))
        except websockets.ConnectionClosed:
            pass

    def redraw(self):
        if time.monotonic() < self.overlay_until:
            self.ring.fill((255, 255, 255), round(self.volume * 12 / 100))
        elif self.muted:
            self.ring.fill((255, 0, 0))
        elif self.state in STATE_COLOR:
            self.ring.fill(STATE_COLOR[self.state])
        elif self.state == "pipeline_error":
            self.ring.fill((255, 80, 0))
        else:
            self.ring.fill((0, 0, 0))

    async def show_volume(self):
        self.overlay_until = time.monotonic() + 1.5
        self.redraw()
        await asyncio.sleep(1.6)
        self.redraw()

    async def report_mute(self, on):
        self.muted = on
        await self.send("event", "hardware_mute_status", {"status": "muted" if on else "unmuted"})
        await self.send("command", "muted_on" if on else "muted_off")
        self.redraw()

    async def lva_loop(self, fd):
        while True:
            try:
                async with websockets.connect(LVA) as ws:
                    self.ws = ws
                    await self.send("event", "hardware_mute_type", {"type": "read_only"})
                    await self.report_mute(mute_switch_on(fd))
                    async for raw in ws:
                        msg = json.loads(raw)
                        ev, data = msg.get("event"), msg.get("data") or {}
                        if ev == "state":
                            self.state = data.get("state", "idle")
                        elif ev == "volume_status":
                            old, self.volume = self.volume, int(data.get("volume", 0))
                            if old != self.volume:
                                asyncio.create_task(self.show_volume())
                        elif ev == "mute_status":
                            self.muted = data.get("status") == "muted"
                        self.redraw()
            except (OSError, websockets.WebSocketException):
                pass
            self.ws = None
            await asyncio.sleep(3)  # LVA not up (yet): retry

    async def input_loop(self, fd):
        loop = asyncio.get_running_loop()
        queue = asyncio.Queue()
        loop.add_reader(fd, lambda: queue.put_nowait(os.read(fd, EVENT.size * 16)))
        pressed_at, last_repeat = {}, 0.0
        while True:
            data = await queue.get()
            for off in range(0, len(data) - EVENT.size + 1, EVENT.size):
                _, _, typ, code, value = EVENT.unpack_from(data, off)
                now = time.monotonic()
                if typ == EV_SW and code == SW_MUTE_DEVICE:
                    await self.report_mute(bool(value))
                elif typ == EV_KEY and code in (KEY_VOLUMEUP, KEY_VOLUMEDOWN):
                    if value == 1 or (value == 2 and now - last_repeat >= REPEAT_MIN):
                        last_repeat = now
                        await self.send("command", "volume_up" if code == KEY_VOLUMEUP else "volume_down")
                elif typ == EV_KEY and code == KEY_PROPS:
                    if value == 1:
                        pressed_at[code] = now
                    elif value == 0 and code in pressed_at:
                        held = now - pressed_at.pop(code)
                        await self.send("command", "listening_stop" if held >= LONG_PRESS else "listening_start")


async def main():
    fd = os.open(DEV, os.O_RDONLY | os.O_NONBLOCK)
    bridge = Bridge()
    bridge.redraw()
    await asyncio.gather(bridge.lva_loop(fd), bridge.input_loop(fd))


if __name__ == "__main__":
    asyncio.run(main())

#!/usr/bin/env python3
"""Echo Dot 3 buttons + LED ring <-> Linux Voice Assistant (peripheral API v2).

- Volume up/down   -> volume_up / volume_down (LVA's shared volume; HA in sync);
                      held: silent volume_set steps after 0.35 s every 0.12 s
                      (gpio-keys has no autorepeat here; LVA's volume_up would
                      also play its step sound on every repeat)
- Action           -> starts or ends a response, by LVA's state:
                      idle -> listening_start (talk without the wake word);
                      busy -> listening_stop, which OpenDonut's LVA patch
                      (lva-patches/0001) turns into: listening -> end the
                      utterance now (HA answers it), thinking -> abort the run,
                      replying -> stop the reply; timer ringing -> timer_stop;
                      muted -> the ring flashes red (LVA ignores the button then)
- Mic mute switch  -> hardware_mute_type/status (read-only: only the button clears
                      it) and LVA's own mute (muted_on/off) so Home Assistant shows it
- LED ring (12 RGB segments, sysfs) follows LVA: listening blue, thinking cyan,
  speaking light blue, error orange flash, muted red, volume bar on changes.
- Beam lock: LVA's wake_word state (or speech_detected after a button start)
  sends donut-aec SIGUSR1, which pins its beam on the talker; idle or
  pipeline_error sends SIGUSR2. A TV elsewhere in the room then cannot pull
  the beam away between the user's words (aec/afe.h lock_beam).

Input: /dev/input/event0 (gpio-keys: KEY_VOLUMEUP, KEY_VOLUMEDOWN, KEY_PROPS,
SW_MUTE_DEVICE). Runs as root (input device + LED sysfs) with LVA's venv Python
for `websockets`. LED_SCALE (0..1, default 0.25) dims the whole ring.
"""
import asyncio
import fcntl
import json
import os
import signal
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
REPEAT_DELAY, REPEAT_EVERY = 0.35, 0.12  # software repeat for held volume keys
STEP = 10                                # %, same as LVA's --peripheral-volume-step 0.1
DEBUG = os.environ.get("DONUT_BUTTONS_DEBUG") == "1"


def eviocgsw(length):
    """_IOR('E', 0x1b, length): read the switch state bitmap."""
    return (2 << 30) | (length << 16) | (ord("E") << 8) | 0x1B


def mute_switch_on(fd):
    buf = bytearray(8)
    fcntl.ioctl(fd, eviocgsw(len(buf)), buf)
    return bool(buf[SW_MUTE_DEVICE // 8] & (1 << (SW_MUTE_DEVICE % 8)))


def signal_aec(sig):
    """Send sig to every donut-aec process (by /proc/*/comm; it runs as lva, we are root)."""
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            with open(f"/proc/{pid}/comm") as f:
                if f.read().strip() != "donut-aec":
                    continue
            os.kill(int(pid), sig)
        except OSError:
            pass  # exited meanwhile, or not ours to signal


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
        self.timer = "idle"
        self.muted = False
        self.overlay_until = 0.0  # volume bar shown until this time
        self.volume = 0
        self.beam_locked = False

    def follow_beam(self):
        """Lock donut-aec's beam for a request, release it when LVA is idle again."""
        if self.state in ("wake_word", "speech_detected") and not self.beam_locked:
            self.beam_locked = True
            signal_aec(signal.SIGUSR1)
        elif self.state in ("idle", "pipeline_error") and self.beam_locked:
            self.beam_locked = False
            signal_aec(signal.SIGUSR2)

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
                            self.follow_beam()
                        elif ev == "timer_status":
                            self.timer = data.get("status", "idle")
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
            self.state = "idle"  # LVA gone: no request to hold the beam for
            self.follow_beam()
            await asyncio.sleep(3)  # LVA not up (yet): retry

    async def flash_muted(self):
        """Action while muted: blink the (red) ring off and on so the press is seen."""
        for _ in range(2):
            self.ring.fill((0, 0, 0))
            await asyncio.sleep(0.15)
            self.redraw()
            await asyncio.sleep(0.15)

    async def action(self):
        if self.muted:
            asyncio.create_task(self.flash_muted())
        elif self.timer == "ringing":
            await self.send("command", "timer_stop")
        elif self.state in ("idle", "pipeline_error"):
            await self.send("command", "listening_start")
        else:
            await self.send("command", "listening_stop")

    def at_limit(self, up):
        return self.volume >= 100 if up else self.volume <= 0

    async def repeat(self, up):
        """Held volume key: silent steps from the tracked volume until the release."""
        await asyncio.sleep(REPEAT_DELAY)
        while True:
            if self.at_limit(up):
                if up:  # at 100 % LVA sends no volume_status: show the full bar ourselves
                    asyncio.create_task(self.show_volume())
            else:
                self.volume = max(0, min(100, self.volume + (STEP if up else -STEP)))
                await self.send("command", "volume_set", {"volume": self.volume})
            await asyncio.sleep(REPEAT_EVERY)

    async def input_loop(self, fd):
        loop = asyncio.get_running_loop()
        queue = asyncio.Queue()
        loop.add_reader(fd, lambda: queue.put_nowait((time.time(), os.read(fd, EVENT.size * 16))))
        repeaters = {}
        while True:
            arrived, data = await queue.get()
            for off in range(0, len(data) - EVENT.size + 1, EVENT.size):
                sec, usec, typ, code, value = EVENT.unpack_from(data, off)
                if DEBUG and typ in (EV_KEY, EV_SW):
                    print("input type=%d code=%d value=%d kernel=%.3f lag=%.0f ms"
                          % (typ, code, value, sec + usec / 1e6, (arrived - sec - usec / 1e6) * 1000), flush=True)
                if typ == EV_SW and code == SW_MUTE_DEVICE:
                    await self.report_mute(bool(value))
                elif typ == EV_KEY and code in (KEY_VOLUMEUP, KEY_VOLUMEDOWN):
                    cmd = "volume_up" if code == KEY_VOLUMEUP else "volume_down"
                    if value == 1:
                        if code == KEY_VOLUMEUP and self.at_limit(True):
                            asyncio.create_task(self.show_volume())  # already at 100 %
                        await self.send("command", cmd)
                        if code in repeaters:
                            repeaters.pop(code).cancel()
                        repeaters[code] = asyncio.create_task(self.repeat(code == KEY_VOLUMEUP))
                    elif value == 0 and code in repeaters:
                        repeaters.pop(code).cancel()
                elif typ == EV_KEY and code == KEY_PROPS and value == 1:
                    await self.action()  # on press: no wait for the release


async def main():
    fd = os.open(DEV, os.O_RDONLY | os.O_NONBLOCK)
    bridge = Bridge()
    bridge.redraw()
    await asyncio.gather(bridge.lva_loop(fd), bridge.input_loop(fd))


if __name__ == "__main__":
    asyncio.run(main())

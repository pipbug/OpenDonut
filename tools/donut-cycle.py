#!/usr/bin/env python3
"""Hands-free kernel test cycle for donut over UART0 + USB.

  tools/donut-cycle.py fastboot            # mainline (adb or UART) or Fire OS/TWRP (adb) -> kaeru fastboot
  tools/donut-cycle.py flash [boot.img]    # -> fastboot, flash boot_a, reboot, capture boot log
  tools/donut-cycle.py mainline            # same as flash with out/boot-donut.img
  tools/donut-cycle.py fireos              # -> fastboot, flash stock boot_a, wait for adb
  tools/donut-cycle.py log [seconds]       # capture UART (answers the login shell's size query)

fireos needs FREEDONUT_STOCK_BOOT=/path/to/stock/boot_a.img (the unit's own backup;
never committed). Fire OS boots unprovisioned with root adb (boot-root zip); do
NOT set it up on Wi-Fi: a regular OTA may rewrite LK/preloader and kill the unlock.

Fastboot entry writes the AOSP BCB command "bootonce-bootloader" into misc offset 0
(32-byte command field only; the slot BCB at 0x360 is untouched) and reboots. kaeru
boots fastboot and clears the field [verified 2026-12-01]. Needs a reachable mainline
shell on ttyS0: a kernel that never reaches /init still needs Volume Down at power-on.
"""
import glob
import subprocess
import sys
import time

import serial  # pyserial

BAUD = 921600
MISC = "/dev/mmcblk0p8"
OUT = "out"


def port():
    ports = sorted(glob.glob("/dev/cu.usbserial-*") + glob.glob("/dev/ttyUSB*"))
    if not ports:
        sys.exit("no USB serial adapter found")
    return ports[0]


def sh(s, cmd, wait=2.0):
    """Run cmd in the donut shell, return output until the next prompt or timeout."""
    s.reset_input_buffer()
    s.write((cmd + "\n").encode())
    buf, end = b"", time.time() + wait
    while time.time() < end:
        buf += s.read(4096)
        if buf.rstrip().endswith(b"\x1b[6n"):  # busybox prompt + cursor query
            break
    return buf.decode("latin1")


def fastboot_devices():
    r = subprocess.run(["fastboot", "devices"], capture_output=True, text=True)
    return r.stdout.strip()


ADB_TCP = "192.168.7.2:5555"  # mainline: adbd over the USB ECM link (initramfs/usb-gadget)


def adb_state():
    # mainline adbd is TCP-only over USB networking; harmless when it is not there
    try:
        subprocess.run(["adb", "connect", ADB_TCP], capture_output=True, timeout=4)
    except subprocess.TimeoutExpired:
        pass
    r = subprocess.run(["adb", "get-state"], capture_output=True, text=True)
    return r.stdout.strip()  # "device" (Fire OS), "recovery" (TWRP) or ""


def adb_mainline():
    """True on mainline (7.x, no /data); None if adb does not answer."""
    try:
        r = subprocess.run(["adb", "shell", "cat /proc/sys/kernel/osrelease; ls /data 2>&1"],
                           capture_output=True, text=True, timeout=10).stdout
    except subprocess.TimeoutExpired:
        return None
    return r.startswith("7.") and "No such file" in r  # Fire OS is 4.4 with /data


def adb_to_fastboot():
    """Write the BCB over adb and reboot: mainline (initramfs busybox, adbd from
    initramfs/usb-gadget) or Fire OS / TWRP (our static busybox; toybox dd did not stick)."""
    mainline = adb_mainline()
    if mainline is None:
        return False  # adbd not answering (mainline adbd can wedge): caller uses UART
    if mainline:
        script = (f"grep -q PARTNAME=misc /sys/class/block/{MISC[5:]}/uevent || exit 1; "
                  "printf bootonce-bootloader > /tmp/bcb; "
                  "dd if=/dev/zero bs=1 count=13 >> /tmp/bcb 2>/dev/null; "
                  f"dd if=/tmp/bcb of={MISC} bs=32 count=1 conv=notrunc,fsync 2>/dev/null; sync; "
                  f"dd if={MISC} bs=19 count=1 2>/dev/null")
        try:
            out = subprocess.run(["adb", "shell", script], capture_output=True, text=True,
                                 timeout=15).stdout
        except subprocess.TimeoutExpired:
            return False
        if "bootonce-bootloader" not in out:
            sys.exit(f"BCB write via adb did not read back ({out!r}); not rebooting")
        # synchronous (a backgrounded reboot dies with the adb shell session), and
        # SysRq-b rather than reboot -f: a driver wedged in probe holds its device
        # lock and blocks the shutdown pass forever [verified 2026-12-02]
        try:
            subprocess.run(["adb", "shell", "sync; echo b > /proc/sysrq-trigger"],
                           capture_output=True, timeout=10)
        except subprocess.TimeoutExpired:
            pass
        return True
    tmp = "/data/local/tmp" if adb_state() == "device" else "/tmp"
    bb = f"{tmp}/busybox"
    subprocess.run(["adb", "push", "initramfs/busybox", bb], check=True, capture_output=True)
    script = (f"B={bb}; chmod 755 $B; M=$($B ls /dev/block/platform/*/by-name/misc | $B head -1); "
              "$B printf bootonce-bootloader > " + tmp + "/bcb; "
              "$B dd if=/dev/zero bs=1 count=13 >> " + tmp + "/bcb 2>/dev/null; "
              "$B dd if=" + tmp + "/bcb of=$M bs=32 count=1 conv=notrunc,fsync 2>/dev/null; $B sync; "
              "$B dd if=$M bs=19 count=1 2>/dev/null")
    out = subprocess.run(["adb", "shell", script], capture_output=True, text=True).stdout
    if "bootonce-bootloader" not in out:
        sys.exit(f"BCB write via adb did not read back ({out!r}); not rebooting")
    subprocess.run(["adb", "reboot"])
    return True


def to_fastboot():
    if fastboot_devices():
        print("already in fastboot")
        return
    if adb_state() in ("device", "recovery") and adb_to_fastboot():
        for _ in range(60):
            time.sleep(1)
            if fastboot_devices():
                print("fastboot up")
                return
        sys.exit("no fastboot device after 60 s")
    with serial.Serial(port(), BAUD, timeout=0.2) as s:
        if "PARTNAME=misc" not in sh(s, f"grep PARTNAME /sys/class/block/{MISC[5:]}/uevent"):
            sys.exit(f"{MISC} is not misc or no shell on UART; hold Volume Down at power-on instead")
        # 19-byte command + NUL padding to the 32-byte field
        sh(s, "printf 'bootonce-bootloader' > /tmp/bcb && "
              "dd if=/dev/zero bs=1 count=13 >> /tmp/bcb 2>/dev/null && "
              f"dd if=/tmp/bcb of={MISC} bs=32 count=1 conv=notrunc,fsync 2>/dev/null")
        chk = sh(s, f"dd if={MISC} bs=32 count=1 2>/dev/null | head -c 19")
        if "bootonce-bootloader" not in chk:
            sys.exit("BCB write did not read back; not rebooting")
        s.write(b"sync; reboot -f\n")
    for _ in range(40):
        time.sleep(1)
        if fastboot_devices():
            print("fastboot up")
            return
    sys.exit("no fastboot device after 40 s")


def capture(seconds, path=None):
    """Capture UART; answer the login shell's terminal-size query as 50x200."""
    buf, answered = b"", False
    with serial.Serial(port(), BAUD, timeout=0.2) as s:
        end = time.time() + seconds
        while time.time() < end:
            buf += s.read(8192)
            if not answered and b"\x1b[999;999H\x1b[6n" in buf:
                s.write(b"\x1b[50;200R")
                answered = True
                end = min(end, time.time() + 1.5)
    if path:
        open(path, "wb").write(buf)
    return buf


def flash(img):
    to_fastboot()
    subprocess.run(["fastboot", "flash", "boot_a", img], check=True)
    log = f"{OUT}/donut-uart-log.txt"
    # start capturing before the reboot so the preloader/LK output is kept
    import threading
    t = threading.Thread(target=capture, args=(30, log))
    t.start()
    time.sleep(0.5)
    subprocess.run(["fastboot", "reboot"], check=True)
    # kaeru has once ACKed reboot and stayed in fastboot; retry if it is still there
    for _ in range(3):
        time.sleep(4)
        if not fastboot_devices():
            break
        print("still in fastboot; retrying reboot")
        subprocess.run(["fastboot", "reboot"])
    t.join()
    text = open(log, "rb").read().decode("latin1")
    up = "donut: mainline" in text
    print(f"boot log: {log} ({'shell reached' if up else 'NO SHELL: check the log'})")
    sys.exit(0 if up else 1)


def fireos():
    import os
    img = os.environ.get("FREEDONUT_STOCK_BOOT")
    if not img or not os.path.isfile(img):
        sys.exit("set FREEDONUT_STOCK_BOOT to the stock boot_a.img from this unit's backup")
    to_fastboot()
    subprocess.run(["fastboot", "flash", "boot_a", img], check=True)
    subprocess.run(["fastboot", "reboot"], check=True)
    for _ in range(3):
        time.sleep(4)
        if not fastboot_devices():
            break
        subprocess.run(["fastboot", "reboot"])
    for _ in range(150):
        time.sleep(1)
        if adb_state() == "device":
            print("Fire OS adb up")
            return
    sys.exit("no adb device after 150 s (power-cycle if adb never appears)")


if __name__ == "__main__":
    cmd = sys.argv[1] if len(sys.argv) > 1 else ""
    if cmd == "fastboot":
        to_fastboot()
    elif cmd == "fireos":
        fireos()
    elif cmd == "mainline":
        flash(f"{OUT}/boot-donut.img")
    elif cmd == "flash":
        flash(sys.argv[2] if len(sys.argv) > 2 else f"{OUT}/boot-donut.img")
    elif cmd == "log":
        sys.stdout.write(capture(float(sys.argv[2]) if len(sys.argv) > 2 else 10).decode("latin1"))
    else:
        sys.exit(__doc__)

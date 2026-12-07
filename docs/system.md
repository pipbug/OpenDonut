# System

Boot, A/B updates, persistence, networking, the voice satellite and the other
userspace services. Boot-chain internals (LK, kaeru, BCB) are in
[boot-chain.md](boot-chain.md).
Tags: **[verified]** on hardware, **[inferred]** not verified.

## Partitions

| Partition | Use |
|---|---|
| boot_a | the running kernel (LK always boots boot_a) |
| boot_b | known-good copy of the last kernel that passed a health check |
| system_a / system_b | rootfs A/B, selected by the initramfs. A fresh install goes to system_b, and system_a may keep Fire OS until the first `donut-slot install` |
| userdata | ext4 at /data: persistent state and A/B bookkeeping |
| misc | bootloader message only (`bootonce-bootloader`, `boot-recovery`) |
| swdl | TWRP, untouched |

## Boot and rollback

The kernel carries a busybox initramfs (`initramfs/init`). The initramfs mounts
userdata, chooses a rootfs slot, mounts it read-write and runs `switch_root`.
Press Enter on the UART within 2 s, or let any step fail, and you get a rescue
shell with USB networking and adb instead.

State lives in `/data/opendonut/boot/`: `slot` (known-good slot, default b),
`try`, `kernel-tries`, `kernel-good`, `failed`, `last-boot`.

- **Rootfs**: a slot on trial gets 3 boots, counted down before each one, and then the known-good slot boots again. A slot that does not mount, or has no `/sbin/init` and `/etc/os-release`, is skipped at once.
- **Kernel**: if boot_a differs from boot_b, the kernel is on trial. After 3 boots without a good mark the initramfs copies boot_b over boot_a and reboots. It only does this if boot_b still matches `kernel-good`, so it never restores an image that never passed. A kernel that does not reach the initramfs is not covered: use kaeru fastboot (Volume Down at power-on).
- **Good mark**: `donut-boot-ok.timer` fires 60 s after boot. It waits up to 5 min for `donut-slot health`: the system is running, and adbd, usb-gadget, donut-aec and linux-voice-assistant are active. Then `donut-slot mark-good` promotes the slot, ends any trial and copies a new boot_a into boot_b.
- **Hangs**: systemd drives the mtk-wdt watchdog (`RuntimeWatchdogSec=20s`), and `CONFIG_PANIC_TIMEOUT=10`, so hangs and panics count as failed boots.

`donut-slot` commands:

| Command | Effect |
|---|---|
| `status` | slots, trial state, kernel state |
| `install -` | write a raw rootfs image from stdin to the slot not booted, e2fsck it, label it and put it on trial |
| `try a\|b` | boot a slot on trial |
| `health`, `mark-good` | used by donut-boot-ok |
| `kernel-save` / `kernel-restore` | copy boot_a to boot_b / boot_b to boot_a |

## Persistent state

fstab mounts `PARTLABEL=userdata` at /data (nofail). `donut-persist.service`
bind-mounts these from `/data/opendonut/`, seeding each from the rootfs on first
boot:

`/etc/wpa_supplicant`, `/var/lib/bluetooth`, `/etc/ssh`, `/root`, `/var/log/journal`, `/var/lib/alsa`

apt lists and cache are moved to /data as well, to save rootfs space. Wi-Fi
networks, pairings, host keys, mixer state and the voice satellite all survive
rootfs reflashes. `/etc/machine-id` is not persisted yet, so DHCP may hand out a
new address after a reflash.

userdata is formatted without `orphan_file` and `metadata_csum_seed`, so Fire OS's 4.4 kernel can still mount it.

## Access

- **USB**: the MUSB port runs as a CDC-ECM gadget (1d6b:0104). The donut is 192.168.7.2 and serves the host 192.168.7.1 by DHCP. Use `adb connect 192.168.7.2:5555` (root, no authentication) or ssh. adb over FunctionFS is not used: the MUSB gadget occasionally loses a bulk OUT transfer and wedges adbd (docs/upstream.md). `donut-usb-watchdog` rebinds the gadget if the host has not configured it 20 s after binding, up to 5 times.
- **UART**: TM59 TX / TM60 RX, 1.8 V, 921600 8N1, root autologin on ttyS0.
- **ssh**: Debian's default `PermitRootLogin prohibit-password`. Add a key to `/root/.ssh/authorized_keys`.

adb is root without authentication. Keep the USB link between the donut and your own machine.

## Wi-Fi

MT7668 through MediaTek's vendor driver (coral `mt7668-wifi-mod`, pinned commit),
ported to 7.3 as `tools/patches/mt7668-wifi-mod-linux-7.3.patch`. It works on
2.4 and 5 GHz with WPA2 (VHT80 1x1, 433 Mbit/s link) [verified]. The firmware is
not redistributable and comes from your own backup (`tools/extract-wifi-fw.sh`).
The unit runs in eFuse calibration mode, so EEPROM_MT7668.bin is never read.

The MAC comes from IDME at boot: `donut-wifi-mac` writes a `wifi.cfg` MacOverride copy into /run before the driver loads. It is never stored.

Known issue: the driver's probe fails on roughly 1 boot in 8, cause unknown.
- `mt7668-wifi-mod-probe-unwind.patch` makes a failed probe clean up fully.
- `mt7668-wifi-mod-probe-log.patch` enables the driver's error messages: `journalctl -k -b <boot> | grep '\[wlan\]'`.
- `donut-wifi-watchdog` rebinds the SDIO function if wlan0 is missing 60 s after boot. If that fails, it reboots once.
- The module parameter `test_fail_probe=N` injects failures for testing.

## Bluetooth

btmtksdio (mainline) on SDIO function 2 with `mediatek/mt7668pr2h.bin` from
linux-firmware, plus BlueZ. The controller is BT 4.2. `donut-bt-addr` sets the
public address from IDME before bluetoothd starts.

## Voice satellite

[Linux Voice Assistant](https://github.com/OHF-Voice/linux-voice-assistant) v2.0.0 (ESPHome protocol) runs as user `lva` (uid 988, lingering).

- **Install**: `donut-lva-setup.service` installs LVA (pinned commit, editable venv) and the audio-only libmpv bundle onto `/data/opendonut/` when they are missing. It needs internet and takes about 3 minutes. It also applies `lva-patches/*.patch` on each run unless they are already in.
- **Ports**: ESPHome API on :6053 (mDNS-advertised), peripheral API on :6055.
- **Volume**: LVA's software volume, from the buttons or Home Assistant. A fresh install starts at 50 %. The amp gain stays fixed.
- **Buttons and LED ring**: `donut-buttons.service` bridges gpio-keys to the peripheral API.
  - Vol+/-: LVA volume.
  - Mic mute switch: hardware mute state.
  - Action button, depending on state:
    - muted: the ring blinks red.
    - timer ringing: stop the timer.
    - idle: start listening without the wake word.
    - listening, after speech started: end the utterance now.
    - listening, before speech: abort quietly.
    - thinking: cancel the run.
    - answering: stop the reply, and do not open a follow-up turn.
  - LED ring colours: listening blue, thinking cyan, answering light blue, muted red, plus a volume bar.
- **Wake words**: LVA's bundled models, or any microWakeWord model (`.tflite` + `.json`) placed in `/data/opendonut/lva/linux-voice-assistant/wakewords/` and selected in Home Assistant. LVA's stored per-slot sensitivity overrides a model's cutoff.
- **Tuning in Home Assistant**:
  - Turn LVA's mic noise suppression off: donut-aec already shapes the signal.
  - If replies cut themselves off, raise the stop-word sensitivity to about 0.85. Residual echo of the reply can trigger "stop".

## LEDs, sensors, CPU, memory

- **LED ring**: IS31FL3236 at 22 kHz PWM (kernel/patches/0007 fixes the audible whine). 36 sysfs LEDs `<color>:indicator-<n>`; segment 0 sits between Vol-down and Mute, numbered clockwise.
- **Light sensor**: TSL2572 as iio:device0. It sits behind the top cover, so use 0.699 s integration / 120x gain and the raw ch0 value; lux needs calibration.
- **CPU**: cpufreq 598 / 747.5 / 1001 MHz (schedutil) at the bootloader's fixed 1.15 V Vproc, with `mediatek-cpufreq` as a module. Higher OPPs need 1.2..1.3 V and a Vproc (RT5738) driver, which does not exist yet. Mainline has no thermal sensor driver for MT8516.
- **Memory**: 485 MiB RAM plus zram swap (half of RAM, lz4, swappiness 100).

## Building the kernel by hand

`tools/build-kernel.sh` does all of this in a container. On a Linux host:

```sh
cd linux-7.3.7
for p in /path/to/opendonut/kernel/patches/*.patch; do patch -p1 < "$p"; done
cp /path/to/opendonut/kernel/dts/mt8516-amazon-donut.dts arch/arm64/boot/dts/mediatek/
echo 'dtb-$(CONFIG_ARCH_MEDIATEK) += mt8516-amazon-donut.dtb' >> arch/arm64/boot/dts/mediatek/Makefile
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- defconfig
scripts/kconfig/merge_config.sh -m .config /path/to/opendonut/kernel/donut.config
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j"$(nproc)" Image mediatek/mt8516-amazon-donut.dtb
/path/to/opendonut/tools/pack-boot.sh arch/arm64/boot/Image arch/arm64/boot/dts/mediatek/mt8516-amazon-donut.dtb
```

The sound driver (`kernel/sound/mt8167`), the initramfs contents and the Wi-Fi
module are wired in by `tools/build-kernel.sh`. Read it for the full sequence.

Boot images must stay under LK's limits:
- The kernel loads at 0x40200000 (2 MiB-aligned).
- The decompressed Image must be under 24 MiB, which LK's inflate allows.
- The Image must end below BL31 at 0x43000000.

`pack-boot.sh` checks all three.

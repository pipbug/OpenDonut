# OpenDonut

Mainline Linux on the Amazon Echo Dot 3rd gen (2018, D9N29T, "donut", MediaTek MT8516), running a local Home Assistant voice satellite. No Fire OS, no Amazon kernel, no cloud.

Kernel 7.3.7 with a handful of patches, Debian 13 (trixie) arm64 userspace, [Linux Voice Assistant](https://github.com/OHF-Voice/linux-voice-assistant) speaking the ESPHome protocol to Home Assistant.

> [!IMPORTANT]
> Still under active development.

## Status

Works on hardware:

| Area | State |
|---|---|
| Boot | mainline 7.3.7 from boot_a through the unlocked LK/kaeru; initramfs switch_roots to Debian on system_a or system_b (rescue shell + adb if neither boots) |
| Updates + rollback | A/B rootfs: `donut-slot install` writes the slot not running and boots it on trial; a boot counts once a health check passes 1-5 min in, and 3 boots without one return to the known-good slot. A new kernel in boot_a is on trial against the last good one kept in boot_b, and is put back from boot_b after 3 failed boots. The hardware watchdog and a 10 s panic reboot turn hangs into failed boots (HANDOFF.md 8p) |
| Audio | speaker (TAS2770 over I2S), 4 microphones (2x TLV320ADC3101, TDM, 16 kHz), echo reference (AWB loopback of the speaker feed); MT8167 AFE driver vendored from MediaTek's BSP and ported to 7.3; PipeWire + WirePlumber |
| Wi-Fi | MT7668 via MediaTek's vendor driver (mainline has none), ported to 7.3 as a patch; 2.4 + 5 GHz, WPA2 |
| Bluetooth | btmtksdio (mainline), BlueZ |
| Addresses | Wi-Fi and BT MACs read from this unit's IDME at boot, never stored |
| Storage | rootfs on system_a/system_b (1 GiB each); state on userdata (ext4 at /data): Wi-Fi networks, BT pairings, ssh host keys, journal, mixer state, the voice satellite |
| Access | USB networking (CDC-ECM, donut = 192.168.7.2): `adb connect 192.168.7.2:5555` (root, no auth) and ssh |
| Voice | Linux Voice Assistant v2.0.0 with an audio-only libmpv, adopted in Home Assistant (wake word -> speech-to-text -> intent -> spoken reply works end to end); volume / action / mic-mute buttons and the 12-segment LED ring bridged to it; the action button starts a request without the wake word, and pressed again ends it: while you talk it ends your sentence now, while Home Assistant thinks it cancels, while it answers it stops the answer (small patch to LVA, rootfs/overlay/usr/local/share/opendonut/lva-patches). OpenDonut's own sound effects (sounds/) replace LVA's; files of the same name in /data/opendonut/sounds/ override them in turn (wakeup, start-listening, processing, pipeline-ended, timer-finished, mute, unmute, volume-step, volume-limit; any extension mpv plays). Wake word on the test unit: the community microWakeWord model "hey atlas" (installed on /data, not in the image) |
| Speaker processing | Fire OS's playback chain rebuilt as a PipeWire filter-chain sink (speaker/): stereo-to-mono (the speaker takes one channel), automatic volume leveling, the volume-dependent speaker EQ (extracted from your own backup, not in the repo) and the 4-band compressor/limiter with a -2 dBFS ceiling (HANDOFF.md 8n) |
| Echo cancellation + beamforming | donut-aec: all 4 mics and the speaker loopback read from ALSA in lockstep, then Fire OS's ASR front end rebuilt from its structure (aec/afe.h): per-mic subband NLMS echo cancellation with a variable step size, 8 fixed superdirective beams, a beam-referenced canceller for the echo left over, and selection of the beam group the talker is in; one channel into PipeWire as "Donut microphones (echo cancelled)". Handles the mute switch (which cuts the mics' power) without passing garbage or unlearning the echo path. About 22 % of one core. Wake word over the device's own playback at full amp on a 5 V supply, donut standing normally: 29/78 vs 25/78 for WebRTC AEC3 on one mic (still available: `--frontend aec3`) and 1/78 on the raw mic, no false triggers (HANDOFF.md 8m) |
| LEDs | IS31FL3236 ring at 22 kHz PWM (mainline fix, kernel/patches/0007) |
| Memory | 485 MiB RAM plus zram swap (LZ4, half of RAM) |
| CPU | 598 / 747.5 / 1001 MHz (schedutil) at the bootloader's fixed 1.15 V; no Vproc driver yet |

Not done yet: wake-word tuning ("hey atlas" also fires on similar phrases), eMMC HS200, CPU voltage scaling (frequencies above 1 GHz). Known issue: the Wi-Fi driver's probe fails on about 1 boot in 8 (cause unknown); a watchdog retries it about a minute after boot (rebind, then one reboot). Details, and how each item was verified: [HANDOFF.md](HANDOFF.md).

## Requirements

- An Echo Dot 3rd gen **unlocked** with kamakiri-donut (see its XDA thread), with kaeru fastboot and TWRP in swdl.
- A full eMMC backup of **your own** unit (`tools/backup.sh`, from TWRP over adb). The Wi-Fi firmware comes out of it and nothing else can replace it.
- Docker with an arm64 engine. On Apple Silicon: `colima start --arch aarch64 --vm-type vz --mount-type virtiofs --cpu 8 --memory 8`.
- USB data to the donut (for fastboot and the USB network).

## Build

```sh
tools/extract-wifi-fw.sh /path/to/your-backup/system_a.img   # MT7668 Wi-Fi firmware -> initramfs/firmware/ (gitignored)
tools/build-kernel.sh      # kernel, DTB, initramfs, adbd, Wi-Fi module, BT firmware -> out/boot-donut.img
tools/build-libmpv.sh      # audio-only FFmpeg + libmpv -> out/libmpv-bundle.tar.gz
tools/build-aec.sh         # mic front end (ALSA, echo cancellation, beamforming; WebRTC AEC3 fallback) -> out/donut-aec
tools/extract-speaker-eq.sh /path/to/your-backup/system_a.img   # Fire OS speaker EQ -> out/speaker-eq/ (gitignored; optional)
tools/build-speaker.sh     # speaker chain (LADSPA plugin for PipeWire) -> out/opendonut-speaker.so
tools/build-rootfs.sh      # Debian trixie + rootfs/overlay -> out/rootfs-system_b.simg, out/rootfs.img.gz
```

Everything builds in containers (`opendonut-build` image, `opendonut-linux` volume) from pinned, checksummed sources. The first kernel build spends about 15 minutes fetching sources.

## Flash

Get the donut into kaeru fastboot: the first time with kamakiri-donut's own `boot-fastboot.sh`, later from a running OpenDonut with `tools/donut-cycle.py fastboot` (writes the bootloader message to misc and reboots).

```sh
fastboot flash boot_a out/boot-donut.img
fastboot flash system_b out/rootfs-system_b.simg   # 11-14 minutes through kaeru
fastboot reboot
```

`tools/donut-cycle.py flash` does the kernel cycle hands-free from a running system (fastboot, flash boot_a, reboot, wait for adb). The new kernel runs on trial: once a boot passes the health check it is copied into boot_b as the known-good kernel, and after 3 boots without one the initramfs puts boot_b's copy back.

Rootfs updates once OpenDonut runs (no fastboot; the running slot stays untouched until the new one has proven itself):

```sh
adb push out/rootfs.img.gz /data/local/tmp/
adb shell 'gzip -dc /data/local/tmp/rootfs.img.gz | donut-slot install - && rm /data/local/tmp/rootfs.img.gz && reboot'
adb shell donut-slot status
```

First boot, once:

1. userdata as ext4 that Fire OS's kernel can still mount (erases Fire OS's /data): `mkfs.ext4 -L opendonut_data -O ^orphan_file,^metadata_csum_seed /dev/disk/by-partlabel/userdata`, then reboot.
2. Wi-Fi: add your network to `/etc/wpa_supplicant/wpa_supplicant-wlan0.conf` on the device (it lives on /data; never in the repo), then `systemctl restart wpa_supplicant@wlan0`.
3. `donut-lva-setup.service` installs the voice satellite onto /data when it is missing (libmpv from the image, LVA from GitHub at a pinned commit; about 3 minutes, needs internet). Later rootfs reflashes keep it.
4. In Home Assistant: Settings > Devices & services; the ESPHome device ("Echo Dot") is discovered.

## Safety rules

These protect a device that cannot be recovered without the bootrom exploit:

- **Never write** to mmcblk0boot0 (preloader), mmcblk0boot1 (IDME), lk_a, lk_b, tee1, tee2, expdb (kaeru), kb, dkb, persist, or the GPT. Writable: boot_a, boot_b, system_a, system_b, userdata, cache, misc (bootloader-message bytes only). swdl holds TWRP: leave it.
- Test kernels go to boot_a only; never switch slots (the preloader then loads lk_b).
- **No per-unit data in the repo**: no device dumps, IDME values (MACs, serial, `mac_sec`, RF calibration), nothing from a live /proc/device-tree, and no Wi-Fi credentials. The stock DTS files in reference/ are Amazon's factory trees and contain none.
- **The kamakiri-donut kit is all-rights-reserved**: it is never committed, wrapped, ported or scripted here. Use its scripts as published.
- **Firmware is not redistributable**: Wi-Fi firmware only from your own backup (gitignored); BT firmware is fetched from linux-firmware at build time.
- adb is root without authentication over the USB link: fine on a cable to your own machine, not something to expose further.

## Layout

| Path | Contents |
|---|---|
| kernel/dts/ | mt8516-amazon-donut.dts |
| kernel/donut.config | config fragment over arm64 defconfig |
| kernel/patches/ | mainline fixes (clocks, MMC, audio dividers, ADC3101, LED PWM) |
| kernel/sound/mt8167/ | vendored MT8167 AFE + donut machine driver |
| sounds/ | OpenDonut's sound effects (Kira's own), installed to /usr/local/share/opendonut/sounds |
| initramfs/ | busybox initramfs: A/B slot and kernel-trial logic, switch_root, rescue shell, USB gadget + adbd |
| rootfs/overlay/ | Debian config: networking, persistence, MAC setup, PipeWire, voice satellite, buttons/LEDs |
| speaker/ | speaker chain: Fire OS's AVL + EQ + multiband compressor/limiter (C++, LADSPA plugin for PipeWire's filter-chain) |
| aec/ | donut-aec mic front end (C++: ALSA, afe.h echo cancellation + beamforming, WebRTC AEC3 built from source as a fallback) |
| tools/build-*.sh | kernel, libmpv, echo canceller, rootfs builds (Docker) |
| tools/pack-boot.sh | Image + DTB -> LK-compatible boot.img (MTK header, stock offsets) |
| tools/donut-cycle.py | fastboot entry and hands-free kernel test cycle |
| tools/extract-wifi-fw.sh | Wi-Fi firmware from your own system_a backup |
| tools/backup.sh | full eMMC backup over adb from TWRP, hash-verified |
| tools/gpt-slots.py | dump GPT entry attributes from a raw image |
| tools/patches/ | Wi-Fi driver port, adbd, tinyalsa |
| docs/ | [hardware map](docs/hardware.md), [boot chain](docs/boot-chain.md), [upstream candidates](docs/upstream.md) |
| reference/stock-dts/ | Amazon's factory DTBs (Proto..PVT), decompiled |
| HANDOFF.md | detailed state, verification notes, next steps |

## Credits

Unlock: R0rt1z2, xyzz, chaosmaster, bengris32 (kamakiri-donut, kaeru). Hardware notes cross-checked with HuskerMinion's TECHO5 and bboe's firebreak. Audio and Wi-Fi drivers start from MediaTek's GPL sources (AIoT BSP, Coral mt7668-wifi-mod). Voice: Open Home Foundation's Linux Voice Assistant.

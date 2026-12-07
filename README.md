# OpenDonut

OpenDonut runs mainline Linux on the Amazon Echo Dot 3rd gen (2018, D9N29T, "donut", MediaTek MT8516) and turns it into a local Home Assistant voice satellite. No Fire OS, no Amazon kernel, no cloud.

The stack is Linux 7.3.7 with a handful of patches, a Debian 13 (trixie) arm64 userspace, and [Linux Voice Assistant](https://github.com/OHF-Voice/linux-voice-assistant), which speaks the ESPHome protocol to Home Assistant.

> [!IMPORTANT]
> Use OpenDonut at your own risk. A mistake in the wrong partition can brick a unit that only the bootrom exploit can recover.

## Status

| Area | State |
|---|---|
| Boot | Mainline kernel from boot_a through the unlocked LK/kaeru. The initramfs picks the Debian rootfs on system_a or system_b; a rescue shell with adb comes up if neither boots |
| Updates | A/B rootfs and kernel with automatic rollback: an update runs on trial and is reverted after 3 boots that fail a health check. The hardware watchdog and panic reboot turn hangs into failed boots |
| Audio | Speaker (TAS2770), 4 microphones (2x TLV320ADC3101, TDM), echo reference (AFE loopback); PipeWire |
| Mic front end | 4-mic echo cancellation and beamforming (donut-aec), modelled on Fire OS's ASR front end |
| Speaker processing | Volume leveling, volume-dependent EQ (from your own backup), 4-band compressor/limiter |
| Voice | Linux Voice Assistant: wake word, speech-to-text, intent and spoken reply work end to end. The buttons and the 12-segment LED ring are bridged to it; the action button starts, ends or cancels a request |
| Wi-Fi | MT7668, MediaTek's vendor driver ported to 7.3; 2.4 and 5 GHz, WPA2 |
| Bluetooth | btmtksdio (mainline), BlueZ |
| MAC addresses | Read from the unit's IDME at boot, never stored |
| Access | USB networking (adb and ssh at 192.168.7.2), UART |
| CPU / memory | 598–1001 MHz cpufreq at a fixed 1.15 V; 485 MiB RAM plus zram swap |

Not done yet:
- eMMC HS200.
- CPU voltage scaling (needs a Vproc driver for clocks above 1 GHz).
- Wake-word tuning.

Known issue: the Wi-Fi driver's probe fails on about 1 boot in 8. A watchdog rebinds the driver, or reboots once, about a minute after boot.

## Requirements

- An Echo Dot 3rd gen **unlocked** with kamakiri-donut, with kaeru and TWRP in swdl. Follow the [kamakiri-donut XDA thread](https://xdaforums.com/t/unlock-root-twrp-unbrick-amazon-echo-dot-3rd-gen-2018-donut.4801400/), which also covers unbricking.
- Docker with an arm64 engine. On Apple Silicon, for example: `colima start --arch aarch64 --vm-type vz --mount-type virtiofs --cpu 8 --memory 8`.
- `adb` and `fastboot` on the host, and a USB data connection to the donut.

## Install

### 1. Back up your unit

Boot TWRP (Volume Up at power-on) and run:

```sh
tools/backup.sh            # full eMMC dump over adb, hash-verified -> donut-backup-<date>/
```

Keep this backup. It is your only way back, and the build needs its `system_a.img`: the Wi-Fi firmware and the speaker EQ are extracted from it and cannot be obtained anywhere else.

### 2. Build

```sh
tools/build-all.sh donut-backup-<date>/system_a.img
```

This builds the kernel, rootfs and userspace components in containers, from pinned, checksummed sources. The first run spends about 15 minutes fetching sources. The outputs land in `out/`. The individual `tools/build-*.sh` scripts can also be run on their own.

### 3. Flash

Put the donut into kaeru fastboot with kamakiri-donut's `boot-fastboot.sh` (or Volume Down at power-on), then:

```sh
fastboot flash boot_a out/boot-donut.img
fastboot flash system_b out/rootfs-system_b.simg   # takes 11-14 minutes
fastboot reboot
```

### 4. First boot

Connect over USB: `adb connect 192.168.7.2:5555`, then `adb shell`.

1. Format userdata for OpenDonut's persistent state. This erases Fire OS's /data:
   ```sh
   mkfs.ext4 -L opendonut_data -O ^orphan_file,^metadata_csum_seed /dev/disk/by-partlabel/userdata
   reboot
   ```
2. Add your Wi-Fi network (it is stored on /data only), then reboot:
   ```sh
   wpa_passphrase 'SSID' 'passphrase' | grep -v '#psk' >> /etc/wpa_supplicant/wpa_supplicant-wlan0.conf
   reboot
   ```
3. On this boot, with internet, `donut-lva-setup` installs the voice satellite onto /data, which takes about 3 minutes. Follow it with `journalctl -fu donut-lva-setup`.
4. In Home Assistant, go to **Settings > Devices & services**. The ESPHome device "Echo Dot" is discovered; add it and pick a wake word.

Recommended Home Assistant settings for the device:
- Turn the satellite's noise suppression off.
- Set the stop-word sensitivity to about 0.85.

## Updating

**Rootfs.** This works over adb and needs no fastboot. The running slot stays untouched until the new one passes its health check:

```sh
adb push out/rootfs.img.gz /data/local/tmp/
adb shell 'gzip -dc /data/local/tmp/rootfs.img.gz | donut-slot install - && rm /data/local/tmp/rootfs.img.gz && reboot'
adb shell donut-slot status
```

**Kernel.** Run `tools/donut-cycle.py flash` from the host while OpenDonut is running. It enters fastboot, flashes boot_a and reboots. The new kernel boots on trial against the known-good copy in boot_b, and is put back after 3 boots that fail the health check. A kernel that never reaches the initramfs needs Volume Down at power-on and a manual `fastboot flash boot_a`.

**Fastboot.** To enter fastboot from a running system, use `tools/donut-cycle.py fastboot`.

## Safety rules

The bootloader stages cannot be recovered without the bootrom exploit:

- **Never write** to mmcblk0boot0 (preloader), mmcblk0boot1 (IDME), lk_a, lk_b, tee1, tee2, expdb (kaeru), kb, dkb, persist, or the GPT.
  - Writable: boot_a, boot_b, system_a, system_b, userdata, cache, and misc (bootloader-message bytes only).
  - swdl holds TWRP: leave it alone.
- **Never switch A/B slots** in the bootloader. The preloader then loads lk_b. Kernels always go to boot_a.
- **Never connect Fire OS to the internet.** An OTA can rewrite the bootloader and remove the unlock.
- **Keep per-unit data out of the repo**: device dumps, IDME values (MACs, serial, RF calibration), Wi-Fi credentials.
- adb is root without authentication over the USB link. Do not expose it beyond a cable to your own machine.

## Layout

| Path | Contents |
|---|---|
| kernel/ | board DTS, config fragment, mainline fixes (patches/), vendored MT8167 AFE + machine driver (sound/mt8167/) |
| initramfs/ | busybox initramfs: A/B and kernel-trial logic, rescue shell, USB gadget + adbd |
| rootfs/overlay/ | Debian configuration and OpenDonut services |
| aec/ | donut-aec microphone front end |
| speaker/ | speaker processing chain (LADSPA plugin for PipeWire) |
| sounds/ | OpenDonut's sound effects |
| tools/ | build scripts, boot image packer, backup, fastboot/flash helper, patches for third-party sources |
| reference/stock-dts/ | Amazon's factory device trees (Proto..PVT), decompiled |
| docs/ | [hardware](docs/hardware.md), [boot chain](docs/boot-chain.md), [system](docs/system.md), [audio](docs/audio.md), [upstream candidates](docs/upstream.md) |

## Licensing

OpenDonut is GPLv2 ([LICENSE.md](LICENSE.md)). The Wi-Fi firmware and the speaker EQ are Amazon/MediaTek files without a redistribution licence. They come only from your own backup and are never committed. The Bluetooth firmware is fetched from linux-firmware at build time. The kamakiri-donut kit is all-rights-reserved and is not included: use it as published.

## Credits

- Unlock: R0rt1z2, xyzz, chaosmaster, bengris32 ([kamakiri-donut](https://xdaforums.com/t/unlock-root-twrp-unbrick-amazon-echo-dot-3rd-gen-2018-donut.4801400/), kaeru).
- Hardware notes: cross-checked with HuskerMinion's TECHO5 and bboe's firebreak.
- Drivers: the audio and Wi-Fi drivers start from MediaTek's GPL sources (AIoT BSP, Coral mt7668-wifi-mod).
- Voice: the Open Home Foundation's Linux Voice Assistant.

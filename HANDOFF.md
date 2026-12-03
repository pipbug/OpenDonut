# FreeDonut handoff (2026-11-30)

Goal: Echo Dot 3rd gen (D9N29T, "donut", MT8516) as a Home Assistant voice satellite on a mainline kernel (target v7.3.7) with our own userspace. Fire OS and Amazon's 4.4.22 kernel are to be removed entirely; TWRP stays in swdl.

Read `docs/hardware.md` and `docs/boot-chain.md` first. `reference/stock-dts/` holds Amazon's factory DTBs (decompiled, no per-unit data).

## State

Done:
- Device unlocked (kamakiri-donut + kaeru), TWRP in swdl, root adb in TWRP.
- Full eMMC backup verified (user's machine, not in repo): mmcblk0, boot0, boot1 (IDME) all hash-matched. `tools/backup.sh`.
- Stock DTB, boot.img header, kernel blob format, and LK DTB fixups analysed (docs/boot-chain.md).
- Stage 1 board DTS `kernel/dts/mt8516-amazon-donut.dts`: compiles against v7.3.7 headers with no warnings. Never booted.
- `kernel/donut.config` fragment (Kconfig symbols verified to exist in 7.3.7). Never built.
- `tools/pack-boot.sh`: MTK header + mkbootimg v0 with stock offsets. Header generator reproduces the stock header byte-for-byte. Never run end to end.
- Minimal busybox initramfs (`initramfs/`), built into the kernel.

Not done / not verified on hardware:
- **Mainline 7.3.7 boots to a busybox shell on ttyS0 (2026-11-30)** from boot_a: 4 CPUs, 485 MiB, eMMC (HS), buttons on EINT, MT7668 SDIO enumerated (037a:7608/7668, SDR104). Needs no PSCI cpuidle states and the clock patches in kernel/patches/ (no `clk_ignore_unused`; see docs/boot-chain.md). USB D+ (TM5) pad was torn off; rewired at the removed D+ ESD diode pad, enumerates at high speed [verified 2026-12-01]. UART0 verified: TM59 TX / TM60 RX, 1.8 V, 921600; preloader/LK/kaeru log readable (docs/boot-chain.md).
- `fastboot getvar all` captured. kaeru has no `fastboot boot`; slot switching also swaps lk_a/lk_b in the preloader, so test kernels go to boot_a (docs/boot-chain.md).
- Preloader-handshake recovery path (`boot-recovery.sh`) not yet tested by the user.
- 0x40080000 alignment, IS31FL3236 SDB polarity, GPIO107 semantics on mainline, I2S0/I2S3 roles.

## Plan

Partition use (agreed with user):

| Partition | Use |
|---|---|
| boot_a | mainline kernel (LK boots _a while slot control is uninitialised) |
| boot_b | known-good kernel copy; restored over boot_a from TWRP if needed |
| system_a/b | rootfs A/B, selected by our initramfs with our own tries/successful state |
| userdata | persistent data + A/B state: ext4 `freedonut_data` at /data, in use [verified 2026-12-02] |
| swdl | TWRP, untouched |
| misc | BCB only (`boot-recovery` / `bootonce-bootloader`) |

Bring-up uses `fastboot boot` from RAM if kaeru allows it; Fire OS stays in boot_a until Linux is proven and the recovery path is tested.

## Next tasks, in order

1. With user: UART0 TX pad (GPIO63), `fastboot getvar all`, test `boot-recovery.sh` once.
2. Done: shell on ttyS0. Clock freeze and msdc2 `invalid index 176` fixed (kernel/patches/0001, 0002; candidates for upstream). MM power domain now off via SCPSYS (others were already off from LK; docs/hardware.md). Follow-ups: restore stock boot_b from backup; consider U-Boot chainload in boot_a to escape LK's inflate/size limits.
3. Enable eMMC HS200 (`mmc-hs200-1_8v`, max-frequency 200 MHz) once HS52 is stable.
4. Stage 2: i2c0 enabled; LED ring done (36 sysfs LEDs, docs/hardware.md); TSL2572 light sensor done (iio:device0; set 0.699 s / 120x from userspace, lux needs calibration); mic ADCs at 0x18/0x1a ACK at 100 kHz i2c0. TAS2770 on i2c2 probes and answers (rev 0x40); ALSA/ASoC built in. Image trimmed 22.0 -> 16.7 MB (other MediaTek SoCs' clk/pinctrl, other PMICs, NFS root, VT/fbdev, hibernation, THP, audit, KALLSYMS_ALL, HID); ~8 MB headroom under LK's 24 MiB cap. AFE: MediaTek AIoT BSP (mtk-v5.10) mt8167 driver vendored in kernel/sound/mt8167, ported to 7.3, probes (all FE/BE DAIs registered). Speaker playback works on mainline (2026-12-02) [verified]: card "donut" (kernel/sound/mt8167/mt8516-donut.c), hw:0,0 = FE DL1 -> O03/O04 -> BE I2S (I2S1 out muxed onto the I2S_8CH pads) -> TAS2770 ASI1, the route Fire OS uses (moved off the HDMI memif so AWB can tap it). Needed: kernel/patches/0003 (mt8516 audio-divider gates) and ASI1 Sel = Left (set by the machine driver in fixup_controls; the amp's default "I2C offset" plays an empty slot). Test: `tinyplay /usr/share/tone-1k.wav -D 0 -d 0`. tinyalsa 2.0.0 is patched (tools/patches/): its pcm_state() pushed a stale appl_ptr through the SYNC_PTR fallback (arm64 has no status/control mmap), which made RW playback xrun and RW capture return old ring data faster than real time (2026-12-02). TAS2770 INT_LTCH0 bit 2 (TDM clock error) latches on every stream stop; harmless. Mic capture works (2026-12-02) [verified: all 4 channels pick up the speaker's 1 kHz tone at -28..-31 dBFS over a -105..-120 dBFS floor, capture runs in real time]: `tinycap /tmp/m.wav -D 0 -d 1 -c 4 -r 16000 -b 32`, no userspace setup. The kernel configures both ADC3101 exactly as Fire OS does (all page 0/1 registers that matter read back identical): tlv320adc3xxx with kernel/patches/0004 (optional reset GPIO, soft reset; GPIO2 stays on adc-reset-hog), 0005 (PLL from BCLK when there is no MCLK clock; 2.048 MHz -> 16 kHz divider set) and 0006 (set_tdm_slot: data offset + DOUT Hi-Z); the machine driver sets DSP_B + slots (ADC1 = 0x18 slots 0-1, ADC2 = 0x1a slots 2-3) and the control defaults (DIF_2L_3L / DIF_2R_3R inputs at 0 dB, PGA 12 dB, unmuted). mic-init is gone. Format: TDM 4 x 32-bit slots, 16 kHz, SoC clock master (BCK 2.048 MHz), ADC PLL from BCLK; AFE opt-in mediatek,tdm-in-exact-slots + tdm-in-lrck-cycle = 1, BE LEFT_J. Reference taken live from Fire OS (docs/hardware.md). Echo reference works (2026-12-02) [verified]: hw:0,2 = AWB <- DL1 loopback ("DL Input" BE), `tinycap /tmp/r.wav -D 0 -d 2 -c 2 -r 48000 -b 16`; bit-exact copy of the speaker feed, same APLL as the mics. Next for voice: userspace AEC (PipeWire echo-cancel or WebRTC AEC3 in the satellite) reading hw:0,1 + hw:0,2 in one process; 48 kHz reference vs 16 kHz mics needs resampling there.
4b. adb on mainline (2026-12-02) [verified]: usb0 MUSB peripheral (Inventra DMA) as a CDC-ECM gadget (1d6b:0104); the donut is 192.168.7.2 and serves the Mac 192.168.7.1 by udhcpd (no router/DNS); static AOSP 5.1.1 adbd (Ubuntu 18.04 android-tools source + tools/patches/android-tools-5.1.1-*) listens on TCP: `adb connect 192.168.7.2:5555` (tools/donut-cycle.py does it). Root shell, no auth (bring-up only). 60/60 random pushes + 8 MB md5-verified, ~5 MB/s, 0 interface errors in 120k packets. adb over FunctionFS was dropped: about 1 push in 10-20 lost a bulk OUT transfer and wedged adbd for good (DMA and PIO alike; not ZLP-related). `adb reboot bootloader` is patched to write the BCB and reboot(2). Image 21.0 MB of LK's 24 MiB cap.
5. Bluetooth works (2026-12-02) [verified]: btmtksdio built in on SDIO func 2 (037a:7668), `mediatek/mt7668pr2h.bin` (linux-firmware 20240909, fetched by tools/build-kernel.sh) in the initramfs; hci0 up in 763 ms; HCI 8 / LMP 9 (BT 4.2), manufacturer 70. `hciprobe hci0 10`: a 10 s LE scan heard 81 advertisers (-47..-100 dBm). Without bluetoothd nobody unmasks LE events: hciprobe sets the event masks itself (a scan without them returns nothing). Open: the controller reports an unprogrammed-looking BD address; stock takes it from IDME (wire via set_bdaddr / btmgmt at runtime, never commit it). Userspace (BlueZ) later with the rootfs.
6. Audio: port MT8516 AFE (start from BayLibre 2019 series and coral linux-mtk mt8167 AFE), machine driver for TAS2770 (I2S_8CH, 96 kHz S24_LE) + 2x ADC3101 (TDM_RX, 4 ch) + AWB loopback for echo reference. Internal codec/jack later.
7. Wi-Fi scans on mainline (2026-12-02) [verified]: MediaTek's MT7668 driver (coral mt7668-wifi-mod @ 50e0779, GPLv2/BSD; mainline has no MT7668 Wi-Fi) ported to 7.3 as tools/patches/mt7668-wifi-mod-linux-7.3.patch (cfg80211 7.x op wrappers, cfg80211-owned cookies, vendor command policy, proc_ops, kernel_read/write, eth_hw_addr_set, no strncpy; fixes a container_of() on a pointer member). tools/build-kernel.sh clones the pinned commit, applies the patch and puts wlan_mt6632_sdio.ko (2.3 MB) in the initramfs via generated initramfs/wifi.list; CFG80211=y + CFG80211_WEXT=y. Firmware (WIFI_RAM_CODE_MT7668.bin, WIFI_RAM_CODE2_SDIO_MT7668.bin, mt7668_patch_e2_hdr.bin, EEPROM_MT7668.bin, wifi.cfg) is not redistributable: tools/extract-wifi-fw.sh copies it from your own system_a.img backup (gitignored). Load by hand for now: `insmod /lib/modules/wlan_mt6632_sdio.ko` (probe crashes must not cost a reflash; rmmod/insmod cycles work). `iw dev wlan0 scan`: 72-79 BSS on 2.4 + 5 GHz, no kernel warnings. Static iw 6.9 / wpa_supplicant 2.11 (nl80211, SAE, OpenSSL) are pushed to /tmp over adb: the Image is at 22.7 of LK's 24 MiB, so userland tools wait for the rootfs. Associates and routes (2026-12-02) [verified]: wpa_supplicant 2.11 (nl80211) WPA2-PSK/CCMP on 5 GHz ch 36 in ~5 s, busybox udhcpc lease, gateway ~2 ms, internet 0% loss, `iw link` 433 Mbit/s TX (VHT 80 MHz, 1x1) at -50 dBm. Credentials live only in /tmp/wpa.conf on the device (written by the user, never in the repo or session). Open: MAC is MediaTek's EEPROM default (real one in IDME); TxPwrLimit_MT76x8.dat absent on Fire OS too (chip default limits); AFE preallocate_pages WARNING at boot (audio, pre-existing).
7b. Rootfs works (2026-12-02) [verified by user: boots Debian from system_b, Wi-Fi connected]: Debian 13 arm64 on system_b (user's choice; Fire OS stays on system_a for reference dumps). tools/build-rootfs.sh (mmdebstrap, privileged container) -> out/rootfs-system_b.simg (296 MB used of 1 GiB); device config in rootfs/overlay/ (networkd: usb0 192.168.7.2 + DHCP server, wlan0 DHCP; wpa_supplicant@wlan0 with an empty conf, add networks on the device; usb-gadget.service + adbd.service; UART root autologin; ssh host keys + machine-id generated on first boot). Kernel modules + Wi-Fi module/firmware now live in the rootfs (Image back to 21.5 MB). initramfs/init mounts system_b by PARTNAME and switch_roots; Enter on the UART within 2 s, or any failure, gives the old rescue shell + adb. system_b flash took 812 s through kaeru (sparse, 278 MB). Wi-Fi credentials are set on the device only. sudo added to the package list (user had installed it with apt). MACs from IDME [verified 2026-12-02, fresh boot, compared on-device without printing]: donut-wifi-mac.service (wifi.cfg MacOverride copy in /run + firmware_class.path, before the driver loads) and donut-bt-addr.service (btmgmt public-addr before bluetoothd; btmgmt needs a pipe on stdin, not /dev/null). adbd.service passes PROP_* through env(1) so adb is root (systemd drops dotted Environment= names). Root has a password set on the device; Debian's sshd keeps PermitRootLogin prohibit-password, so it is not usable over ssh.
7c. Persistent state on userdata works (2026-12-02) [verified: marker survives reboot, Wi-Fi reconnects from /data, journal keeps previous boots]: userdata formatted ext4 `freedonut_data` without orphan_file/metadata_csum_seed so Fire OS's 4.4 kernel can still mount it as its /data (stock fstab: ext4, encryptable, not forced). fstab mounts PARTLABEL=userdata at /data (nofail); donut-persist.service bind-mounts /etc/wpa_supplicant, /var/lib/bluetooth, /etc/ssh, /root and /var/log/journal from /data/freedonut/ (seeded from the rootfs on first boot, so Wi-Fi credentials survive rootfs reflashes). e2fsprogs added to the image. Not persisted yet: /etc/machine-id (new one per rootfs flash: DHCP may hand out a new address).
8. Userspace: rootfs on system_a/b, initramfs slot logic, MACs/cal from `/proc/device-tree/idme`, HA satellite (ESPHome-protocol / Linux Voice Assistant; confirm current OHF project), PipeWire WebRTC AEC with the AWB reference.
9. Vproc: check RT5738 vs rt5739 register compatibility before any cpufreq.

First-boot failure triage: (1) LK rejects/ignores the DTB (selection is by root compatible, verified; ours matches), (2) kernel load address alignment, (3) console on the wrong port (check pstore at `/sys/fs/pstore` on next boot), (4) decompressed Image too large (pack-boot.sh guards).

## Build

Renamed from NuEcho (2026-12-02). Docker names changed with it: volume `freedonut-linux` (was `nuecho-linux`), image `freedonut-build` (was `nuecho-build`), mount `/freedonut`. The old volume was not migrated (colima was hung): the first build re-fetches the pinned sources into the new volume (~15 min), or copy it first with `docker volume create freedonut-linux && docker run --rm -v nuecho-linux:/a -v freedonut-linux:/b ubuntu cp -a /a/. /b/`. Then remove the old volume and image. Early installs carry the ext4 label `nuecho_b`; fstab now mounts by PARTLABEL, so both work.

On macOS (or any docker host): `tools/build-kernel.sh` builds everything in an arm64 Ubuntu container (colima: `colima start --arch aarch64 --vm-type vz --mount-type virtiofs --cpu 8 --memory 8`) and writes `out/boot-donut.img`. Manual steps on a Linux host:

```sh
cd linux-7.3.7
ln -s /path/to/freedonut donut
cp donut/kernel/dts/mt8516-amazon-donut.dts arch/arm64/boot/dts/mediatek/
echo 'dtb-$(CONFIG_ARCH_MEDIATEK) += mt8516-amazon-donut.dtb' >> arch/arm64/boot/dts/mediatek/Makefile
cp /path/to/busybox-static-aarch64 donut/initramfs/busybox
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- defconfig
scripts/kconfig/merge_config.sh -m .config donut/kernel/donut.config
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j"$(nproc)" Image mediatek/mt8516-amazon-donut.dtb
donut/tools/pack-boot.sh arch/arm64/boot/Image arch/arm64/boot/dts/mediatek/mt8516-amazon-donut.dtb
```

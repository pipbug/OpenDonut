# NuEcho handoff (2026-11-30)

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
| userdata | persistent data + A/B state |
| swdl | TWRP, untouched |
| misc | BCB only (`boot-recovery` / `bootonce-bootloader`) |

Bring-up uses `fastboot boot` from RAM if kaeru allows it; Fire OS stays in boot_a until Linux is proven and the recovery path is tested.

## Next tasks, in order

1. With user: UART0 TX pad (GPIO63), `fastboot getvar all`, test `boot-recovery.sh` once.
2. Done: shell on ttyS0. Clock freeze and msdc2 `invalid index 176` fixed (kernel/patches/0001, 0002; candidates for upstream). MM power domain now off via SCPSYS (others were already off from LK; docs/hardware.md). Follow-ups: restore stock boot_b from backup; consider U-Boot chainload in boot_a to escape LK's inflate/size limits.
3. Enable eMMC HS200 (`mmc-hs200-1_8v`, max-frequency 200 MHz) once HS52 is stable.
4. Stage 2: i2c0 enabled; LED ring done (36 sysfs LEDs, docs/hardware.md); TSL2572 light sensor done (iio:device0; set 0.699 s / 120x from userspace, lux needs calibration); mic ADCs at 0x18/0x1a do not ACK yet (GPIO2 / MCLK?). TAS2770 on i2c2 probes and answers (rev 0x40); ALSA/ASoC built in. Image trimmed 22.0 -> 16.7 MB (other MediaTek SoCs' clk/pinctrl, other PMICs, NFS root, VT/fbdev, hibernation, THP, audit, KALLSYMS_ALL, HID); ~8 MB headroom under LK's 24 MiB cap. AFE: MediaTek AIoT BSP (mtk-v5.10) mt8167 driver vendored in kernel/sound/mt8167, ported to 7.3, probes (all FE/BE DAIs registered). Speaker playback works on mainline (2026-12-02) [verified, heard]: card "donut" (kernel/sound/mt8167/mt8516-donut.c), FE HDMI memif -> BE HDMIO (I2S_8CH pins, stock tdm-out-mode 1) -> TAS2770 ASI1. Needed: kernel/patches/0003 (mt8516 audio-divider gates) and ASI1 Sel = Left (set by the machine driver in fixup_controls; the amp's default "I2C offset" plays an empty slot). Test: `tinyplay /usr/share/tone-1k.wav -D 0 -d 0 -M` (tinyalsa 2.0 RW mode starts the stream with appl_ptr 0 on this kernel and xruns; use -M until a real player is in). TAS2770 INT_LTCH0 bit 2 (TDM clock error) latches on every stream stop; harmless. Mic capture (2026-12-02), NOT working yet:
  - ADC3101s ACK at i2c0 100 kHz (not 400). Machine driver has Mic FE (TDM_IN) + TDMIN-ADC BE (dummy codec); capture reads an idle line (0x00000100 every slot).
  - AFE TDM-in is slave-only. TDM_RX BCK/LRCK (101/102) never toggle; DI (103) static.
  - Configuring ADC 0x18 as clock master (page 0: 0x04=0 MCLK, NADC 0x12=0x81, MADC 0x13=0x82, AOSR 0x14=0x80, 0x1d=0x04, BCLK N 0x1e=0x84, 0x1b=0x3c, ADC power 0x51=0xc2) never powers the ADC channels (reg 0x24 flags = 0x44: bits 7/3 clear) with MCLK, BCLK-as-clock, stock-TWRP idle clocks (I2S1 MCK on pin 25 + I2S_8CH BCK/LRCK running), or pin 100 muxed to TDM_RX_MCK during capture. So no clock reaches the ADC's clock input, or an ADC supply (AVDD/DVDD) is off.
  - Stock 4.4 in TWRP cannot capture either (constant data); Fire OS HAL is MediaTek's generic V3 HAL (mixer_paths.xml is a template); file_contexts mention a tlv320adc5140 at bus 2 0x4c (other variant; nothing at bus-1 0x4c here).
  - Next: board-level checks with a multimeter (ADC supply voltages; continuity of ADC MCLK/BCLK/WCLK/DOUT to the TAS2770 I2S pins or test pads), or a Fire OS reference with a root shell. AWB echo reference after that. Remaining: patch tlv320adc3xxx for a shared reset GPIO (GPIOD_FLAGS_BIT_NONEXCLUSIVE) or make it optional.
5. Bluetooth: btmtksdio on mmc2 + `mediatek/mt7668pr2h.bin`.
6. Audio: port MT8516 AFE (start from BayLibre 2019 series and coral linux-mtk mt8167 AFE), machine driver for TAS2770 (I2S_8CH, 96 kHz S24_LE) + 2x ADC3101 (TDM_RX, 4 ch) + AWB loopback for echo reference. Internal codec/jack later.
7. Wi-Fi: decide between porting the vendor MT7668 driver (coral mt7668-wifi-mod) to 7.3 or another route. Biggest open item.
8. Userspace: rootfs on system_a/b, initramfs slot logic, MACs/cal from `/proc/device-tree/idme`, HA satellite (ESPHome-protocol / Linux Voice Assistant; confirm current OHF project), PipeWire WebRTC AEC with the AWB reference.
9. Vproc: check RT5738 vs rt5739 register compatibility before any cpufreq.

First-boot failure triage: (1) LK rejects/ignores the DTB (selection is by root compatible, verified; ours matches), (2) kernel load address alignment, (3) console on the wrong port (check pstore at `/sys/fs/pstore` on next boot), (4) decompressed Image too large (pack-boot.sh guards).

## Build

On macOS (or any docker host): `tools/build-kernel.sh` builds everything in an arm64 Ubuntu container (colima: `colima start --arch aarch64 --vm-type vz --mount-type virtiofs --cpu 8 --memory 8`) and writes `out/boot-donut.img`. Manual steps on a Linux host:

```sh
cd linux-7.3.7
ln -s /path/to/nuecho donut
cp donut/kernel/dts/mt8516-amazon-donut.dts arch/arm64/boot/dts/mediatek/
echo 'dtb-$(CONFIG_ARCH_MEDIATEK) += mt8516-amazon-donut.dtb' >> arch/arm64/boot/dts/mediatek/Makefile
cp /path/to/busybox-static-aarch64 donut/initramfs/busybox
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- defconfig
scripts/kconfig/merge_config.sh -m .config donut/kernel/donut.config
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j"$(nproc)" Image mediatek/mt8516-amazon-donut.dtb
donut/tools/pack-boot.sh arch/arm64/boot/Image arch/arm64/boot/dts/mediatek/mt8516-amazon-donut.dtb
```

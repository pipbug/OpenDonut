# donut boot chain

## Chain

BootROM -> preloader (mmcblk0boot0) -> TEE -> LK (lk_a) -> kaeru (expdb; unlock payload) -> kernel from boot_a / boot_b, or swdl as recovery.

- LK and TEE are stock bytes; kaeru lives in expdb [firebreak donut simulator].
- swdl holds TWRP; kaeru boots it as recovery; `fastboot flash recovery` writes swdl.
- Preloader USB (0e8d:2000) accepts a boot-mode handshake before LK runs (kamakiri kit's boot-fastboot.sh sends `FACTFACT`, boot-recovery.sh sends `FACTORYM`). Fastboot enumerates as 0bb4:0c01, product "Android", manufacturer "MediaTek".
  - 2026-11-30 [verified]: `FACTORYM` from macOS put the unit in kaeru fastboot (0bb4:0c01, `boot-reason: Factory`), not TWRP. LED ring showed a spinning rainbow. Whether `FACTORYM` ever reaches recovery on this unit is unconfirmed; `FACTFACT` not yet tested.
- Fastboot `getvar all` [verified]: `kaeru-version: 2.0.0`, `unlock_status: true`, `secure: yes`, `current-slot: a`, `slot-count: 2`, `max-download-size: 0x8000000` (128 MiB), lk_build 20230407, pl_build 20180802. Partition sizes: boot_a/b 16 MiB, system_a/b 1 GiB, swdl 32 MiB, misc 512 KiB, cache 32 MiB.
- Host notes [verified]: kit runs unmodified on macOS (Apple Silicon, system python3 3.9, pyusb 1.3.1, Homebrew libusb 1.0.30) with `sudo` (needed to detach the CDC driver). `sudo` keeps HOME, so user-site pyusb is found. Use `ioreg -p IOUSB` or `system_profiler SPUSBHostDataType`; `SPUSBDataType` is empty on current macOS.
- UART boot log [verified 2026-11-30, TM59 at 921600 8N1]: preloader, LK, kaeru and early kernel all print at 921600 from power-on (~400 bytes of 0x00/0x80 while rails ramp). Stock kernel output stops after `console [ttyMT0] enabled` (`printk.disable_uart=1`).
  - Preloader loads lk_a to 0x41E00000, tee1 to 0x43001000; kaeru (PL payload) then reloads from expdb, TEE ends up at 0x5FA00000. ATF enters the kernel at **EL2**, 64-bit.
  - kaeru late init reads volume keys and Uber, then a BCB (magic 0x42424100, ver 1) holding A/B slot state: slot A prio 15 / success 1, slot B prio 0. On-disk location of that BCB not yet identified.
  - LK copies the kernel blob to 0x45000000, decompresses it to 0x40080000, ramdisk to 0x44000000, DTB at 0x4E000000 (`dtb_size = 0x80000`). It does not log which appended DTB it picked. It sets `model=MT8167B`, reports `mblock[0]` 0x40000000 + 0x1F9C0000, `max_clk_freq=1300000000` from efuse.
  - LK's cmdline carries `earlycon=uart8250,mmio32,0x11005000`; mainline should give earlycon output from the first instruction with our kernel [inferred].
- `bootonce-bootloader` in the misc BCB command field (offset 0, 32 bytes) boots kaeru fastboot, and kaeru clears the field afterwards; slot BCB at 0x360 unchanged [verified 2026-12-01]. tools/donut-cycle.py uses this from the mainline shell (UART) for hands-free flashing. `boot-recovery` in the same field boots TWRP, and the field reads zero afterwards [verified 2026-12-01]. Writing the BCB from TWRP via adb did not stick (read back zero) [verified]; use Volume Down from TWRP. `adb reboot bootloader` does not work on donut.

## boot.img (stock boot_a, verified)

Header v0, pagesize 2048, base 0x40000000:

| Field | Offset | Absolute |
|---|---|---|
| kernel | 0x00080000 | 0x40080000 |
| ramdisk | 0x04000000 | 0x44000000 |
| second | 0x00f00000 | 0x40f00000 |
| tags (DTB) | 0x0e000000 | 0x4e000000 |

Stock cmdline: `bootopt=64S3,32N2,64N2 ...`. Keep `bootopt=64S3,32N2,64N2`: MTK LK uses it to enter the kernel in AArch64.

## Kernel blob format (verified byte-for-byte against stock)

```
0x000  u32 LE 0x58881688        MTK image magic
0x004  u32 LE size              gzip Image + all appended DTBs
0x008  "KERNEL", NUL-padded to 32 bytes
0x028  0xFF padding to 0x200
0x200  Image.gz, then DTB(s) back to back
```

Stock carries 5 appended DTBs (Proto, HVT, EVT, DVT, PVT); LK chose PVT. Selection key [verified, TWRP boot UART log 2026-11-30]: LK matches the root `compatible`, logging `Found exact match compatible=amzn,donut-pvt (primary=amzn,donut-pvt)`. The mainline DTS's first compatible is `amzn,donut-pvt`, so it should match the same way.

## LK behaviour seen booting TWRP from swdl [verified, UART log 2026-11-30]

- Volume Up at power-on: kaeru logs `Volume keys: up=1`, `Boot mode reason: Keys`, boots swdl; `lk boot mode = 2`.
- LK honours the boot.img header addresses: TWRP's header puts the ramdisk at 0x43478000 and tags at 0x48000000, and LK used both (`booting linux @ 0x40080000, ramdisk @ 0x43478000`, `dtb_addr = 0x48000000`).
- The MTK 0x58881688 kernel header is optional: TWRP's kernel has none (`KERNEL partition magic not match`, `no mkimg header in kernel image`) and boots. pack-boot.sh keeps it anyway to match stock.
- ATF hands over with `pc=0x40080000, r0=<dtb_addr>`, spsr 0x3c9 (EL2h, DAIF masked): standard arm64 boot protocol.
- TWRP is 4.4.22 with a 13.8 MB ramdisk; load boot.img 1.6 s, decompress 311 ms.

## LK fixups to the DTB (appended PVT vs live /proc/device-tree)

- `/model` overwritten with "MT8167B".
- `/memory` reg trimmed 0x20000000 -> 0x1F9C0000.
- `/chosen/bootargs` replaced; `atag,*` props added; no initrd props seen on stock boot.
- `/idme` node injected with all IDME values (`/proc/device-tree/idme/<key>/value`): use this for MACs and calibration.

## Cmdline LK builds

`console=tty0 console=ttyMT0,921600n1 earlycon=uart8250,mmio32,0x11005000 vmalloc=496M androidboot.* <boot.img cmdline> ... rootwait ro init=/init skip_initramfs root=/dev/dm-0 dm="..." printk.disable_uart=1 leds-is31fl3236.ledcalibparams=... androidboot.serialno=...`

- LK's `root=` comes after the boot.img cmdline and wins; hence the built-in initramfs.
- `skip_initramfs`, `dm=`, `printk.disable_uart` are Android/MTK-only; mainline ignores them.
- Our `console=ttyS0` is after LK's console= args, so it becomes /dev/console.

## Mainline first boot (2026-11-30) [verified]

Three fixes took 7.3.7 from silent to a shell:
1. **Image size**: LK inflates the kernel below its own code at 0x41E00000. A 28.85 MiB Image failed `inflate() error! return -5`; trimming defconfig (no ACPI/EFI/PCI/NUMA/KVM/Xen/SCSI/ATA/MTD/Ethernet/WLAN/extra USB hosts, no RELOCATABLE/KASLR) gave 20.6 MiB. pack-boot.sh caps at 24 MiB [inferred margin].
2. **Load address**: mainline has text_offset 0 and needs a 2 MiB-aligned base; at stock 0x40080000 a non-RELOCATABLE Image is silent after `el3_exit`. pack-boot.sh now uses kernel_offset 0x200000 (0x40200000); LK honours it (`booting linux @ 0x40200000`). Image flags allow placement anywhere, so no RAM is lost.
3. **Idle and clocks**: with mt8516.dtsi's PSCI cpuidle states, CPU0 went idle and never woke (RCU stall, watchdog reset loop); the board DTS deletes `cpu-idle-states` [cause inferred: no SPM/MCDI in mainline]. Then the board froze right after `clk: Disabling unused clocks` with no stall report and no watchdog reset. Cause [verified 2026-12-01]: `clk_summary` showed no consumer holding a prepare count on anything but UART0, so `clk_disable_unused` also unprepared **armpll** (CPU clock via `ifr_mux1_sel`; no cpufreq claims it) and **mainpll** (bus). kernel/patches/0002 marks both `PLL_AO`; boots without `clk_ignore_unused`, eMMC and SDIO unaffected.

LK still prepends its own cmdline (Android args show up as unknown parameters / init environment); harmless.

## Memory constraints

- BL31 reserved at 0x43000000 (0x30000). Decompressed Image (incl. BSS) from 0x40080000 must end below it: ~47 MiB. pack-boot.sh checks the arm64 header image_size.
- ram_console 0x44400000, pstore 0x44410000 (0xe0000), minirdump 0x444f0000. A ramdisk at 0x44000000 must stay < 4 MiB; TECHO5 reports larger initramfs at that address never boots and moved theirs to 0x43478000.
- 0x40080000 is not 2 MiB aligned and does not work for mainline (see above); kernel now loads at 0x40200000.

## A/B slot control

[verified 2026-11-30] Slot state lives in **misc at offset 0x360** (the AOSP `bootloader_message.slot_suffix` field): `00 41 42 42` (magic 0x42424100), version byte `01`, then one byte per slot (A then B; low nibble = priority, bit 7 = successful; stock A = `0x8f`, B = `0x00`). TWRP's `bcbtool [-f misc] dump|get|set|set_active` edits it; `set_active x` also zeroes the other slot.

**Do not switch slots to test kernels.** With slot B active, the *preloader* read the same BCB (`active_slot is 1`) and loaded **lk_b** (and the matching TEE path) instead of lk_a, while LK still booted **boot_a**. Slot switching changes the bootloader stage, not the kernel; a bad lk_b would sit below kaeru and take out the Volume Up → TWRP path. Restored with `bcbtool set_active a` (misc first 4 KiB byte-identical to before). kaeru fastboot has no `boot` (RAM) command (`[unknown command]*[boot]*`), so kernels are tested by flashing boot_a with the backup copy as rollback.

Earlier notes: misc offset 0x800 is zero (no `BCAB`), GPT attributes are zero. LK has "Boot Ctrl" strings (priority/tries/successful per slot) and writes GPT entries when setting a slot, but this unit has never switched slots, so LK defaults to `_a`. Current plan avoids LK slot control entirely (see HANDOFF.md).

## Clock driver patches (kernel/patches/, applied by tools/build-kernel.sh)

- 0001: `mtk_clk_simple_probe()` sized `clk_hw_onecell_data` by clock count. The mt8516 topckgen binding has IDs 0..176 but the driver registers 175 (no `EMI_DDRPHY_SEL`, `DDRPHYCFG_SEL`), so `CLK_TOP_MSDC2_INFRA` (176) was out of range: `of_clk_hw_onecell_get: invalid index 176` on msdc2. Now sized by highest ID + 1 [verified: message gone, mmc1 SDR104].
- 0002: armpll/mainpll `PLL_AO` (see above) [verified].
- `mtk-msdc ... msdc_track_cmd_data: cmd=52/8/5/55 ... error=0x2` at probe is the SD/SDIO identification sequence timing out on the eMMC and SDIO hosts; present since the first boot, harmless.

## Switching between mainline and Fire OS [verified 2026-12-02]

Only boot_a is bootable without touching slot state (kaeru has no partition selection; a slot switch moves the preloader to lk_b and LK still boots boot_a). So both OSes share boot_a and tools/donut-cycle.py swaps it:
- `tools/donut-cycle.py fireos` with `OPENDONUT_STOCK_BOOT=<backup boot_a.img>`: to fastboot (UART BCB), flash stock boot_a, wait for adb.
- `tools/donut-cycle.py mainline`: from Fire OS, adb root writes `bootonce-bootloader` into misc (our static busybox dd; toybox dd did not stick), reboot to fastboot, flash out/boot-donut.img.
- Fire OS on this unit has the boot-root zip: default.prop ro.secure=0, ro.debuggable=1, ro.adb.secure=0, persist.sys.usb.config=adb, so adbd runs as root with no auth.
- Fire OS is unprovisioned (userdata wiped, wpa_supplicant.conf has no networks). Keep it that way: a regular OTA can rewrite LK/preloader and kill the unlock (XDA guide: only flash stock updates through TWRP).

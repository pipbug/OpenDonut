# OpenDonut

Mainline Linux + HA voice satellite for the Echo Dot 3rd gen (donut, MT8516). Start with README.md; hardware facts in docs/hardware.md and docs/boot-chain.md, software design in docs/system.md and docs/audio.md; upstream candidates tracked in docs/upstream.md (add new kernel fixes there). Record new findings in the matching doc as current state (no dated logs, no personal references).

## Hard rules

- Never write to: mmcblk0boot0 (preloader), mmcblk0boot1 (IDME), lk_a, lk_b, tee1, tee2, expdb (kaeru), kb, dkb, persist, or the GPT. Writable: boot_a, boot_b, system_a, system_b, userdata, cache, misc (BCB bytes only). swdl is TWRP; leave it unless the user asks.
- Do not commit device dumps, IDME values (MACs, serial, `mac_sec`, RF cal), or anything from a live /proc/device-tree. The stock DTS files in reference/ are Amazon's factory trees and contain no per-unit data; keep it that way.
- The kamakiri-donut kit is all-rights-reserved: never commit, wrap, port or script it. Its bootrom/unbrick procedure lives in its XDA thread; do not derive steps from its code. Using its boot-fastboot.sh / boot-recovery.sh as-is is fine.
- Tag hardware claims in docs as verified, stock-dt, techo5, mainline, or inferred.

## Conventions

- Kernel target: v7.3.7. DTS must build with `cpp -nostdinc -undef -D__DTS__ -x assembler-with-cpp -I include -I arch/arm64/boot/dts/mediatek` + `dtc` with no warnings.
- New peripherals land `status = "disabled"` until probed on hardware.
- Boot images only via tools/pack-boot.sh (MTK header, v0 header, stock ramdisk/tags offsets, kernel at 2 MiB-aligned 0x40200000, `bootopt=64S3,32N2,64N2`).
- kaeru has no `fastboot boot`: test kernels by flashing boot_a (rollback: stock boot_a from the backup via kaeru fastboot). Never switch slots to test (preloader then loads lk_b).
- `tools/donut-cycle.py flash` does the test cycle hands-free from a running mainline shell (misc BCB `bootonce-bootloader` -> fastboot -> flash boot_a -> boot log). A kernel that never reaches /init still needs Volume Down at power-on.

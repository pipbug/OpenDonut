# FreeDonut

Mainline Linux on the Amazon Echo Dot 3rd gen (2018, D9N29T, "donut", MediaTek MT8516), aimed at a local Home Assistant voice satellite. No Fire OS, no Amazon kernel.

Status: pre-boot. Board DTS, kernel config and boot image tooling are written; no mainline boot yet. See HANDOFF.md.

| Path | Contents |
|---|---|
| kernel/dts/ | mt8516-amazon-donut.dts (stage 1) |
| kernel/donut.config | config fragment over arm64 defconfig |
| initramfs/ | minimal busybox initramfs (built into the kernel) |
| tools/pack-boot.sh | Image + DTB -> LK-compatible boot.img |
| tools/backup.sh | full eMMC backup over adb from TWRP, hash-verified |
| tools/gpt-slots.py | dump GPT entry attributes from a raw image |
| docs/ | hardware map, boot chain |
| reference/stock-dts/ | Amazon's factory DTBs (Proto..PVT), decompiled |

Requires an unlocked unit (kamakiri-donut, see its XDA thread). Unlock credit: R0rt1z2, xyzz, chaosmaster, bengris32. Hardware notes cross-checked with HuskerMinion's TECHO5 and bboe's firebreak.

#!/usr/bin/env bash
# Pack a mainline arm64 Image + DTB into a donut (Echo Dot 3) LK-compatible boot.img.
# Usage: ./pack-boot.sh <Image> <dtb> [out.img]
set -euo pipefail

IMAGE=${1:?Image}
DTB=${2:?dtb}
OUT=${3:-boot-donut.img}
# clk_ignore_unused / pd_ignore_unused: bring-up only. Without them the board froze right after
# "clk: Disabling unused clocks" (no RCU stall report, no watchdog reset) [verified].
CMDLINE="bootopt=64S3,32N2,64N2 earlycon=uart8250,mmio32,0x11005000 console=ttyS0,921600n8 loglevel=8 ignore_loglevel clk_ignore_unused pd_ignore_unused"
# LK decompresses to the header kernel address. Mainline arm64 has text_offset 0 and must
# start on a 2 MiB boundary (Documentation/arch/arm64/booting.rst): stock's 0x40080000
# only suited 4.4's text_offset 0x80000, and a non-RELOCATABLE mainline Image there is
# silent after el3_exit [verified]. BL31 reserved at 0x43000000.
KADDR=0x40200000
LIMIT=$(( 0x43000000 - KADDR ))

command -v mkbootimg >/dev/null || { echo "need mkbootimg (apt install mkbootimg)"; exit 1; }
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT

# arm64 Image header: image_size (incl. BSS) at offset 16, LE u64
isz=$(python3 -c 'import struct,sys;print(struct.unpack_from("<Q",open(sys.argv[1],"rb").read(64),16)[0])' "$IMAGE")
tofs=$(python3 -c 'import struct,sys;print(struct.unpack_from("<Q",open(sys.argv[1],"rb").read(64),8)[0])' "$IMAGE")
(( (KADDR + tofs) % 0x200000 == 0 )) || { echo "load $KADDR + text_offset $tofs is not 2 MiB aligned"; exit 1; }
echo "Image effective size: $isz bytes (limit $LIMIT)"
(( isz < LIMIT )) || { echo "Image overlaps BL31 at 0x43000000; trim config"; exit 1; }

# LK inflates into KADDR while itself running at 0x41E00000: a 28.85 MiB Image
# failed with inflate() -5 at 0x40080000 [verified]; from 0x40200000 the hard
# ceiling is 0x1C00000 (28 MiB), and LK's heap/stack sit below it, so cap at 24 MiB [inferred].
fsz=$(stat -c %s "$IMAGE")
INFLATE_MAX=$(( 24 << 20 ))
echo "Image file size: $fsz bytes (LK inflate cap $INFLATE_MAX)"
(( fsz < INFLATE_MAX )) || { echo "Image too big for LK's inflate buffer; trim config"; exit 1; }

gzip -9nc "$IMAGE" > "$tmp/Image.gz"

# MTK LK header: magic, payload size (gzip + DTBs), "KERNEL", 0xFF pad to 512
python3 - "$tmp/Image.gz" "$DTB" "$tmp/kernel-mtk" <<'EOF'
import struct, sys
p = open(sys.argv[1], 'rb').read() + open(sys.argv[2], 'rb').read()
h = (struct.pack('<II', 0x58881688, len(p)) + b'KERNEL'.ljust(32, b'\0')).ljust(512, b'\xff')
open(sys.argv[3], 'wb').write(h + p)
EOF

# initramfs is built into the kernel; give LK a valid empty cpio anyway
( cd "$tmp" && mkdir e && cd e && find . | cpio -o -H newc 2>/dev/null | gzip -9n > ../ramdisk.gz )

# Ramdisk at 0x44000000 must stay below ram_console at 0x44400000
mkbootimg --header_version 0 --pagesize 2048 \
  --base 0x40000000 --kernel_offset $(( KADDR - 0x40000000 )) --ramdisk_offset 0x04000000 \
  --second_offset 0x00f00000 --tags_offset 0x0e000000 \
  --os_version 7.1.2 --os_patch_level 2024-01 \
  --kernel "$tmp/kernel-mtk" --ramdisk "$tmp/ramdisk.gz" \
  --cmdline "$CMDLINE" -o "$OUT"

echo "wrote $OUT ($(stat -c %s "$OUT") bytes)"
echo "flash: fastboot flash boot_a $OUT (kaeru has no fastboot boot; hold Volume Down at power-on)"

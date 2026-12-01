#!/usr/bin/env bash
# Pack a mainline arm64 Image + DTB into a donut (Echo Dot 3) LK-compatible boot.img.
# Usage: ./pack-boot.sh <Image> <dtb> [out.img]
set -euo pipefail

IMAGE=${1:?Image}
DTB=${2:?dtb}
OUT=${3:-boot-donut.img}
CMDLINE="bootopt=64S3,32N2,64N2 earlycon=uart8250,mmio32,0x11005000 console=ttyS0,921600n8 loglevel=8 ignore_loglevel"
# LK decompresses to 0x40080000; BL31 reserved at 0x43000000
LIMIT=$(( 0x43000000 - 0x40080000 ))

command -v mkbootimg >/dev/null || { echo "need mkbootimg (apt install mkbootimg)"; exit 1; }
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT

# arm64 Image header: image_size (incl. BSS) at offset 16, LE u64
isz=$(python3 -c 'import struct,sys;print(struct.unpack_from("<Q",open(sys.argv[1],"rb").read(64),16)[0])' "$IMAGE")
echo "Image effective size: $isz bytes (limit $LIMIT)"
(( isz < LIMIT )) || { echo "Image overlaps BL31 at 0x43000000; trim config"; exit 1; }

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
  --base 0x40000000 --kernel_offset 0x00080000 --ramdisk_offset 0x04000000 \
  --second_offset 0x00f00000 --tags_offset 0x0e000000 \
  --os_version 7.1.2 --os_patch_level 2024-01 \
  --kernel "$tmp/kernel-mtk" --ramdisk "$tmp/ramdisk.gz" \
  --cmdline "$CMDLINE" -o "$OUT"

echo "wrote $OUT ($(stat -c %s "$OUT") bytes)"
echo "test from RAM first: fastboot boot $OUT (enter fastboot via the kit's boot-fastboot.sh)"

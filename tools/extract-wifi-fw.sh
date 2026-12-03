#!/usr/bin/env bash
# Copy the MT7668 Wi-Fi firmware out of this unit's own Fire OS system image
# (read-only, via debugfs in the build container) into initramfs/firmware/.
# These Amazon/MediaTek files carry no redistribution licence: they stay
# gitignored and only ever come from your own backup.
#
#   tools/extract-wifi-fw.sh /path/to/stock-backup/system_a.img
set -euo pipefail
img=${1:?usage: $0 /path/to/system_a.img}
REPO=$(cd "$(dirname "$0")/.." && pwd)
dir=$(cd "$(dirname "$img")" && pwd); base=$(basename "$img")
mkdir -p "$REPO/initramfs/firmware"
docker run --rm -v "$dir":/bk:ro -v "$REPO/initramfs/firmware":/fw freedonut-build bash -c "
    command -v debugfs >/dev/null || { apt-get update -qq >/dev/null; apt-get install -y -qq e2fsprogs >/dev/null; }
    for f in WIFI_RAM_CODE_MT7668.bin WIFI_RAM_CODE2_SDIO_MT7668.bin mt7668_patch_e2_hdr.bin \
             EEPROM_MT7668.bin wifi.cfg; do
        debugfs -R \"dump /vendor/firmware/\$f /fw/\$f\" /bk/$base 2>/dev/null
        [[ -s /fw/\$f ]] || { echo \"missing \$f in $base\"; exit 1; }
    done
    ls -l /fw"

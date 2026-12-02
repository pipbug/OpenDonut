#!/usr/bin/env bash
# Build the donut mainline kernel + boot image.
#
# On the Mac (or any docker host): tools/build-kernel.sh [make targets...]
#   - builds the nuecho-build image if missing
#   - kernel tree lives on the docker volume "nuecho-linux" (case-sensitive)
#   - repo is bind-mounted at /nuecho; artifacts land in out/
# Inside the container it re-execs itself with --inside.
set -euo pipefail

KVER=7.3.7
REPO=$(cd "$(dirname "$0")/.." && pwd)

if [[ "${1:-}" != "--inside" ]]; then
    docker image inspect nuecho-build >/dev/null 2>&1 || docker build -t nuecho-build "$REPO/tools"
    exec docker run --rm -t \
        -v nuecho-linux:/build \
        -v "$REPO":/nuecho \
        nuecho-build /nuecho/tools/build-kernel.sh --inside "$@"
fi
shift

SRC=/build/linux-$KVER
OUT=/nuecho/out
J=$(nproc)

# --- source: fetch + verify against kernel.org's sha256sums once ---
if [[ ! -d $SRC ]]; then
    cd /build
    base=https://cdn.kernel.org/pub/linux/kernel/v${KVER%%.*}.x
    wget -q "$base/linux-$KVER.tar.xz" "$base/sha256sums.asc"
    grep " linux-$KVER.tar.xz\$" sha256sums.asc | sha256sum -c -
    tar xf "linux-$KVER.tar.xz" && rm "linux-$KVER.tar.xz" sha256sums.asc
fi
cd "$SRC"

# --- wire the repo in (idempotent) ---
ln -sfn /nuecho donut
cp donut/kernel/dts/mt8516-amazon-donut.dts arch/arm64/boot/dts/mediatek/
mk=arch/arm64/boot/dts/mediatek/Makefile
grep -q mt8516-amazon-donut.dtb $mk || echo 'dtb-$(CONFIG_ARCH_MEDIATEK) += mt8516-amazon-donut.dtb' >> $mk
cp /bin/busybox donut/initramfs/busybox   # busybox-static (aarch64), gitignored

# --- out-of-tree sources: MT8167/MT8516 AFE (kernel/sound/mt8167) ---
mkdir -p sound/soc/mediatek/mt8167
rsync -a --delete donut/kernel/sound/mt8167/ sound/soc/mediatek/mt8167/
grep -q 'mt8167/Kconfig' sound/soc/mediatek/Kconfig ||
    sed -i '/^config SND_SOC_MT8173$/i source "sound/soc/mediatek/mt8167/Kconfig"\n' sound/soc/mediatek/Kconfig
grep -q 'CONFIG_SND_SOC_MT8167' sound/soc/mediatek/Makefile ||
    echo 'obj-$(CONFIG_SND_SOC_MT8167) += mt8167/' >> sound/soc/mediatek/Makefile

# --- kernel patches (idempotent: skip any that already reverse-apply cleanly) ---
for p in donut/kernel/patches/*.patch; do
    [[ -e $p ]] || continue
    if patch -p1 -R --dry-run -s -f < "$p" >/dev/null 2>&1; then
        echo "patch: $(basename "$p") already applied"
    else
        patch -p1 -N -s < "$p" && echo "patch: applied $(basename "$p")"
    fi
done

# --- config: defconfig + fragment, then check the fragment survived ---
if [[ ! -f .config || donut/kernel/donut.config -nt .config ]]; then
    make defconfig >/dev/null
    scripts/kconfig/merge_config.sh -m .config donut/kernel/donut.config >/dev/null
    make olddefconfig >/dev/null
    bad=0
    while IFS= read -r l; do
        [[ $l =~ ^(CONFIG_[A-Z0-9_]+)=(.*)$ ]] && { grep -qx "$l" .config || { echo "config: $l not applied"; bad=1; }; }
        [[ $l =~ ^#\ (CONFIG_[A-Z0-9_]+)\ is\ not\ set$ ]] && { grep -q "^${BASH_REMATCH[1]}=" .config && { echo "config: ${BASH_REMATCH[1]} still set"; bad=1; }; }
    done < donut/kernel/donut.config
    (( bad == 0 )) || echo "WARNING: fragment not fully applied (dependencies?)"
fi

# --- build ---
make -j"$J" ${*:-Image modules mediatek/mt8516-amazon-donut.dtb}

# --- pack ---
mkdir -p "$OUT"
cp arch/arm64/boot/Image arch/arm64/boot/dts/mediatek/mt8516-amazon-donut.dtb "$OUT/"
dtc -I dtb -O dts -q "$OUT/mt8516-amazon-donut.dtb" >/dev/null
cd "$OUT" && /nuecho/tools/pack-boot.sh Image mt8516-amazon-donut.dtb boot-donut.img
echo "kernel $(cat "$SRC/include/config/kernel.release")"

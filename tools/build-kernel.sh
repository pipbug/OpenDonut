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

# --- tinyalsa (static) + test tone for the initramfs; outputs gitignored ---
TA=2.0.0; TA_SHA=573ae0b2d3480851c1d2a12503ead2beea27f92d44ed47b74b553ba947994ef1
# tools/patches/tinyalsa-*.patch: pcm_state() must not push a stale appl_ptr
# through the SYNC_PTR fallback (arm64 has no status/control mmap); unpatched,
# RW-mode capture re-reads old ring data and RW playback xruns at once.
TA_PATCHES=(donut/tools/patches/tinyalsa-$TA-*.patch)
ta_stale=0
for p in "${TA_PATCHES[@]}"; do [[ $p -nt donut/initramfs/tinyplay ]] && ta_stale=1; done
if [[ ! -x donut/initramfs/tinyplay || $ta_stale == 1 ]]; then
    ( cd /build && { [[ -d tinyalsa-$TA ]] || {
        wget -q -O tinyalsa.tgz "https://github.com/tinyalsa/tinyalsa/archive/refs/tags/v$TA.tar.gz"
        echo "$TA_SHA  tinyalsa.tgz" | sha256sum -c - && tar xzf tinyalsa.tgz && rm tinyalsa.tgz; }; }
      cd tinyalsa-$TA
      for p in "${TA_PATCHES[@]}"; do
          patch -p1 -R --dry-run -s -f < "/build/linux-$KVER/$p" >/dev/null 2>&1 ||
              patch -p1 -N -s < "/build/linux-$KVER/$p"
      done
      lib="src/pcm.c src/pcm_hw.c src/pcm_plugin.c src/mixer.c src/mixer_hw.c src/mixer_plugin.c src/snd_card_plugin.c src/limits.c"
      for u in tinyplay tinycap tinymix tinypcminfo; do
          gcc -O2 -s -static -Iinclude -o "/nuecho/initramfs/$u" "utils/$u.c" $lib -ldl 2>/dev/null ||
              gcc -O2 -s -static -Iinclude -o "/nuecho/initramfs/$u" "utils/$u.c" $lib -ldl
      done )
fi
# 2 s, 1 kHz sine at -20 dBFS, 48 kHz S16 stereo
[[ -f donut/initramfs/tone-1k.wav ]] || python3 - donut/initramfs/tone-1k.wav <<'EOF'
import math, struct, sys, wave
w = wave.open(sys.argv[1], 'wb'); w.setnchannels(2); w.setsampwidth(2); w.setframerate(48000)
a = int(32767 * 10 ** (-20 / 20))
w.writeframes(b''.join(struct.pack('<hh', v, v) for v in
    (int(a * math.sin(2 * math.pi * 1000 * n / 48000)) for n in range(2 * 48000))))
EOF

# --- adbd (static) for the USB gadget: AOSP 5.1.1 adbd as Debian/Ubuntu ship it ---
# Ubuntu 18.04's android-tools source (android-tools-adbd binary); hashes from the
# signed .dsc. Debian's makefile, their patch series, plus tools/patches/android-tools-*.
AT=5.1.1.r38; AT_DEB=1.1
AT_ORIG_SHA=fbd859d0457a414dc82244745fa110a5d4cf998a4a8c95f835477a89fca61ccc
AT_DEB_SHA=ac45a1ed9003bf23a2fddde7b48efdb46fca910c1228f3f3c265de25b9305aa7
AT_PATCHES=(donut/tools/patches/android-tools-*.patch)
at_stale=0
for p in "${AT_PATCHES[@]}"; do [[ $p -nt donut/initramfs/adbd ]] && at_stale=1; done
if [[ ! -x donut/initramfs/adbd || $at_stale == 1 ]]; then
    ( cd /build
      pool=http://archive.ubuntu.com/ubuntu/pool/universe/a/android-tools
      if [[ ! -d android-tools-$AT ]]; then
          wget -q "$pool/android-tools_$AT.orig.tar.xz" "$pool/android-tools_$AT-$AT_DEB.debian.tar.xz"
          printf '%s  %s\n%s  %s\n' "$AT_ORIG_SHA" "android-tools_$AT.orig.tar.xz" \
              "$AT_DEB_SHA" "android-tools_$AT-$AT_DEB.debian.tar.xz" | sha256sum -c -
          mkdir android-tools-$AT
          tar xf "android-tools_$AT.orig.tar.xz" -C android-tools-$AT --strip-components=1
          tar xf "android-tools_$AT-$AT_DEB.debian.tar.xz" -C android-tools-$AT
          rm android-tools_$AT*.tar.xz
          ( cd android-tools-$AT
            grep -v '^#' debian/patches/series | while read -r p; do
                [[ -n $p ]] && patch -p1 -s < "debian/patches/$p"; done )
      fi
      cd android-tools-$AT
      for p in "${AT_PATCHES[@]}"; do
          patch -p1 -R --dry-run -s -f < "/build/linux-$KVER/$p" >/dev/null 2>&1 ||
              patch -p1 -N -s < "/build/linux-$KVER/$p"
      done
      # clean objects: Debian's makefile has no header dependencies (adb.h patches)
      rm -rf b && mkdir b && cd b
      # property_get() reads PROP_<key> from the environment (Debian build)
      make -s -f ../debian/makefiles/adbd.mk SRCDIR="$PWD/.." android_arch=linux-arm CC=gcc \
          LDFLAGS=-static LIBS="liblog.a libfs_mgr.a libcutils.a libselinux.a libext4_utils.a \
          -lbsd -lpcre -lresolv -lcrypto -lcap -ldl -lpthread" 2>&1 | grep -vE "warning|note:|^ |In function|In file" || true
      strip -o /nuecho/initramfs/adbd adbd )
fi

# --- Bluetooth: MT7668 firmware (linux-firmware, Redistributable per LICENCE.mediatek)
#     and the hciprobe bring-up tool; both gitignored outputs ---
LF_TAG=20240909
BT_FW=donut/initramfs/firmware/mediatek/mt7668pr2h.bin
BT_FW_SHA=465ed634c61b46b34bb21240736f33d3d347fefec7cbfbd1cb6e63334aec4cc9
if ! echo "$BT_FW_SHA  $BT_FW" | sha256sum -c - >/dev/null 2>&1; then
    mkdir -p "$(dirname "$BT_FW")"
    wget -q -O "$BT_FW" \
        "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/mediatek/mt7668pr2h.bin?h=$LF_TAG"
    echo "$BT_FW_SHA  $BT_FW" | sha256sum -c -
fi
[[ donut/initramfs/hciprobe -nt donut/tools/hciprobe.c ]] ||
    gcc -O2 -s -static -Wall -o donut/initramfs/hciprobe donut/tools/hciprobe.c

# --- Wi-Fi: MediaTek MT7668 vendor driver (GPLv2/BSD), coral mt7668-wifi-mod at a
#     pinned commit + tools/patches/mt7668-wifi-mod-*.patch; module goes into the
#     initramfs (gitignored). Firmware comes from the unit's own Fire OS backup:
#     tools/extract-wifi-fw.sh (not redistributable, never committed). ---
WIFI_SRC=/build/mt7668-wifi-mod
WIFI_REV=50e077977859e95b8f8250d1b59b17ebd7ec08a3
if [[ ! -d $WIFI_SRC/.git ]]; then
    git clone -q https://coral.googlesource.com/mt7668-wifi-mod "$WIFI_SRC"
fi
( cd "$WIFI_SRC"
  git checkout -q -f "$WIFI_REV" && git clean -qfdx
  for p in /build/linux-$KVER/donut/tools/patches/mt7668-wifi-mod-*.patch; do
      git apply "$p"
  done )
WIFI_KO=donut/initramfs/wlan_mt6632_sdio.ko
# second initramfs list (CONFIG_INITRAMFS_SOURCE): only what exists, so the first
# Image link works before the module is built
gen_wifi_list() {
    { echo "dir /lib/modules 0755 0 0"
      [[ -f $WIFI_KO ]] && echo "file /lib/modules/wlan_mt6632_sdio.ko $WIFI_KO 0644 0 0"
      for f in donut/initramfs/firmware/*; do
          [[ -f $f ]] && echo "file /lib/firmware/$(basename "$f") $f 0644 0 0"
      done; } > donut/initramfs/wifi.list
}
gen_wifi_list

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

# --- Wi-Fi module (needs the built tree: Module.symvers, CFG80211=y) ---
make -j"$J" M="$WIFI_SRC" CONFIG_MTK_COMBO_WIFI_HIF=sdio CONFIG_MTK_WIFI_ONLY=m modules \
    2>&1 | grep -E "error|undefined|WARNING: modpost" || true
strip --strip-debug -o "$WIFI_KO" "$WIFI_SRC/wlan_mt6632_sdio.ko"
[[ -f donut/initramfs/firmware/WIFI_RAM_CODE_MT7668.bin ]] ||
    echo "WARNING: no Wi-Fi firmware in initramfs/firmware: run tools/extract-wifi-fw.sh on the host"
# the module joined the initramfs after the Image was linked: relink with it
gen_wifi_list
make -j"$J" Image

# --- pack ---
mkdir -p "$OUT"
cp arch/arm64/boot/Image arch/arm64/boot/dts/mediatek/mt8516-amazon-donut.dtb "$OUT/"
dtc -I dtb -O dts -q "$OUT/mt8516-amazon-donut.dtb" >/dev/null
cd "$OUT" && /nuecho/tools/pack-boot.sh Image mt8516-amazon-donut.dtb boot-donut.img
echo "kernel $(cat "$SRC/include/config/kernel.release")"

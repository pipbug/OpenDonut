#!/usr/bin/env bash
# Build the OpenDonut Debian 13 (trixie, arm64) rootfs for system_b.
#
# On the Mac (or any docker host), after tools/build-kernel.sh:
#   tools/build-rootfs.sh            -> out/rootfs-system_b.simg (sparse ext4, 1 GiB)
#                                       out/rootfs.img.gz (the same, raw + gzip)
#   fresh install:  fastboot flash system_b out/rootfs-system_b.simg
#   update (A/B):   the running system writes the other slot and boots it on
#                   trial: gzip -dc rootfs.img.gz | donut-slot install -
#
# - packages from deb.debian.org via mmdebstrap (InRelease checked against
#   debian-archive-keyring); minbase + what the voice satellite stack needs
# - device config from rootfs/overlay/ (in the repo, no secrets)
# - kernel modules (make modules_install) + the MT7668 Wi-Fi module built by
#   tools/build-kernel.sh, depmod'ed for 7.3.7
# - firmware: Wi-Fi from tools/extract-wifi-fw.sh (this unit's own backup, not
#   redistributable), BT from linux-firmware (fetched by build-kernel.sh)
# - static adbd + usb-gadget from the initramfs build, as systemd services
# Wi-Fi credentials are never part of the image: add them on the device.
# Needs a privileged container (mmdebstrap mounts /proc etc. in the chroot).
set -euo pipefail

KVER=7.3.7
SUITE=trixie
REPO=$(cd "$(dirname "$0")/.." && pwd)

if [[ "${1:-}" != "--inside" ]]; then
    docker image inspect opendonut-build >/dev/null 2>&1 || docker build -t opendonut-build "$REPO/tools"
    exec docker run --rm -t --privileged \
        -v "${OPENDONUT_VOLUME:-opendonut-linux}":/build \
        -v "$REPO":/opendonut \
        opendonut-build /opendonut/tools/build-rootfs.sh --inside
fi

SRC=/build/linux-$KVER
OUT=/opendonut/out
ROOT=/build/rootfs-$SUITE
IMG=/build/rootfs-system_b.img
SIZE=1073741824                     # system_b is exactly 1 GiB

for f in "$OUT/wlan_mt6632_sdio.ko" "$OUT/libmpv-bundle.tar.gz" "$OUT/donut-aec" "$OUT/opendonut-speaker.so" \
         /opendonut/initramfs/adbd \
         /opendonut/initramfs/firmware/WIFI_RAM_CODE_MT7668.bin \
         /opendonut/initramfs/firmware/mediatek/mt7668pr2h.bin; do
    [[ -f $f ]] || { echo "missing $f (run tools/build-kernel.sh / tools/extract-wifi-fw.sh / tools/build-libmpv.sh / tools/build-aec.sh / tools/build-speaker.sh)"; exit 1; }
done

PKGS=(
    systemd-sysv udev dbus kmod systemd-resolved systemd-timesyncd
    iproute2 iputils-ping iw wpasupplicant
    bluez alsa-utils
    procps less vim-tiny ca-certificates openssh-server sudo e2fsprogs
    # compressed swap in RAM (etc/systemd/zram-generator.conf; zram built into the kernel)
    systemd-zram-generator
    # voice satellite: PipeWire (audio server for LVA), runtime of the audio-only
    # libmpv bundle (tools/build-libmpv.sh), Python venv + git for the first-boot
    # LVA install on /data (donut-lva-setup)
    pipewire pipewire-bin wireplumber pipewire-pulse pipewire-alsa pulseaudio-utils
    libwebrtc-audio-processing-1-3 libass9 libplacebo349 python3-venv git
)

rm -rf "$ROOT"
mmdebstrap --mode=root --variant=minbase --aptopt='APT::Install-Recommends "false"' \
    --dpkgopt=/opendonut/rootfs/overlay/etc/dpkg/dpkg.cfg.d/01-opendonut-nodoc \
    --include="$(IFS=,; echo "${PKGS[*]}")" \
    --customize-hook='echo "root filesystem: $1"' \
    "$SUITE" "$ROOT" http://deb.debian.org/debian

# --- device config (no secrets in the repo) ---
cp -a /opendonut/rootfs/overlay/. "$ROOT"/
install -m 0755 /opendonut/initramfs/usb-gadget "$ROOT/usr/local/sbin/usb-gadget"
install -m 0755 /opendonut/initramfs/adbd "$ROOT/usr/local/sbin/adbd"
chmod 0600 "$ROOT/etc/wpa_supplicant/wpa_supplicant-wlan0.conf"

# --- kernel modules + Wi-Fi module ---
make -C "$SRC" -s INSTALL_MOD_PATH="$ROOT/usr" INSTALL_MOD_STRIP=1 modules_install
install -D -m 0644 "$OUT/wlan_mt6632_sdio.ko" "$ROOT/usr/lib/modules/$KVER/extra/wlan_mt6632_sdio.ko"
depmod -b "$ROOT/usr" "$KVER"

# --- firmware ---
install -d "$ROOT/usr/lib/firmware/mediatek"
for f in /opendonut/initramfs/firmware/*; do
    [[ -f $f ]] && install -m 0644 "$f" "$ROOT/usr/lib/firmware/"
done
install -m 0644 /opendonut/initramfs/firmware/mediatek/mt7668pr2h.bin "$ROOT/usr/lib/firmware/mediatek/"

# --- voice satellite: lva user (fixed ids, so files on /data keep their owner
#     across reflashes), lingering for its PipeWire session, libmpv bundle ---
chroot "$ROOT" groupadd --system --gid 988 lva
chroot "$ROOT" useradd --system --uid 988 --gid 988 --no-create-home \
    --home-dir /data/opendonut/lva --shell /usr/sbin/nologin --groups audio,pipewire lva
install -d "$ROOT/var/lib/systemd/linger"
: > "$ROOT/var/lib/systemd/linger/lva"
install -D -m 0644 "$OUT/libmpv-bundle.tar.gz" "$ROOT/usr/local/share/opendonut/libmpv-bundle.tar.gz"
# echo canceller (aec/donut-aec.cc, tools/build-aec.sh): links libasound2 + libwebrtc-audio-processing-1-3
install -D -m 0755 "$OUT/donut-aec" "$ROOT/usr/local/bin/donut-aec"
# speaker chain (speaker/, tools/build-speaker.sh), loaded by PipeWire's filter-chain
# (70-opendonut-speaker.conf); its EQ comes from your own Fire OS backup
# (tools/extract-speaker-eq.sh), and without it the chain runs without EQ
install -D -m 0644 "$OUT/opendonut-speaker.so" "$ROOT/usr/local/lib/opendonut/opendonut-speaker.so"
# OpenDonut's own sound effects (sounds/, the defaults; /data/opendonut/sounds overrides them)
install -D -m 0644 -t "$ROOT/usr/local/share/opendonut/sounds" /opendonut/sounds/*
if ls "$OUT"/speaker-eq/EQ_*.cfg >/dev/null 2>&1; then
    install -D -m 0644 -t "$ROOT/usr/local/share/opendonut/speaker" "$OUT"/speaker-eq/EQ_*.cfg
else
    echo "note: no out/speaker-eq (tools/extract-speaker-eq.sh): the speaker chain will run without EQ"
fi

# --- services ---
chroot "$ROOT" systemctl enable systemd-networkd systemd-resolved systemd-timesyncd \
    usb-gadget.service adbd.service wpa_supplicant@wlan0.service serial-getty@ttyS0.service \
    donut-wifi-mac.service donut-bt-addr.service donut-persist.service \
    donut-lva-setup.service linux-voice-assistant.service donut-buttons.service \
    donut-wifi-watchdog.service donut-usb-watchdog.service donut-aec.service \
    donut-boot-ok.timer
chroot "$ROOT" systemctl disable wpa_supplicant.service 2>/dev/null || true
ln -sf /run/systemd/resolve/stub-resolv.conf "$ROOT/etc/resolv.conf"
# per-device identity is generated on first boot, not baked into the image
: > "$ROOT/etc/machine-id"
rm -f "$ROOT"/etc/ssh/ssh_host_*
chroot "$ROOT" systemctl enable ssh-hostkeys.service
rm -rf "$ROOT"/var/cache/apt/archives/*.deb "$ROOT"/var/lib/apt/lists/*

# --- image: ext4 sized to the partition, then sparse for fastboot ---
rm -f "$IMG"
truncate -s "$SIZE" "$IMG"
mke2fs -q -t ext4 -L opendonut_b -m 1 -d "$ROOT" "$IMG"
img2simg "$IMG" "$OUT/rootfs-system_b.simg"
gzip -1 -c "$IMG" > "$OUT/rootfs.img.gz"
echo "rootfs: $(du -sh "$ROOT" | cut -f1) used; $(ls -l "$OUT/rootfs-system_b.simg" | awk '{print $5}') bytes sparse"

#!/usr/bin/env bash
# Build donut-aec (aec/donut-aec.cc: ALSA + WebRTC AEC3 echo canceller) for the
# rootfs, in debian:trixie (arm64, same as the rootfs).
#
# AEC3 comes from upstream webrtc-audio-processing 1.3 (the version Debian
# ships), built here as a static library: Debian's shared library does not
# export EchoCanceller3, so its EchoCanceller3Config cannot be set through it.
# donut-aec links it statically; at runtime it needs only libasound2 and
# Abseil (libabsl20240722, already in the rootfs as a PipeWire dependency).
#
#   tools/build-aec.sh      -> out/donut-aec
set -euo pipefail

WAP=1.3
WAP_SHA=2365e93e778d7b61b5d6e02d21c47d97222e9c7deff9e1d0838ad6ec2e86f1b9
REPO=$(cd "$(dirname "$0")/.." && pwd)

if [[ "${1:-}" != "--inside" ]]; then
    mkdir -p "$REPO/out/aec-src"
    exec docker run --rm -t -v "$REPO":/opendonut debian:trixie /opendonut/tools/build-aec.sh --inside
fi

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends g++ pkg-config meson ninja-build wget ca-certificates \
    xz-utils libasound2-dev libabsl-dev >/dev/null

S=/opendonut/out/aec-src
cd "$S"
[[ -f webrtc-audio-processing-$WAP.tar.xz ]] ||
    wget -q https://freedesktop.org/software/pulseaudio/webrtc-audio-processing/webrtc-audio-processing-$WAP.tar.xz
echo "$WAP_SHA  webrtc-audio-processing-$WAP.tar.xz" | sha256sum -c - >/dev/null

W=/build; rm -rf $W; mkdir -p $W; cd $W
tar xf "$S/webrtc-audio-processing-$WAP.tar.xz"
cd webrtc-audio-processing-$WAP
meson setup b --buildtype=release --default-library=static --prefix=$W/prefix >/tmp/meson.log 2>&1 ||
    { tail -30 /tmp/meson.log; exit 1; }
ninja -C b install >/tmp/ninja.log 2>&1 || { grep -E "error|FAILED" /tmp/ninja.log | head -20; exit 1; }

# donut-aec uses AEC3's internal header (modules/audio_processing/aec3/), so it
# compiles against the source tree with the library's own platform defines.
cd /opendonut
g++ -O2 -Wall -Wextra -Wno-unused-parameter -std=c++17 \
    -DWEBRTC_LINUX -DWEBRTC_THREAD_RR -DWEBRTC_POSIX -DWEBRTC_ARCH_ARM64 -DWEBRTC_HAS_NEON -DWEBRTC_APM_DEBUG_DUMP=0 \
    -I$W/webrtc-audio-processing-$WAP/webrtc -I$W/webrtc-audio-processing-$WAP \
    -o out/donut-aec aec/donut-aec.cc \
    $(PKG_CONFIG_PATH=$W/prefix/lib/aarch64-linux-gnu/pkgconfig:$W/prefix/lib/pkgconfig \
      pkg-config --static --libs webrtc-audio-processing-1) \
    $(pkg-config --libs alsa) -lpthread
strip out/donut-aec
ls -l out/donut-aec

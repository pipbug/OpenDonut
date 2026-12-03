#!/usr/bin/env bash
# Build donut-aec (aec/donut-aec.cc: ALSA + WebRTC AEC3 echo canceller) for the
# rootfs. Built in debian:trixie (arm64, same as the rootfs) against Debian's
# libasound2 and libwebrtc-audio-processing-1-3, which the rootfs ships.
#
#   tools/build-aec.sh      -> out/donut-aec
set -euo pipefail

REPO=$(cd "$(dirname "$0")/.." && pwd)

if [[ "${1:-}" != "--inside" ]]; then
    mkdir -p "$REPO/out"
    exec docker run --rm -t -v "$REPO":/freedonut debian:trixie /freedonut/tools/build-aec.sh --inside
fi

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends g++ pkg-config libasound2-dev \
    libwebrtc-audio-processing-dev >/dev/null

cd /freedonut
g++ -O2 -Wall -Wextra -std=c++17 -o out/donut-aec aec/donut-aec.cc \
    $(pkg-config --cflags --libs webrtc-audio-processing-1 alsa)
strip out/donut-aec
ls -l out/donut-aec

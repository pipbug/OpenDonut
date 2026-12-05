#!/usr/bin/env bash
# Build the speaker chain plugin (speaker/: Fire OS's AVL + EQ + MBCL as a
# LADSPA plugin for PipeWire's filter-chain) for the rootfs, in debian:trixie
# (arm64, same as the rootfs). Needs nothing at runtime beyond libstdc++.
#
#   tools/build-speaker.sh      -> out/opendonut-speaker.so
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
if [[ "${1:-}" != "--inside" ]]; then
    exec docker run --rm -t -v "$REPO":/opendonut debian:trixie /opendonut/tools/build-speaker.sh --inside
fi
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends g++ ladspa-sdk >/dev/null
cd /opendonut
g++ -O2 -Wall -Wextra -std=c++17 -shared -fPIC -o out/opendonut-speaker.so speaker/opendonut-speaker.cc -lpthread
strip out/opendonut-speaker.so
ls -l out/opendonut-speaker.so

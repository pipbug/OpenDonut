#!/usr/bin/env bash
# Copy Fire OS's speaker EQ (EQ_50..EQ_100.cfg: 2048-tap FIRs at 48 kHz, one
# per volume step) out of this unit's own Fire OS system image (read-only, via
# debugfs in the build container) into out/speaker-eq/, for the speaker chain
# (speaker/chain.h). Amazon's tuning data: it stays gitignored and only ever
# comes from your own backup; without it the chain runs without EQ.
#
#   tools/extract-speaker-eq.sh /path/to/stock-backup/system_a.img
set -euo pipefail
img=${1:?usage: $0 /path/to/system_a.img}
REPO=$(cd "$(dirname "$0")/.." && pwd)
dir=$(cd "$(dirname "$img")" && pwd); base=$(basename "$img")
mkdir -p "$REPO/out/speaker-eq"
docker run --rm -v "$dir":/bk:ro -v "$REPO/out/speaker-eq":/eq opendonut-build bash -c "
    command -v debugfs >/dev/null || { apt-get update -qq >/dev/null; apt-get install -y -qq e2fsprogs >/dev/null; }
    for v in 50 60 70 80 90 100; do
        debugfs -R \"dump /vendor/etc/audio-algorithms/EQ_\$v.cfg /eq/EQ_\$v.cfg\" /bk/$base 2>/dev/null
        [[ -s /eq/EQ_\$v.cfg ]] || { echo \"missing EQ_\$v.cfg in $base\"; exit 1; }
    done
    ls -l /eq"

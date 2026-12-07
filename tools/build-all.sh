#!/usr/bin/env bash
# Build everything OpenDonut needs, in order, from one stock system image.
#
#   tools/build-all.sh /path/to/your-backup/system_a.img
#
# The system image is your own unit's Fire OS system_a (tools/backup.sh). The
# Wi-Fi firmware (required) and the speaker EQ (optional) are copied out of it;
# neither is redistributable, so both stay gitignored. Results land in out/.
set -euo pipefail
img=${1:?usage: $0 /path/to/your-backup/system_a.img}
cd "$(dirname "$0")/.."

# the extract steps run in the build image; make sure it exists first
docker image inspect opendonut-build >/dev/null 2>&1 || docker build -t opendonut-build tools

tools/extract-wifi-fw.sh "$img"
tools/extract-speaker-eq.sh "$img" || echo "warning: no speaker EQ; the speaker chain will run without it"
tools/build-kernel.sh
tools/build-libmpv.sh
tools/build-aec.sh
tools/build-speaker.sh
tools/build-rootfs.sh
ls -l out/boot-donut.img out/rootfs-system_b.simg out/rootfs.img.gz

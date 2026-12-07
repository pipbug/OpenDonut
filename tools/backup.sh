#!/usr/bin/env bash
# Full eMMC backup of an MTK Echo (donut) from TWRP over adb.
# Verbose, per-image progress, verifies size + sha256, never exits silently.
set -uo pipefail

BS=1048576                                   # TWRP dd rejects suffixes (4M)
OUT="donut-backup-$(date +%F_%H%M)"
mkdir -p "$OUT" && cd "$OUT" || { echo "cannot create $OUT"; exit 1; }
LOG="$PWD/backup.log"
declare -a RESULTS=()
FAILS=0

log()  { printf '%s %s\n' "$(date +%T)" "$*" | tee -a "$LOG"; }
die()  { log "FATAL: $*"; exit 1; }
trap 'log "ERROR line $LINENO: $BASH_COMMAND (rc=$?)"' ERR
trap 'log "interrupted"; exit 130' INT TERM

rsh() { adb shell "$1" 2>&1 | tr -d '\r'; }   # remote cmd, CR stripped

# --- preflight -------------------------------------------------------------
log "output dir: $PWD"
state=$(adb get-state 2>&1) || die "adb: $state"
log "adb state: $state"
[ "$state" = "recovery" ] || log "WARN: not in recovery; partitions may change during dump"
[ -n "$(rsh 'ls /proc/self/exe 2>/dev/null')" ] || die "/proc missing on device; adb reboot recovery"

DIR=$(rsh 'for d in /dev/block/by-name /dev/block/platform/*/by-name /dev/block/platform/*/*/by-name; do [ -d "$d" ] && echo "$d" && break; done')
[ -n "$DIR" ] || die "no by-name directory found"
log "by-name: $DIR"
rsh "ls -l $DIR" > partitions.txt
log "partitions: $(rsh "ls $DIR" | tr '\n' ' ')"

for t in dd sha256sum blockdev; do
  p=$(rsh "which $t") ; [ -n "$p" ] || die "device lacks $t"; log "tool $t: $p"
done

HAVE_PV=0; command -v pv >/dev/null && HAVE_PV=1
[ $HAVE_PV = 1 ] && log "progress: pv" || log "progress: polling (install pv for a live bar)"

# --- quiesce: unmount eMMC filesystems only (not /proc, /sys) ---------------
rsh 'for m in $(grep mmcblk /proc/mounts | cut -d" " -f2); do umount "$m" && echo "umounted $m" || echo "busy $m"; done' | tee -a "$LOG"
rsh 'grep mmcblk /proc/mounts || true' > mounts.txt
[ -s mounts.txt ] && log "WARN still mounted (may hash-mismatch):" && cat mounts.txt | tee -a "$LOG"

# --- dump + verify ---------------------------------------------------------
dump() {  # $1 device path, $2 output file
  local dev=$1 f=$2 dsz lsz dh lh rc err
  dsz=$(rsh "blockdev --getsize64 $dev")
  [[ "$dsz" =~ ^[0-9]+$ ]] || { log "BAD  $f: cannot size $dev ($dsz)"; RESULTS+=("BAD  $f size?"); FAILS=$((FAILS+1)); return; }
  log "dump $dev -> $f ($((dsz/1048576)) MiB)"

  # remote stderr to a file so it can't pollute the image
  if [ $HAVE_PV = 1 ]; then
    adb exec-out "dd if=$dev bs=$BS 2>/tmp/dd.err" | pv -s "$dsz" -N "$f" > "$f"
    rc=${PIPESTATUS[0]}
  else
    adb exec-out "dd if=$dev bs=$BS 2>/tmp/dd.err" > "$f" &
    local pid=$!
    while kill -0 $pid 2>/dev/null; do
      lsz=$(stat -c %s "$f" 2>/dev/null || echo 0)
      printf '\r  %s: %d/%d MiB (%d%%)   ' "$f" $((lsz/1048576)) $((dsz/1048576)) $((dsz ? lsz*100/dsz : 0))
      sleep 2
    done
    wait $pid; rc=$?; echo
  fi
  err=$(rsh 'cat /tmp/dd.err'); log "  dd rc=$rc: ${err//$'\n'/ | }"

  lsz=$(stat -c %s "$f")
  log "  hashing on device (slow for large partitions)..."
  dh=$(rsh "sha256sum $dev" | awk '{print $1}')
  lh=$(sha256sum "$f" | awk '{print $1}')
  if [ "$dsz" = "$lsz" ] && [ "$dh" = "$lh" ]; then
    log "  OK   $f size=$lsz sha256=$lh"; RESULTS+=("OK   $f")
  else
    log "  BAD  $f dev=$dsz/$dh local=$lsz/$lh"; RESULTS+=("BAD  $f"); FAILS=$((FAILS+1))
  fi
}

for b in mmcblk0boot0 mmcblk0boot1; do dump "/dev/block/$b" "$b.img"; done
for p in $(rsh "ls $DIR"); do dump "$DIR/$p" "$p.img"; done
dump /dev/block/mmcblk0 mmcblk0.img            # largest last

# --- summary ---------------------------------------------------------------
log "===== summary ====="
printf '%s\n' "${RESULTS[@]}" | tee -a "$LOG"
sha256sum *.img > SHA256SUMS
log "$FAILS failure(s); log: $LOG"
exit $(( FAILS > 0 ))

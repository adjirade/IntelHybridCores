#!/usr/bin/env bash
# Soak test: mixed CPU + read-IO load, debug.hc_stat sampled periodically, stops if the machine
# rebooted (kern.boottime changed) or if the scheduler leaves state 1.
# Usage: tools/soak.sh [minutes, default 1440] [sample seconds, default 300]
# Output: docs/testing/soak-<date>.log (samples) and .csv (state, counters)
set -euo pipefail

S=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
MINUTES=${1:-1440}
EVERY=${2:-300}
OUTDIR="$S/docs/testing"
mkdir -p "$OUTDIR"
STAMP=$(date +%Y%m%d-%H%M%S)
LOG="$OUTDIR/soak-$STAMP.log"
CSV="$OUTDIR/soak-$STAMP.csv"

if ! sysctl -n debug.hc_stat >/dev/null 2>&1; then
  echo "debug.hc_stat is unavailable: is IntelHybridCores loaded?" >&2
  exit 1
fi

# A boot id, not kern.boottime: the usec field of kern.boottime moves when the clock is stepped
# (observed here: 656529 -> 558740 within one boot), so comparing its text reports a reboot that
# never happened. kern.bootsessionuuid changes only across a real reboot.
boot_id() {
  local id
  id=$(sysctl -n kern.bootsessionuuid 2>/dev/null) || id=
  [ -n "$id" ] || id=$(sysctl -n kern.boottime | sed -E 's/.*sec = ([0-9]+).*/\1/')
  printf '%s' "$id"
}

CPUS=$(sysctl -n hw.logicalcpu)
BG=$((CPUS / 2))
FG=$((CPUS / 2))
[ "$BG" -ge 1 ] || BG=1
[ "$FG" -ge 1 ] || FG=1

PIDS=()
cleanup() {
  if [ ${#PIDS[@]} -gt 0 ]; then
    kill "${PIDS[@]}" 2>/dev/null || true
    wait 2>/dev/null || true
  fi
}
trap cleanup EXIT INT TERM

for ((i = 0; i < BG; i++)); do taskpolicy -c background yes >/dev/null 2>&1 & PIDS+=("$!"); done
for ((i = 0; i < FG; i++)); do yes >/dev/null 2>&1 & PIDS+=("$!"); done
# read-only IO load: hash a chunk of the system instead of writing to the SSD
( while :; do find /System/Library/CoreServices -type f -exec md5 -q {} + >/dev/null 2>&1 || true; done ) &
PIDS+=("$!")

BOOTID=$(boot_id)
START=$(date +%s)
DEADLINE=$((START + MINUTES * 60))
printf 'timestamp,state,mode,bg_e,bg_p,fg_p,fg_e,moved\n' >"$CSV"
{
  echo "# soak ${MINUTES} min, sample ${EVERY}s, load: $BG background + $FG foreground + read IO"
  echo "# boot id: $BOOTID"
  sysctl debug.hc_stat
} >"$LOG"

echo "soak: ${MINUTES} min -> $LOG (ctrl-c to stop early)"
samples=0
while [ "$(date +%s)" -lt "$DEADLINE" ]; do
  sleep "$EVERY"
  now_boot=$(boot_id)
  if [ "$now_boot" != "$BOOTID" ]; then
    echo "REBOOT detected during soak (boot id $BOOTID -> $now_boot) - stopping" | tee -a "$LOG"
    exit 2
  fi
  st=$(sysctl -n debug.hc_stat 2>/dev/null || echo "unavailable")
  echo "$(date -u +%FT%TZ) $st" >>"$LOG"
  samples=$((samples + 1))
  case "$st" in
    state\ 1*)
      bg=$(sed -E 's/.*bg E\/P ([0-9]+)\/([0-9]+).*/\1,\2/' <<<"$st")
      fg=$(sed -E 's/.*fg P\/E ([0-9]+)\/([0-9]+).*/\1,\2/' <<<"$st")
      mv=$(sed -E 's/.*moved ([0-9]+).*/\1/' <<<"$st")
      echo "$(date -u +%FT%TZ),1,$(sysctl -n debug.hc_mode 2>/dev/null || echo na),$bg,$fg,$mv" >>"$CSV"
      ;;
    *)
      echo "$(date -u +%FT%TZ),NOT1,$(sysctl -n debug.hc_mode 2>/dev/null || echo na)" >>"$CSV"
      echo "state left 1: $st" | tee -a "$LOG"
      exit 3
      ;;
  esac
done

{
  echo "# finished after $samples samples"
  sysctl debug.hc_stat
} >>"$LOG"
echo "done: $samples samples"
echo "log: $LOG"
echo "csv: $CSV"

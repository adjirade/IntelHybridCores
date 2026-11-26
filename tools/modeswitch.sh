#!/usr/bin/env bash
# Switch debug.hc_mode and debug.hc_power repeatedly while a mixed load runs.
# The point is to catch a scheduler state that stops answering or a mode change that wedges it.
# Usage: tools/modeswitch.sh [iterations, default 20] [load loops, default 10]
# Output: docs/testing/modeswitch-<date>.log ; exit non-zero if a switch or the state check fails.
set -euo pipefail

S=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
N=${1:-20}
L=${2:-10}
OUTDIR="$S/docs/testing"
mkdir -p "$OUTDIR"
LOG="$OUTDIR/modeswitch-$(date +%Y%m%d-%H%M%S).log"

if ! sysctl -n debug.hc_stat >/dev/null 2>&1; then
  echo "debug.hc_stat is unavailable: is IntelHybridCores loaded?" >&2
  exit 1
fi

LOOPS=()
cleanup() {
  if [ ${#LOOPS[@]} -gt 0 ]; then
    kill "${LOOPS[@]}" 2>/dev/null || true
    wait 2>/dev/null || true
  fi
  sysctl -w debug.hc_mode=2 >/dev/null 2>&1 || true
  sysctl -w debug.hc_power=0 >/dev/null 2>&1 || true
}
trap cleanup EXIT INT TERM

for ((i = 0; i < L; i++)); do
  taskpolicy -c background yes >/dev/null 2>&1 &
  LOOPS+=("$!")
done

start_state=$(sysctl -n debug.hc_stat)
{
  echo "# modeswitch: $N iterations, $L background loops"
  echo "# start: $start_state"
} >"$LOG"

fails=0
for ((it = 1; it <= N; it++)); do
  for m in 0 1 2 3 4; do
    if ! sysctl -w "debug.hc_mode=$m" >/dev/null 2>&1; then
      echo "iteration $it: setting mode $m failed" | tee -a "$LOG"
      fails=$((fails + 1))
    fi
    sleep 0.05
  done
  for p in "4,2" "2,3" "0"; do
    sysctl -w "debug.hc_power=$p" >/dev/null 2>&1 || {
      echo "iteration $it: setting hc_power=$p failed" | tee -a "$LOG"
      fails=$((fails + 1))
    }
    sleep 0.05
  done
  st=$(sysctl -n debug.hc_stat 2>/dev/null || echo "unavailable")
  case "$st" in
    state\ 1*) ;;
    *) echo "iteration $it: state changed -> $st" | tee -a "$LOG"; fails=$((fails + 1)) ;;
  esac
done

end_state=$(sysctl -n debug.hc_stat)
{
  echo "# end: $end_state"
  echo "# failures: $fails"
} >>"$LOG"

echo "log: $LOG"
echo "failures: $fails"
[ "$fails" -eq 0 ]

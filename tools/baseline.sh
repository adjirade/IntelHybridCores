#!/usr/bin/env bash
# Baseline P/E usage for the scenarios in the README table.
# Requires the kext loaded (uses debug.hc_stat for the P mask); works without it but then every CPU
# is counted as E and the result is meaningless.
# Usage: tools/baseline.sh [seconds per scenario, default 10]
# Output: docs/baseline/baseline-<date>-mode<mode>.csv (+ .stat.log with raw hc_stat lines)
set -euo pipefail

S=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
N=${1:-10}
OUTDIR="$S/docs/baseline"
BIN="$S/build/cpuuse"
mkdir -p "$OUTDIR" "$S/build"

if [ ! -x "$BIN" ] || [ "$S/tools/cpuuse.c" -nt "$BIN" ]; then
  clang -O1 -o "$BIN" "$S/tools/cpuuse.c"
fi

if ! sysctl -n debug.hc_stat >/dev/null 2>&1; then
  echo "warning: debug.hc_stat is unavailable; P/E split will be wrong (no P mask)" >&2
fi

MODE=$(sysctl -n debug.hc_mode 2>/dev/null || echo na)
STAMP=$(date +%Y%m%d-%H%M%S)
CSV="$OUTDIR/baseline-$STAMP-mode$MODE.csv"
STATLOG="$OUTDIR/baseline-$STAMP-mode$MODE.stat.log"
printf 'timestamp,scenario,mode,seconds,p_pct,e_pct\n' >"$CSV"
{
  echo "# mode $MODE, $N s per scenario, $(date '+%Y-%m-%d %H:%M:%S %z')"
  sysctl debug.hc_stat 2>/dev/null || true
} >"$STATLOG"

LOADPIDS=()
cleanup() {
  if [ ${#LOADPIDS[@]} -gt 0 ]; then
    kill "${LOADPIDS[@]}" 2>/dev/null || true
    wait 2>/dev/null || true
  fi
  LOADPIDS=()
}
trap cleanup EXIT INT TERM

# start <count> <background: 0|1>
start() {
  local count=$1 bg=$2 i
  for ((i = 0; i < count; i++)); do
    if [ "$bg" = 1 ]; then
      taskpolicy -c background yes >/dev/null 2>&1 &
    else
      yes >/dev/null 2>&1 &
    fi
    LOADPIDS+=("$!")
  done
}

# run <name> <foreground loops> <background loops>
run() {
  local name=$1 fg=$2 bg=$3 out p e
  start "$fg" 0
  start "$bg" 1
  sleep 2                       # let the scheduler settle before sampling
  out=$("$BIN" "$N")
  cleanup
  p=$(sed -E 's/^ *P *([0-9]+)%.*/\1/' <<<"$out")
  e=$(sed -E 's/.*E *([0-9]+)%.*/\1/' <<<"$out")
  printf '%s,%s,%s,%s,%s,%s\n' "$(date -u +%FT%TZ)" "$name" "$MODE" "$N" "$p" "$e" >>"$CSV"
  {
    echo "## $name"
    echo "$out"
    sysctl debug.hc_stat 2>/dev/null || true
  } >>"$STATLOG"
  printf '  %-12s P %5s%%  E %5s%%\n' "$name" "$p" "$e"
  sleep 1                       # let the load fade before the next scenario
}

echo "baseline: mode $MODE, $N s per scenario -> $CSV"
run idle 0 0
run bg4 0 4
run bg8 0 8
run fg4_bg8 4 8
run fg1 1 0

echo "csv:  $CSV"
echo "stat: $STATLOG"

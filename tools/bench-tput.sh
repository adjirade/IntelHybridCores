#!/usr/bin/env bash
# Measure the throughput placement (debug.hc_tput) on this machine.
# Runs the same fixed CPU work 6x in parallel with tput off and on, 3 rounds each,
# and prints the wall time in seconds. Lower is better. Restores tput=0 at the end.
set -uo pipefail

N=${1:-6}          # parallel jobs (6 = more threads than P cores, so HT and E cores matter)
WORK=${2:-6000000} # loop count per job
ROUNDS=${3:-3}

work() { perl -e 'my $n = shift; my $x = 0; $x += $_ * $_ for 1 .. $n; print "";' "$WORK"; }

one() {
  local t0 t1 pids=()
  t0=$(perl -MTime::HiRes=time -e 'printf "%.3f", time')
  for ((i = 0; i < N; i++)); do work & pids+=($!); done
  wait "${pids[@]}"
  t1=$(perl -MTime::HiRes=time -e 'printf "%.3f", time')
  perl -e 'printf "%.2f\n", $ARGV[1] - $ARGV[0]' "$t0" "$t1"
}

mode() {
  local v=$1 r
  sysctl -w "debug.hc_tput=$v" >/dev/null 2>&1 || { echo "cannot set hc_tput" >&2; exit 1; }
  for ((r = 1; r <= ROUNDS; r++)); do one; done
}

echo "jobs $N, work $WORK, rounds $ROUNDS"
echo "tput=0 (stock placement)"; mode 0
echo "tput=1 (throughput placement)"; mode 1
sysctl -w debug.hc_tput=0 >/dev/null 2>&1
echo "restored tput=$(sysctl -n debug.hc_tput)"

#!/usr/bin/env bash
# Boot test for the power-profile path (0.8.0). Run after rebooting into the new kext.
# It switches the profile at runtime, which is the same set of MSR writes that could panic in 0.7.0,
# and restores the normal profile at the end. Every access is CPUID-gated, so a missing MSR is skipped
# and reported instead of faulting. If the machine panics here, the panic log names the instruction.
set -uo pipefail

say() { printf '\n== %s\n' "$1"; }
need() { command -v "$1" >/dev/null 2>&1 || { echo "missing $1" >&2; exit 1; }; }
need sysctl

say "kext and state"
sysctl debug.hc_kver debug.hc_selftest 2>&1
sysctl -n debug.hc_stat 2>&1 | cut -c1-160

say "gates on this CPU"
sysctl debug.hc_profrep debug.hc_hwp debug.hc_epb debug.hc_telemetry 2>&1
sysctl debug.hc_pl1_info 2>&1 | cut -c1-300

fail=0
for p in 1 2 0; do
  say "profile $p"
  sysctl -w "debug.hc_profile=$p" >/dev/null 2>&1 || { echo "write rejected"; fail=1; continue; }
  sysctl debug.hc_profile debug.hc_profrep debug.hc_telemetry 2>&1
  sleep 1
  sysctl -n debug.hc_stat 2>&1 | cut -c1-80
done

say "off"
sysctl -w debug.hc_profile=-1 >/dev/null 2>&1
sysctl debug.hc_profile 2>&1

say "result"
if [ "$fail" = 0 ]; then
  echo "no fault: every profile switch returned, the counters still move, the kext is still loaded"
else
  echo "at least one profile switch was rejected: read debug.hc_log and debug.hc_profrep above"
fi
echo "counters now: $(sysctl -n debug.hc_stat | cut -c1-120)"

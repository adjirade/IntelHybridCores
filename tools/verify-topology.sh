#!/usr/bin/env bash
# Topology assertions (plan phase 5). Runs in a second, no load, no root.
#
# The defaults describe the chip this fork is developed on: i7-13620H, 6P + 4E with HyperThreading on the
# P cores (16 logical CPUs). For another chip set EXP_PHYS, EXP_LOGICAL, EXP_P_CORES and EXP_E_CORES.
# Exits 1 on the first mismatch after printing every check, so a wrong total is not hidden by a later pass.
set -uo pipefail

PHYS=${EXP_PHYS:-10}
LOGICAL=${EXP_LOGICAL:-16}
P_CORES=${EXP_P_CORES:-6}
E_CORES=${EXP_E_CORES:-4}
fail=0

chk() {   # name expected actual
  if [ "$2" = "$3" ]; then printf 'ok   %-28s %s\n' "$1" "$3"
  else printf 'FAIL %-28s expected %s, got %s\n' "$1" "$2" "$3"; fail=1; fi
}
popcount() { local n=$1 c=0; while [ "$n" -gt 0 ]; do c=$((c + (n & 1))); n=$((n >> 1)); done; printf '%s' "$c"; }

stat=$(sysctl -n debug.hc_stat 2>/dev/null || true)
if [ -z "$stat" ]; then
  echo "FAIL debug.hc_stat unavailable: is IntelHybridCores loaded?" >&2
  exit 1
fi
case "$stat" in
  state\ 1\ *) chk "debug.hc_stat" "state 1" "state 1" ;;
  *) chk "debug.hc_stat" "state 1" "$(cut -d' ' -f1-2 <<<"$stat")" ;;
esac
case "$stat" in
  *strict-ok*) chk "strict mode" "available" "available" ;;
  *) chk "strict mode" "available" "unavailable" ;;
esac
pmask=$(sed -E 's/.* P (0x[0-9a-f]+).*/\1/' <<<"$stat")
emask=$(sed -E 's/.* E (0x[0-9a-f]+).*/\1/' <<<"$stat")

chk hw.physicalcpu "$PHYS" "$(sysctl -n hw.physicalcpu)"
chk hw.logicalcpu "$LOGICAL" "$(sysctl -n hw.logicalcpu)"
chk hw.nperflevels 2 "$(sysctl -n hw.nperflevels)"
chk hw.perflevel0.name Performance "$(sysctl -n hw.perflevel0.name 2>/dev/null)"
chk hw.perflevel1.name Efficiency "$(sysctl -n hw.perflevel1.name 2>/dev/null)"
chk hw.perflevel0.physicalcpu "$P_CORES" "$(sysctl -n hw.perflevel0.physicalcpu 2>/dev/null)"
chk hw.perflevel1.physicalcpu "$E_CORES" "$(sysctl -n hw.perflevel1.physicalcpu 2>/dev/null)"
chk hw.perflevel0.logicalcpu "$((P_CORES * 2))" "$(sysctl -n hw.perflevel0.logicalcpu 2>/dev/null)"
chk hw.perflevel1.logicalcpu "$E_CORES" "$(sysctl -n hw.perflevel1.logicalcpu 2>/dev/null)"
chk "P mask (logical CPUs)" "$((P_CORES * 2))" "$(popcount $((pmask)))"
chk "E mask (logical CPUs)" "$E_CORES" "$(popcount $((emask)))"

if [ "$fail" = 0 ]; then echo "topology: all checks passed"; else echo "topology: failures above"; fi
exit "$fail"

#!/usr/bin/env bash
# Collect IntelHybridCores diagnostics into one text file.
# Usage: tools/collect-diag.sh [output file]   (default: ./diag-YYYYmmdd-HHMMSS.txt)
# No sudo required. Missing sysctls (kext not loaded, older kext) are reported, not fatal.
set -uo pipefail

S=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
OUT=${1:-"$PWD/diag-$(date +%Y%m%d-%H%M%S).txt"}

sec() { printf '\n## %s\n' "$1"; }
kv() { printf '%s: ' "$1"; sysctl -n "$1" 2>/dev/null || echo "unavailable"; }

{
  echo "# IntelHybridCores diagnostics"
  printf 'generated: %s\n' "$(date '+%Y-%m-%d %H:%M:%S %z')"
  printf 'script: %s\n' "$S/tools/collect-diag.sh"

  sec "system"
  sw_vers 2>/dev/null
  uname -a
  printf 'hw.model: '; sysctl -n hw.model 2>/dev/null || echo unavailable

  sec "cpu"
  kv machdep.cpu.brand_string
  kv hw.physicalcpu
  kv hw.logicalcpu
  kv hw.nperflevels

  sec "kexts"
  kmutil showloaded --list-only 2>/dev/null | grep -i -e hybrid -e topology || echo "IntelHybridCores/CpuTopologyRebuild not loaded"

  sec "boot-args"
  nvram boot-args 2>/dev/null || echo unavailable

  sec "hc sysctls"
  for k in debug.hc_kver debug.hc_selftest debug.hc_stat debug.hc_log debug.hc_mode debug.hc_perf debug.hc_smt debug.hc_power; do
    kv "$k"
  done

  sec "hw.perflevel"
  for k in hw.perflevel0.name hw.perflevel0.physicalcpu hw.perflevel0.logicalcpu \
           hw.perflevel0.l1dcachesize hw.perflevel0.l2cachesize \
           hw.perflevel1.name hw.perflevel1.physicalcpu hw.perflevel1.logicalcpu \
           hw.perflevel1.l1dcachesize hw.perflevel1.l2cachesize; do
    kv "$k"
  done

  sec "machdep.cpu totals"
  for k in machdep.cpu.core_count machdep.cpu.cores_per_package \
           machdep.cpu.logical_per_package machdep.cpu.thread_count; do
    kv "$k"
  done

  sec "kernel"
  kv kern.osversion
  kv kern.boottime
  printf 'kernel version: '; uname -v

  sec "power source"
  pmset -g batt 2>/dev/null | head -3

  sec "recent kernel panics"
  ls -lt /Library/Logs/DiagnosticReports/*.panic 2>/dev/null | head -3 || echo "none"

  sec "kext on disk"
  for p in "/Library/Extensions/IntelHybridCores.kext" "$S/build/IntelHybridCores.kext"; do
    [ -d "$p" ] && printf '%s: %s\n' "$p" "$(/usr/libexec/PlistBuddy -c 'Print:CFBundleVersion' "$p/Contents/Info.plist" 2>/dev/null || echo '?')"
  done
  echo "(OpenCore-injected kexts live on the ESP; this section only covers local copies)"
} >"$OUT" 2>&1

echo "$OUT"

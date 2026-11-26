#!/usr/bin/env bash
# Apply the saved IntelHybridCores settings after boot. Run as root by the LaunchDaemon installed
# with tools/install-persist.sh; safe to run by hand (it only writes sysctl values the kext owns).
#
# Settings file (XML plist), keys optional:
#   hc_mode   int     0..4
#   hc_power  string  "B,A" (e.g. "4,2") or "0"
#   hc_smt    int     0 or 1
set -uo pipefail

CONF="${HC_CONF:-/Library/Application Support/IntelHybridCores/settings.plist}"

if [ ! -f "$CONF" ]; then
  echo "no settings at $CONF" >&2
  exit 0
fi
if ! sysctl -n debug.hc_mode >/dev/null 2>&1; then
  echo "IntelHybridCores is not loaded; nothing to apply" >&2
  exit 0
fi

val() { /usr/libexec/PlistBuddy -c "Print:$1" "$CONF" 2>/dev/null || true; }
applied=""
mode=$(val hc_mode)
power=$(val hc_power)
smt=$(val hc_smt)

if [ -n "$mode" ]; then
  if sysctl -w "debug.hc_mode=$mode" >/dev/null 2>&1; then applied="$applied mode=$mode"; else echo "hc_mode=$mode rejected" >&2; fi
fi
if [ -n "$power" ]; then
  if sysctl -w "debug.hc_power=$power" >/dev/null 2>&1; then applied="$applied power=$power"; else echo "hc_power=$power rejected" >&2; fi
fi
if [ -n "$smt" ]; then
  if sysctl -w "debug.hc_smt=$smt" >/dev/null 2>&1; then applied="$applied smt=$smt"; else echo "hc_smt=$smt rejected" >&2; fi
fi

logger -t hc-persist "applied:${applied:- nothing}"
echo "applied:${applied:- nothing}"

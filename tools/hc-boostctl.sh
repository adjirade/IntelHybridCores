#!/usr/bin/env bash
# Normal / Boost / Safeguard switching without a reboot (plan phase 6).
#
# The kext exposes the active profile as debug.hc_profile, so this is a one-line switch instead of an
# IOKit connection: IntelHybridCores is a Lilu patcher, not an IOService with setProperties, and the
# sysctl is the same channel every other setting already uses. A wrong value only changes a profile.
#
# Usage: tools/hc-boostctl.sh [status|telemetry|normal|boost|safeguard]
#   normal     default profile: P up to 4.5 GHz, PL1/PL2 45/65 W, EE-turbo on
#   boost      P up to 4.7 GHz, EEP 0 on P cores, PL1/PL2 70/95 W, EE-turbo off
#   safeguard  P up to 4.2 GHz, E up to 2.8 GHz, PL1/PL2 55/75 W
#
# The profile only bites where HWP is enabled: without -hchwpenable the HWP part is skipped and only the
# package limits and EE-turbo are written. Check debug.hc_profrep for what was actually applied.
set -uo pipefail

PROFILE=${1:-status}
NAME=(normal boost safeguard)

if ! sysctl -n debug.hc_profile >/dev/null 2>&1; then
  echo "IntelHybridCores is not loaded (debug.hc_profile missing)" >&2
  exit 1
fi

case "$PROFILE" in
  status)
    printf 'profile %s\n' "$(sysctl -n debug.hc_profile | sed -E 's/^0$/normal/;s/^1$/boost/;s/^2$/safeguard/')"
    ;;
  telemetry)
    sysctl -n debug.hc_telemetry
    ;;
  normal|boost|safeguard)
    v=0
    for i in 0 1 2; do [ "${NAME[$i]}" = "$PROFILE" ] && v=$i; done
    if sysctl -w "debug.hc_profile=$v" >/dev/null 2>&1; then
      printf 'applied %s: %s\n' "$PROFILE" "$(sysctl -n debug.hc_profrep)"
    else
      echo "the kext rejected profile $v (see sysctl debug.hc_log)" >&2
      exit 1
    fi
    ;;
  *)
    echo "usage: $0 [status|telemetry|normal|boost|safeguard]" >&2
    exit 2
    ;;
esac

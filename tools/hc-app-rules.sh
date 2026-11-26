#!/usr/bin/env bash
# Per-application scheduling rules (plan phase 4) without touching the kernel: watch the frontmost
# application and apply the hc_mode its rule selects. The kext keeps doing what it does; this only
# writes the sysctl it already exposes, so a wrong rule costs a mode change, never a boot.
#
# Rules: /Library/Application Support/IntelHybridCores/app-rules.plist
#   default        int   mode used when no bundle id matches (optional)
#   <bundle-id>    int   mode to use while that application is frontmost
#
# Usage: tools/hc-app-rules.sh [--once]     (HC_RULES_ONCE=1 works too)
#   --once evaluates a single time and exits; useful for testing and for one-shot scripting.
set -uo pipefail

CONF="${HC_RULES_CONF:-/Library/Application Support/IntelHybridCores/app-rules.plist}"
INTERVAL="${HC_RULES_INTERVAL:-2}"
LOG="${HC_RULES_LOG:-/var/log/intelhybridcores-apps.log}"
ONCE=0
if [ "${1:-}" = "--once" ] || [ "${HC_RULES_ONCE:-0}" = "1" ]; then ONCE=1; fi

mode_of() {
  /usr/libexec/PlistBuddy -c "Print:$1" "$CONF" 2>/dev/null | tr -d '[:space:]'
}

# "ASN:0x0-0xb00b:" -> com.apple.Safari
front_bundle() {
  local asn id
  asn=$(lsappinfo front 2>/dev/null) || return 1
  [ -n "$asn" ] || return 1
  id=$(lsappinfo info -only bundleID "$asn" 2>/dev/null | sed -E 's/.*"CFBundleIdentifier"="([^"]+)".*/\1/')
  case "$id" in
    ''|ASN:*|*' '*) return 1 ;;
  esac
  printf '%s' "$id"
}

applied=$(sysctl -n debug.hc_mode 2>/dev/null || echo "")
if [ -z "$applied" ] && [ "$ONCE" = 0 ]; then
  echo "IntelHybridCores is not loaded; waiting for it" >&2
fi

while :; do
  bundle=$(front_bundle || true)
  want=""
  if [ -n "$bundle" ] && [ -f "$CONF" ]; then want=$(mode_of "$bundle"); fi
  if [ -z "$want" ] && [ -f "$CONF" ]; then want=$(mode_of default); fi

  if [ -n "$want" ] && [ "$want" != "$applied" ]; then
    cur=$(sysctl -n debug.hc_mode 2>/dev/null || echo "")
    if [ -z "$cur" ]; then
      [ "$ONCE" = 1 ] && { echo "kext not loaded; would set mode $want"; exit 1; }
    elif sysctl -w "debug.hc_mode=$want" >/dev/null 2>&1; then
      msg="$(date -u +%FT%TZ) mode $cur -> $want for ${bundle:-<no front app>}"
      if [ "$ONCE" = 1 ]; then echo "$msg"; else echo "$msg" >>"$LOG"; logger -t hc-app-rules "$msg"; fi
      applied=$want
    else
      echo "hc_mode=$want rejected" >&2
    fi
  elif [ "$ONCE" = 1 ]; then
    echo "no change: mode ${applied:-<none>} for ${bundle:-<no front app>} (want ${want:-<none>})"
  fi

  [ "$ONCE" = 1 ] && exit 0
  sleep "$INTERVAL"
done

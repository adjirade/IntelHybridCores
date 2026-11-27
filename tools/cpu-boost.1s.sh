#!/bin/bash
# SwiftBar / xbar plugin: package temperature, peak frequency per core type and the active profile.
# Install by linking it into the plugin folder, e.g.
#   ln -s "$PWD/tools/cpu-boost.1s.sh" ~/Library/Application\ Support/SwiftBar/Plugins/
# The "1s" in the name is the refresh interval; nothing here needs root.
#
# It reads sysctl only, so a kext that is missing or a profile that is off still produces a menu rather
# than an error.

TELE=$(/usr/sbin/sysctl -n debug.hc_telemetry 2>/dev/null) || {
  echo "CPU: kext not loaded"
  echo "---"
  echo "IntelHybridCores is not running; check debug.hc_log after a reboot."
  exit 0
}
PROF=$(/usr/sbin/sysctl -n debug.hc_profile 2>/dev/null || echo 0)
CTL="$(cd "$(dirname "$0")" && pwd)/hc-boostctl.sh"

temp=$(sed -E 's/.*temp (-?[0-9]+) C.*/\1/' <<<"$TELE")
pmhz=$(sed -E 's/.*\| P ([0-9]+) MHz.*/\1/' <<<"$TELE")
emhz=$(sed -E 's/.*\| E ([0-9]+) MHz.*/\1/' <<<"$TELE")
pl=$(sed -E 's/.*\| pl ([^|]+)\|.*/\1/' <<<"$TELE" | sed -E 's/ +$//')
label=Normal
case "$PROF" in 1) label="BOOST";; 2) label="SAFEGUARD";; esac

fmt() { awk -v m="${1:-0}" 'BEGIN { printf "%.2f", m / 1000 }'; }

echo "⚡ $(fmt "$pmhz")GHz | ${temp}°C [$label]"
echo "---"
echo "P-core peak: $(fmt "$pmhz") GHz | E-core peak: $(fmt "$emhz") GHz"
echo "Temperature: ${temp}°C | limits: ${pl}"
echo "Raw: $TELE"
echo "---"
echo "Boost (4.7 GHz, 70/95 W) | bash=$CTL param1=boost terminal=false refresh=true"
echo "Normal (45/65 W) | bash=$CTL param1=normal terminal=false refresh=true"
echo "Safeguard (4.2 GHz) | bash=$CTL param1=safeguard terminal=false refresh=true"

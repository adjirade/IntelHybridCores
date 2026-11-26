#!/usr/bin/env bash
# Install the boot-time settings applier (LaunchDaemon). Needs root; nothing here touches the kernel
# or the OpenCore config: it only writes debug.hc_* sysctls after boot.
#
# Usage: sudo tools/install-persist.sh [hc_mode] [hc_power] [hc_smt]
#   e.g. sudo tools/install-persist.sh 2 "4,2" 1
set -euo pipefail

[ "$(id -u)" -eq 0 ] || { echo "run as root: sudo $0 ..." >&2; exit 1; }

S=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
CONFDIR="/Library/Application Support/IntelHybridCores"
PLIST="/Library/LaunchDaemons/org.intelhybridcores.persist.plist"

MODE=${1:-2}
POWER=${2:-0}
SMT=${3:-1}

install -d -m 755 /usr/local/libexec "$CONFDIR"
install -m 755 "$S/tools/hc-persist.sh" /usr/local/libexec/hc-persist.sh
install -m 644 -o root -g wheel "$S/install/org.intelhybridcores.persist.plist" "$PLIST"

if [ ! -f "$CONFDIR/settings.plist" ]; then
  cat >"$CONFDIR/settings.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>hc_mode</key><integer>$MODE</integer>
	<key>hc_power</key><string>$POWER</string>
	<key>hc_smt</key><integer>$SMT</integer>
</dict>
</plist>
EOF
  echo "wrote $CONFDIR/settings.plist"
else
  echo "kept existing $CONFDIR/settings.plist"
fi

launchctl bootout system "$PLIST" 2>/dev/null || true
launchctl bootstrap system "$PLIST"
launchctl kickstart -k system/org.intelhybridcores.persist || true

echo "installed $PLIST"
echo "settings: $CONFDIR/settings.plist (edit and re-run this script to change what boots)"

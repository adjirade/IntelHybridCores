#!/usr/bin/env bash
# Install the boot-time settings applier (LaunchDaemon). Needs root; nothing here touches the kernel
# or the OpenCore config: it only writes debug.hc_* sysctls after boot.
#
# Usage: sudo tools/install-persist.sh [hc_mode] [hc_power] [hc_smt] [hc_boost]
#   e.g. sudo tools/install-persist.sh 2 "4,2" 1 2048
# hc_boost is only written when given; without it the boot argument hcboost= stays in force.
set -euo pipefail

[ "$(id -u)" -eq 0 ] || { echo "run as root: sudo $0 ..." >&2; exit 1; }

S=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
CONFDIR="/Library/Application Support/IntelHybridCores"
PLIST="/Library/LaunchDaemons/org.intelhybridcores.persist.plist"
BOOTPLIST="/Library/LaunchDaemons/org.intelhybridcores.bootlog.plist"
APPLIST="/Library/LaunchDaemons/org.intelhybridcores.apprules.plist"

MODE=${1:-2}
POWER=${2:-0}
SMT=${3:-1}
BOOST=${4:-}

for f in tools/hc-persist.sh tools/boot-log.sh tools/hc-app-rules.sh \
         install/org.intelhybridcores.persist.plist \
         install/org.intelhybridcores.bootlog.plist \
         install/org.intelhybridcores.apprules.plist; do
  [ -f "$S/$f" ] || { echo "missing $S/$f" >&2; exit 1; }
done
case "$MODE" in ''|*[!0-9]*) echo "hc_mode must be an integer" >&2; exit 2 ;; esac
case "$SMT" in 0|1) ;; *) echo "hc_smt must be 0 or 1" >&2; exit 2 ;; esac
if [ -n "$BOOST" ]; then
  case "$BOOST" in ''|*[!0-9]*) echo "hc_boost must be an integer" >&2; exit 2 ;; esac
fi

install -d -m 755 /usr/local/libexec "$CONFDIR"
install -m 755 "$S/tools/hc-persist.sh" /usr/local/libexec/hc-persist.sh
install -m 755 "$S/tools/boot-log.sh" /usr/local/libexec/hc-boot-log.sh
install -m 755 "$S/tools/hc-app-rules.sh" /usr/local/libexec/hc-app-rules.sh
install -m 644 -o root -g wheel "$S/install/org.intelhybridcores.persist.plist" "$PLIST"
install -m 644 -o root -g wheel "$S/install/org.intelhybridcores.bootlog.plist" "$BOOTPLIST"
install -m 644 -o root -g wheel "$S/install/org.intelhybridcores.apprules.plist" "$APPLIST"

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

if [ -n "$BOOST" ]; then
  PB=/usr/libexec/PlistBuddy
  if [ -n "$($PB -c 'Print:hc_boost' "$CONFDIR/settings.plist" 2>/dev/null)" ]; then
    $PB -c "Set :hc_boost $BOOST" "$CONFDIR/settings.plist"
  else
    $PB -c "Add :hc_boost integer $BOOST" "$CONFDIR/settings.plist"
  fi
  echo "settings: hc_boost=$BOOST (overrides hcboost= once the daemon runs)"
fi

if [ ! -f "$CONFDIR/app-rules.plist" ]; then
  cat >"$CONFDIR/app-rules.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>default</key><integer>2</integer>
</dict>
</plist>
EOF
  echo "wrote $CONFDIR/app-rules.plist (add <key>bundle.id</key><integer>mode</integer> entries)"
else
  echo "kept existing $CONFDIR/app-rules.plist"
fi

for p in "$PLIST" "$BOOTPLIST" "$APPLIST"; do
  launchctl bootout system "$p" 2>/dev/null || true
  launchctl bootstrap system "$p"
done
for l in bootlog persist apprules; do launchctl kickstart -k "system/org.intelhybridcores.$l" || true; done

echo "installed $PLIST, $BOOTPLIST and $APPLIST"
echo "boot log: /var/log/intelhybridcores-boots.log"
echo "settings: $CONFDIR/settings.plist (edit and re-run this script to change what boots)"
[ -n "$BOOST" ] && echo "note: hc_boost=$BOOST applied by the daemon at boot; hcboost= boot-arg still sets the value before it"

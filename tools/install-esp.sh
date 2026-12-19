#!/usr/bin/env bash
# Install the built kext into the OpenCore EFI partition. Needs root, and only because mounting the ESP
# does: nothing here edits the OpenCore config, the boot arguments or any other kext.
#
#   sudo tools/install-esp.sh [kext path] [esp device]
#     kext path   default build/IntelHybridCores.kext (or ../ihc-build/... when present)
#     esp device  default disk0s1
#
# The copy that is replaced is first saved to $HOME/esp-backup-ihc-<oldversion>-<date>/ (override the
# directory with IHC_BACKUP_DIR), and the new one is verified on the mounted volume (version, checksum)
# before the partition is unmounted again.
set -euo pipefail

S=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
KEXT=${1:-$S/build/IntelHybridCores.kext}
if [ -z "${1:-}" ] && [ ! -d "$KEXT" ]; then
  KEXT=$(cd "$S/.." && pwd)/ihc-build/IntelHybridCores.kext
fi
DEV=${2:-disk0s1}
BACKUP_ROOT=${IHC_BACKUP_DIR:-$HOME}

[ "$(id -u)" -eq 0 ] || { echo "run with sudo: mounting the ESP needs root" >&2; exit 1; }
[ -d "$KEXT" ] || { echo "no kext at $KEXT: build it first" >&2; exit 1; }
INCOMING=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$KEXT/Contents/Info.plist")

WAS_MOUNTED=1
case "$(mount | grep -c " $DEV on " || true)" in
  0) WAS_MOUNTED=0; diskutil mount "/dev/$DEV" >/dev/null ;;
esac
MP=$(diskutil info "$DEV" | awk -F: '/Mount Point/ { sub(/^[ \t]+/, "", $2); print $2 }')
[ -n "$MP" ] && [ -d "$MP/EFI/OC/Kexts" ] || { echo "no EFI/OC/Kexts on $DEV (mount point '$MP')" >&2; exit 1; }

TARGET="$MP/EFI/OC/Kexts/IntelHybridCores.kext"
if [ -d "$TARGET" ]; then
  OLD=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$TARGET/Contents/Info.plist" 2>/dev/null || echo unknown)
  BACKUP="$BACKUP_ROOT/esp-backup-ihc-$OLD-$(date +%Y%m%d-%H%M%S)"
  mkdir -p "$BACKUP_ROOT"
  cp -R "$TARGET" "$BACKUP"
  echo "backup: $BACKUP"
  rm -rf "$TARGET"
fi
cp -R "$KEXT" "$TARGET"
sync

GOT=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$TARGET/Contents/Info.plist")
[ "$GOT" = "$INCOMING" ] || { echo "version mismatch on the ESP: $GOT != $INCOMING" >&2; exit 1; }
SUM_SRC=$(shasum -a 256 "$KEXT/Contents/MacOS/IntelHybridCores" | cut -d' ' -f1)
SUM_DST=$(shasum -a 256 "$TARGET/Contents/MacOS/IntelHybridCores" | cut -d' ' -f1)
[ "$SUM_SRC" = "$SUM_DST" ] || { echo "checksum mismatch after copy" >&2; exit 1; }
COUNT=$(plutil -p "$MP/EFI/OC/config.plist" | grep -c "IntelHybridCores.kext" || true)
plutil -lint "$MP/EFI/OC/config.plist" >/dev/null

[ "$WAS_MOUNTED" = 1 ] || diskutil unmount "$MP" >/dev/null

echo "installed: IntelHybridCores $GOT on $DEV"
echo "config.plist references: $COUNT"
if [ "$COUNT" -eq 0 ]; then
  echo "WARNING: config.plist does not list IntelHybridCores.kext; add it in Kernel > Add after Lilu" >&2
fi
echo "kext checksum: $SUM_DST"
echo "boot-args are untouched; add hcprofile=/hcthermal= yourself if you want them"

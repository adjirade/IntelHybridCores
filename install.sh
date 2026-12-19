#!/bin/bash
# install.sh — install IntelHybridCores.kext into OpenCore.
#
#     sudo ./install.sh ["/Volumes/NO NAME"]
#
# The kext is copied to EFI/OC/Kexts after backing up the replacement, then the copy is verified
# (version + checksum). config.plist is backed up and checked, not modified: register the kext
# manually in Kernel > Add after Lilu if it is missing.
set -euo pipefail

die() { echo "install: $*" >&2; exit 1; }

case "${1:-}" in
    -h|--help)
        cat <<'USAGE'
Usage: sudo ./install.sh [ESP_MOUNT_POINT]

  ESP_MOUNT_POINT  mounted EFI partition (default: auto-detect /Volumes/NO NAME, /Volumes/EFI,
                   /Volumes/OPENCORE, then any mounted volume with EFI/OC/config.plist)

Build first: DEPS=/path/to/MacKernelSDK+Lilu.kext ./build.sh
USAGE
        exit 0 ;;
esac

HERE=$(cd "$(dirname "$0")" && pwd)
KEXT="$HERE/build/IntelHybridCores.kext"
[ -d "$KEXT" ] || KEXT="$HERE/IntelHybridCores.kext"
[ -d "$KEXT" ] || die "kext not found: build it first with ./build.sh (or unpack the release zip next to this script)"
[ -x "/usr/libexec/PlistBuddy" ] || die "PlistBuddy not found"

find_esp() {
    local c
    if [ -n "${1:-}" ]; then
        [ -f "$1/EFI/OC/config.plist" ] && { echo "$1"; return 0; }
        return 1
    fi
    for c in "/Volumes/NO NAME" /Volumes/EFI /Volumes/OPENCORE /Volumes/*; do
        if [ -f "$c/EFI/OC/config.plist" ]; then echo "$c"; return 0; fi
    done
    return 1
}

ESP=$(find_esp "${1:-}") || die "OpenCore ESP not found. Mount your EFI partition first, or pass its mount point: sudo ./install.sh \"/Volumes/NO NAME\""
[ -d "$ESP/EFI/OC/Kexts" ] || die "$ESP has no EFI/OC/Kexts"
[ -w "$ESP/EFI/OC/Kexts" ] || die "ESP is not writable; run with sudo: sudo ./install.sh \"$ESP\""

VERSION=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$KEXT/Contents/Info.plist" 2>/dev/null || echo unknown)
STAMP=$(date +%Y%m%d-%H%M%S)
TARGET="$ESP/EFI/OC/Kexts/IntelHybridCores.kext"
BACKUP="$HOME/esp-backup-ihc-$STAMP"
mkdir -p "$BACKUP"
chmod 700 "$BACKUP"
cp "$ESP/EFI/OC/config.plist" "$BACKUP/config.plist"
echo "backup: $BACKUP"

if [ -d "$TARGET" ]; then
    OLD=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$TARGET/Contents/Info.plist" 2>/dev/null || echo unknown)
    cp -R "$TARGET" "$BACKUP/IntelHybridCores.kext"
    echo "previous kext backed up: $BACKUP/IntelHybridCores.kext (version $OLD)"
    rm -rf "$TARGET"
fi

ditto "$KEXT" "$TARGET"
sync

GOT=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$TARGET/Contents/Info.plist" 2>/dev/null || echo unknown)
[ "$GOT" = "$VERSION" ] || die "version mismatch on the ESP: $GOT != $VERSION"
SRC_SUM=$(shasum -a 256 "$KEXT/Contents/MacOS/IntelHybridCores" | awk '{print $1}')
DST_SUM=$(shasum -a 256 "$TARGET/Contents/MacOS/IntelHybridCores" | awk '{print $1}')
[ "$SRC_SUM" = "$DST_SUM" ] || die "checksum mismatch after copy"

plutil -lint "$ESP/EFI/OC/config.plist" >/dev/null || die "config.plist failed plutil -lint"
if grep -q '"IntelHybridCores.kext"' <<< "$(plutil -p "$ESP/EFI/OC/config.plist")"; then
    echo "installed: IntelHybridCores $GOT on $ESP (config.plist entry present)"
else
    echo "WARNING: config.plist does not list IntelHybridCores.kext yet."
    echo "Add it in Kernel > Add after Lilu, then reboot."
fi
echo "kext checksum: $DST_SUM"
echo "Reboot to load the new kext."

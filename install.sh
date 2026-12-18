#!/bin/bash
# install.sh — install IntelHybridCores.kext to ESP.
set -euo pipefail
ESP=${1:-/Volumes/NO\ NAME}
HERE=$(cd "$(dirname "$0")" && pwd)
KEXT="$HERE/build/IntelHybridCores.kext"
[ -d "$KEXT" ] || KEXT="$HERE/IntelHybridCores.kext"
[ -d "$KEXT" ] || { echo "kext not found"; exit 1; }
cp -R "$KEXT" "$ESP/EFI/OC/Kexts/"
echo "Installed. Register in config.plist Kernel > Add after Lilu. Reboot."

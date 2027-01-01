#!/usr/bin/env bash
set -euo pipefail

# Deploy shim.Image, dandelion-xnu.dtb, and dandelion.payload to a Redmi 9A in Recovery (OrangeFox/TWRP).
# Usage:
#   ./scripts/deploy_recovery.sh [--reboot] [--sd]

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
OUT="${OUT_DIR:-$ROOT/out}"
ADB="${ADB:-adb}"
DO_REBOOT=0
ALSO_SD=0

for arg in "$@"; do
    case "$arg" in
        --reboot) DO_REBOOT=1 ;;
        --sd) ALSO_SD=1 ;;
        *) echo "Unknown arg: $arg" >&2; exit 1 ;;
    esac
done

for f in shim.Image dandelion-xnu.dtb dandelion.payload; do
    if [[ ! -f "$OUT/$f" ]]; then
        echo "Missing $OUT/$f — run scripts/build_payload.sh first" >&2
        exit 1
    fi
done

# Verify /cache is mounted RW on a real block device (not OrangeFox RAM tmpfs!).
"$ADB" shell '
if ! grep -q "^/dev/block/.* /cache " /proc/mounts; then
    mount -t ext4 /dev/block/by-name/cache /cache 2>/dev/null || mount -t ext4 /dev/block/mmcblk0p40 /cache 2>/dev/null || true
fi
if ! grep -qE "^/dev/block/[^ ]+ /cache [^ ]+ ([^ ]*,)?rw(,| |$)" /proc/mounts; then
    echo "ERROR: /cache is NOT mounted RW on a block device! Refusing to write to RAM tmpfs." >&2
    grep " /cache " /proc/mounts >&2 || true
    exit 1
fi
mkdir -p /cache/hakios
'
for f in shim.Image dandelion-xnu.dtb dandelion.payload; do
    "$ADB" push "$OUT/$f" "/cache/hakios/$f"
    if (( ALSO_SD )); then
        "$ADB" shell 'mkdir -p /sdcard1/hakios'
        "$ADB" push "$OUT/$f" "/sdcard1/hakios/$f"
    fi
done

"$ADB" shell 'sync'
for f in shim.Image dandelion-xnu.dtb dandelion.payload; do
    L=$(sha256sum "$OUT/$f" | awk '{print $1}')
    R=$("$ADB" shell "sha256sum /cache/hakios/$f" | awk '{print $1}')
    if [[ "$L" != "$R" ]]; then
        echo "SHA-256 mismatch for $f! local=$L remote=$R" >&2
        exit 1
    fi
    echo "OK /cache/hakios/$f ($L)"
done

if (( DO_REBOOT )); then
    "$ADB" reboot
fi

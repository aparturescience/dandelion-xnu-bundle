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

"$ADB" shell 'mkdir -p /cache/hakios'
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

#!/bin/bash
# Make an ESP FAT image with the freshly built kernel: out/dandelion-esp.img (64 MiB).
# The prebuilt image is used as the base. Nothing in prebuilt/ is changed.
# This only writes a local file. It does not run adb, fastboot, or touch any phone.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO="$HERE/xnu-kernel-mtk-helio"
KERNEL="$HERE/xnu-8796-hakios/BUILD/obj/DEVELOPMENT_ARM64_MT6765/mach.development.mt6765"
ADT="$HERE/extras/dandelion-kernel.adt"
[ -f "$KERNEL" ] || { echo "no kernel at $KERNEL: run ./build-dandelion.sh first" >&2; exit 1; }
[ -f "$ADT" ] || { echo "missing $ADT" >&2; exit 1; }
for tool in mcopy fsck.fat; do
	command -v "$tool" > /dev/null 2>&1 || { echo "missing host tool: $tool (install mtools and dosfstools)" >&2; exit 1; }
done
mkdir -p "$HERE/out"
OUT="$HERE/out/dandelion-esp.img"
cp "$REPO/prebuilt/dandelion-esp.img" "$OUT"
mcopy -o -i "$OUT" "$KERNEL" ::/EFI/UniXNU/Payloads/kernel.macho
mcopy -o -i "$OUT" "$ADT" ::/EFI/UniXNU/Payloads/kernel.macho.adt
mcopy -o -i "$OUT" "$REPO/prebuilt/unixnu.toml" ::/EFI/UniXNU/unixnu.toml
fsck.fat -n "$OUT"
echo "wrote $OUT"
ls -l "$OUT"

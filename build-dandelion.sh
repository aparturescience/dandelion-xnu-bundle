#!/bin/bash
# Build the XNU kernel for the Redmi 9A (dandelion, MT6765 / Helio G25).
# This only compiles. It does not run adb, fastboot, or touch any phone.
#
# Result: xnu-8796-hakios/BUILD/obj/DEVELOPMENT_ARM64_MT6765/mach.development.mt6765
#
# Extra arguments go to make (for example: ./build-dandelion.sh -j4).
# -k is needed: one harmless error (installing lldbmacros) ends make with code 2.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
"$HERE/bootstrap.sh"

if [ -z "${DSYMUTIL:-}" ]; then
	if [ -x /usr/lib/llvm-21/bin/dsymutil ]; then
		DSYMUTIL=/usr/lib/llvm-21/bin/dsymutil
	elif command -v dsymutil > /dev/null 2>&1; then
		DSYMUTIL=$(command -v dsymutil)
	else
		DSYMUTIL="$HERE/theos/toolchain/linux/iphone/bin/dsymutil"
	fi
fi
export DSYMUTIL
export THEOS="$HERE/theos"
export HAKIOS_DEVICES="$HERE/hakios-devices"
export MACHINE=MT6765
export XNU_SRC="$HERE/xnu-8796-hakios"

cd "$HERE/xnu-kernel-mtk-helio"
exec ./kernel/build.sh -j"$(nproc)" -k "$@"

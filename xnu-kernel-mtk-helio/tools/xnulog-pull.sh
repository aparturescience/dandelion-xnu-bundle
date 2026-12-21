#!/bin/sh
# Pull the eMMC kernel log (GPT partition "xnulog") from a phone in recovery, or Android with root,
# and decode it into a text file with tools/xnulog.py.
#   tools/xnulog-pull.sh [OUT.txt]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-xnulog.txt}
bin=${TMPDIR:-/tmp}/xnulog.bin
ADB=${ADB:-adb}
if [ -n "${ANDROID_SERIAL:-}" ]; then
	ADB="$ADB -s $ANDROID_SERIAL"
fi
pull() {
	$ADB exec-out "$1" > "$bin" 2>/dev/null || true
	[ -s "$bin" ]
}
if ! pull 'dd if=/dev/block/by-name/xnulog bs=4096 2>/dev/null'; then
	if ! pull 'su -c "dd if=/dev/block/by-name/xnulog bs=4096 2>/dev/null"'; then
		echo "xnulog-pull.sh: could not read /dev/block/by-name/xnulog (recovery or Android root needed)" >&2
		rm -f "$bin"
		exit 1
	fi
fi
python3 "$here/xnulog.py" "$bin" "$out"
rm -f "$bin"
echo "log -> $out"

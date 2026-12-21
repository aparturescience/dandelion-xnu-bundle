#!/bin/bash
# Make sure the GPT of a Redmi 9A (dandelion) has the partitions this port needs:
#   esp     4608 MiB, EFI System (only its first 64 MiB is used by the FAT image)
#   xnulog    10 MiB, at the end of esp (eMMC kernel log)
#
# Runs on the host; the phone must be in recovery with root adb (or Android with root).
# Backs up the GPT first. This script writes only the GPT; it never writes boot, esp data,
# userdata, or any other partition.
#
# Usage: tools/dandelion-partition.sh [--yes] [--backup-dir DIR] [--adb PATH] [--serial SERIAL]
# Exit codes: 0 = partitions are ready, 2 = esp was added (reboot recovery, run again), 1 = error.
set -eu

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ADB_BIN="${ADB:-adb}"
SERIAL="${ANDROID_SERIAL:-}"
ASSUME_YES=0
BACKUP_DIR=""
DISK=/dev/block/mmcblk0
PY="${PYTHON:-}"

say() { printf '%s\n' "$*"; }
die() { printf 'dandelion-partition.sh: %s\n' "$*" >&2; exit 1; }

while [ $# -gt 0 ]; do
	case "$1" in
		--yes) ASSUME_YES=1; shift ;;
		--backup-dir) [ $# -ge 2 ] || die "--backup-dir needs a path"; BACKUP_DIR=$2; shift 2 ;;
		--adb) [ $# -ge 2 ] || die "--adb needs a path"; ADB_BIN=$2; shift 2 ;;
		--serial) [ $# -ge 2 ] || die "--serial needs a value"; SERIAL=$2; shift 2 ;;
		-h|--help) sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
		*) die "unknown option: $1" ;;
	esac
done
command -v "$ADB_BIN" >/dev/null 2>&1 || [ -x "$ADB_BIN" ] || die "adb not found: $ADB_BIN"

ADB_ARGS=()
[ -n "$SERIAL" ] && ADB_ARGS=(-s "$SERIAL")
adb_raw() { MSYS2_ARG_CONV_EXCL='*' "$ADB_BIN" "${ADB_ARGS[@]}" "$@"; }
IS_MSYS=0
case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) IS_MSYS=1 ;; esac
adb_push() {
	local src=$1 dst=$2
	if [ "$IS_MSYS" = 1 ] && command -v cygpath >/dev/null 2>&1; then
		adb_raw push "$(cygpath -w "$src")" "$dst" >/dev/null
	else
		adb_raw push "$src" "$dst" >/dev/null
	fi
}
has_part() {
	adb_raw shell "[ -e /dev/block/by-name/$1 ] && echo yes" 2>/dev/null | tr -d '\r' | grep -qx yes
}

[ "$(adb_raw get-state 2>/dev/null | tr -d '\r')" = device ] || die "no adb device: connect the phone in OrangeFox recovery"
[ "$(adb_raw shell 'id -u' 2>/dev/null | tr -d '\r')" = 0 ] || die "adb shell is not root: boot OrangeFox recovery (or use a rooted Android shell)"
adb_raw shell "test -b $DISK" || die "$DISK not found: is this a Redmi 9A (dandelion)?"
TOTAL=$(adb_raw shell 'cat /sys/block/mmcblk0/size' | tr -d '\r')
echo "$TOTAL" | grep -Eq '^[0-9]+$' || die "could not read the disk size from /sys/block/mmcblk0/size"

if has_part esp && has_part xnulog; then
	say "partition layout is ready: esp and xnulog exist"
	exit 0
fi

if [ -z "$PY" ]; then
	for candidate in python3 python; do
		if command -v "$candidate" >/dev/null 2>&1 &&
		   "$candidate" -c 'import sys; sys.exit(0 if sys.version_info[0] == 3 else 1)' >/dev/null 2>&1; then
			PY=$candidate
			break
		fi
	done
fi
[ -n "$PY" ] && command -v "$PY" >/dev/null 2>&1 || die "python3 not found (needed only to edit the GPT; set PYTHON=/path/to/python3)"

if [ -z "$BACKUP_DIR" ]; then
	BACKUP_DIR="$ROOT/backup/dandelion-partition-$(date +%Y%m%d-%H%M%S)"
fi
mkdir -p "$BACKUP_DIR"

PRI="$BACKUP_DIR/gpt-primary.bin"
SEC="$BACKUP_DIR/gpt-secondary.bin"
adb_raw exec-out "dd if=$DISK bs=512 count=34 2>/dev/null" > "$PRI" || die "could not read the primary GPT"
adb_raw exec-out "dd if=$DISK bs=512 skip=$((TOTAL - 34)) count=34 2>/dev/null" > "$SEC" || die "could not read the backup GPT"
[ "$(wc -c < "$PRI" | tr -d ' ')" = 17408 ] || die "primary GPT backup has the wrong size"
[ "$(wc -c < "$SEC" | tr -d ' ')" = 17408 ] || die "backup GPT has the wrong size"
say "GPT saved in $BACKUP_DIR"

if ! has_part esp; then
	say "adding esp (4608 MiB, EFI System) in the largest free gap (the 4.5 GiB free area)"
	"$PY" "$ROOT/tools/gpt-add-part.py" "$PRI" "$SEC" "$TOTAL" --name esp --type esp --mib 4608 --free ||
		die "could not make the new GPT; nothing was written to the phone"
	WRITE_REBOOT=1
else
	say "adding xnulog (10 MiB) at the end of esp"
	"$PY" "$ROOT/tools/gpt-add-part.py" "$PRI" "$SEC" "$TOTAL" --name xnulog --type linux --mib 10 --shrink esp ||
		die "could not make the new GPT; nothing was written to the phone"
	WRITE_REBOOT=0
fi

if [ "$ASSUME_YES" != 1 ]; then
	printf 'Write the new GPT to %s? Type yes to continue: ' "$DISK"
	read -r answer || answer=
	[ "$answer" = yes ] || die "cancelled; original GPT is in $BACKUP_DIR"
fi

REMOTE_P=/tmp/dandelion-gpt-primary.new
REMOTE_S=/tmp/dandelion-gpt-secondary.new
adb_push "$PRI.new" "$REMOTE_P" || die "adb push failed"
adb_push "$SEC.new" "$REMOTE_S" || die "adb push failed"
adb_raw shell "dd if=$REMOTE_P of=$DISK bs=512 seek=0 2>/dev/null && dd if=$REMOTE_S of=$DISK bs=512 seek=$((TOTAL - 34)) 2>/dev/null && sync && rm -f $REMOTE_P $REMOTE_S" ||
	die "could not write the GPT; original GPT is in $BACKUP_DIR"
adb_raw exec-out "dd if=$DISK bs=512 count=34 2>/dev/null" > "$BACKUP_DIR/gpt-primary-readback.bin"
adb_raw exec-out "dd if=$DISK bs=512 skip=$((TOTAL - 34)) count=34 2>/dev/null" > "$BACKUP_DIR/gpt-secondary-readback.bin"
cmp -s "$PRI.new" "$BACKUP_DIR/gpt-primary-readback.bin" || die "primary GPT readback mismatch; original GPT is in $BACKUP_DIR"
cmp -s "$SEC.new" "$BACKUP_DIR/gpt-secondary-readback.bin" || die "backup GPT readback mismatch; original GPT is in $BACKUP_DIR"
say "new GPT written and read back OK"
adb_raw shell "blockdev --rereadpt $DISK 2>/dev/null || true" || true

if [ "$WRITE_REBOOT" = 1 ]; then
	say "esp was added. Reboot into recovery (the new block device appears after reboot), then run setup again."
	exit 2
fi
say "xnulog was added. It becomes visible after the phone reboots."
exit 0

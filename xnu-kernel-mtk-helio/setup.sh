#!/bin/bash
# Set up a Xiaomi Redmi 9A (dandelion, MT6765) to boot XNU from its eMMC.
#
# Writes, through adb (phone in OrangeFox recovery with a root shell, or rooted Android):
#   boot      prebuilt/boot-uefi.img (the 64 MiB boot partition; UEFI + UniXNU loader)
#   esp       first 64 MiB of the 4.5 GiB esp partition (FAT image with kernel.macho, ADT, config)
#   userdata  start of the partition: local userland/system.apfs (2.4 GiB APFS root image)
#   GPT       adds xnulog (10 MiB at the end of esp) when it is missing
#
# Backs up boot, the first 64 MiB of esp, and the GPT into backup/setup-<time>/.
# It does not back up Android userdata: the APFS image overwrites its start, so Android data
# on this phone is lost.
#
# Usage: ./setup.sh [--yes] [--system PATH] [--boot PATH] [--esp PATH] [--adb PATH] [--serial SERIAL]
#   --yes         do not ask for confirmation (the phone is still wiped)
#   --system PATH system.apfs image (default: userland/system.apfs, or $SYSTEM_APFS)
#   --boot PATH   boot image (default: prebuilt/boot-uefi.img)
#   --esp PATH    64 MiB FAT ESP image (default: prebuilt/dandelion-esp.img)
#   --adb PATH    adb program (default: $ADB or adb in PATH)
#   --serial S    adb serial number (default: $ANDROID_SERIAL, or the only phone)
set -eu

ROOT="$(cd "$(dirname "$0")" && pwd)"
YES=0
SYSTEM="${SYSTEM_APFS:-$ROOT/userland/system.apfs}"
BOOT_IMG="${BOOT_IMG:-$ROOT/prebuilt/boot-uefi.img}"
ESP_IMG="${ESP_IMG:-$ROOT/prebuilt/dandelion-esp.img}"
ADB_BIN="${ADB:-adb}"
SERIAL="${ANDROID_SERIAL:-}"
CHUNK_MB=64
DISK=/dev/block/mmcblk0
BOOT_PART_BYTES=67108864

say() { printf '%s\n' "$*"; }
die() { printf 'setup.sh: %s\n' "$*" >&2; exit 1; }

usage() { sed -n '2,24p' "$0" | sed 's/^# \{0,1\}//'; }

while [ $# -gt 0 ]; do
	case "$1" in
		--yes) YES=1; shift ;;
		--system) [ $# -ge 2 ] || die "--system needs a path"; SYSTEM=$2; shift 2 ;;
		--boot) [ $# -ge 2 ] || die "--boot needs a path"; BOOT_IMG=$2; shift 2 ;;
		--esp) [ $# -ge 2 ] || die "--esp needs a path"; ESP_IMG=$2; shift 2 ;;
		--adb) [ $# -ge 2 ] || die "--adb needs a path"; ADB_BIN=$2; shift 2 ;;
		--serial) [ $# -ge 2 ] || die "--serial needs a value"; SERIAL=$2; shift 2 ;;
		-h|--help) usage; exit 0 ;;
		*) die "unknown option: $1 (try --help)" ;;
	esac
done

[ -f "$BOOT_IMG" ] || die "boot image not found: $BOOT_IMG"
[ -f "$ESP_IMG" ] || die "ESP image not found: $ESP_IMG"
if [ ! -f "$SYSTEM" ]; then
	cat >&2 <<EOF
setup.sh: system image not found: $SYSTEM
Put userland/system.apfs here, or pass --system PATH (or set SYSTEM_APFS).
To build it from a fresh clone, follow docs/building.md:
  system/fetch.sh
  userland/build.sh
EOF
	exit 1
fi
command -v "$ADB_BIN" >/dev/null 2>&1 || [ -x "$ADB_BIN" ] || die "adb not found: $ADB_BIN (set ADB=/path/to/adb or pass --adb)"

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
sha256_file() {
	if command -v sha256sum >/dev/null 2>&1; then
		sha256sum "$1" | awk '{print $1}'
	else
		shasum -a 256 "$1" | awk '{print $1}'
	fi
}
sha256_stream() {
	if command -v sha256sum >/dev/null 2>&1; then
		sha256sum | awk '{print $1}'
	else
		shasum -a 256 | awk '{print $1}'
	fi
}

[ "$(adb_raw get-state 2>/dev/null | tr -d '\r')" = device ] || die "no adb device: connect the phone in OrangeFox recovery"
[ "$(adb_raw shell 'id -u' 2>/dev/null | tr -d '\r')" = 0 ] || die "adb shell is not root: boot OrangeFox recovery (or use a rooted Android shell)"
adb_raw shell "test -b $DISK && test -e /dev/block/by-name/boot && test -e /dev/block/by-name/esp" ||
	die "expected block devices not found: is this a Redmi 9A (dandelion) in recovery?"
say "adb device: $(adb_raw get-serialno 2>/dev/null | tr -d '\r')"

BOOT_SIZE=$(wc -c < "$BOOT_IMG" | tr -d ' ')
ESP_SIZE=$(wc -c < "$ESP_IMG" | tr -d ' ')
SYS_SIZE=$(wc -c < "$SYSTEM" | tr -d ' ')
[ "$(head -c 8 "$BOOT_IMG")" = "ANDROID!" ] || die "$BOOT_IMG is not an Android boot image (ANDROID! magic missing); never write a raw Mach-O to boot"
[ "$BOOT_SIZE" -le "$BOOT_PART_BYTES" ] || die "$BOOT_IMG is larger than the 64 MiB boot partition"
[ "$ESP_SIZE" -le 67108864 ] || die "$ESP_IMG is larger than 64 MiB (the used start of esp)"
[ "$SYS_SIZE" -gt 4096 ] || die "$SYSTEM is too small"
[ "$(dd if="$SYSTEM" bs=1 skip=32 count=4 2>/dev/null)" = NXSB ] || die "$SYSTEM does not start with an APFS container (NXSB at offset 32)"
for n in "$BOOT_SIZE" "$ESP_SIZE" "$SYS_SIZE"; do
	[ $((n % 4096)) -eq 0 ] || die "image size $n is not a multiple of 4096 bytes"
done

if [ "$YES" != 1 ]; then
	say "This will overwrite:"
	say "  boot      $BOOT_IMG ($BOOT_SIZE bytes)"
	say "  esp       first $ESP_SIZE bytes of the esp partition ($ESP_IMG)"
	say "  userdata  first $SYS_SIZE bytes of userdata ($SYSTEM)"
	say "  GPT       adds xnulog at the end of esp when it is missing"
	say "Android data on userdata is lost. Backups go to backup/setup-<time>/."
	printf "Type WIPE to continue: "
	read -r answer || answer=
	[ "$answer" = WIPE ] || die "cancelled"
fi

STAMP=$(date +%Y%m%d-%H%M%S)
BACKUP="$ROOT/backup/setup-$STAMP"
mkdir -p "$BACKUP"
say "backup directory: $BACKUP"

# 1. Partition table: make sure esp and xnulog exist.
PART_ARGS=(--yes --backup-dir "$BACKUP" --adb "$ADB_BIN")
[ -n "$SERIAL" ] && PART_ARGS+=(--serial "$SERIAL")
set +e
"$ROOT/tools/dandelion-partition.sh" "${PART_ARGS[@]}"
RC=$?
set -e
if [ "$RC" = 2 ]; then
	say "The esp partition was added. Reboot into recovery, then run ./setup.sh again."
	exit 2
elif [ "$RC" != 0 ]; then
	die "partition setup failed (see above); original GPT is in $BACKUP"
fi

# 2. Back up boot and the first 64 MiB of esp, then write the prebuilt images.
pull_region() { # part label out-file bytes
	adb_raw exec-out "dd if=/dev/block/by-name/$1 bs=4096 count=$(( $4 / 4096 )) 2>/dev/null" > "$3" ||
		die "could not read $1 for backup"
	[ "$(wc -c < "$3" | tr -d ' ')" = "$4" ] || die "short backup read from $1"
}
pull_region boot boot "$BACKUP/boot.img" "$BOOT_PART_BYTES"
pull_region esp esp-head-64m.img "$BACKUP/esp-head-64m.img" "$ESP_SIZE"
say "backed up boot and the start of esp"

write_part() { # part local-file label
	local part=$1 src=$2 label=$3 size blocks remote got want
	size=$(wc -c < "$src" | tr -d ' '); blocks=$((size / 4096))
	remote="/tmp/dandelion-$part.img"
	adb_push "$src" "$remote" || die "adb push failed for $label"
	adb_raw shell "dd if=$remote of=/dev/block/by-name/$part bs=4096 2>/dev/null && sync; rm -f $remote" ||
		die "write failed for $label"
	got=$(adb_raw exec-out "dd if=/dev/block/by-name/$part bs=4096 count=$blocks 2>/dev/null" | sha256_stream)
	want=$(sha256_file "$src")
	[ "$got" = "$want" ] || die "readback mismatch for $label (wanted $want, got $got); backups are in $BACKUP"
	say "  $label: written and verified ($size bytes, sha256 $want)"
}
say "writing boot and esp"
write_part boot "$BOOT_IMG" boot
write_part esp "$ESP_IMG" esp

# 3. userdata: write userland/system.apfs at the start in 64 MiB chunks.
first_phone="$BACKUP/userdata-first-4k.bin"
first_host="$BACKUP/system-first-4k.bin"
adb_raw exec-out "dd if=/dev/block/by-name/userdata bs=4096 count=1 2>/dev/null" > "$first_phone"
dd if="$SYSTEM" bs=4096 count=1 of="$first_host" 2>/dev/null
if cmp -s "$first_phone" "$first_host"; then
	say "userdata already has the same APFS superblock; skipping the system image write"
else
	blocks=$((SYS_SIZE / 4096))
	chunk_bytes=$((CHUNK_MB * 1024 * 1024))
	total_chunks=$(( (SYS_SIZE + chunk_bytes - 1) / chunk_bytes ))
	tmp="$ROOT/backup/.system-chunk.bin"
	say "writing userdata: $SYS_SIZE bytes in $total_chunks chunks of $CHUNK_MB MiB"
	i=0
	offset=0
	while [ "$offset" -lt "$SYS_SIZE" ]; do
		i=$((i + 1))
		left=$((SYS_SIZE - offset))
		this_bytes=$chunk_bytes
		[ "$this_bytes" -le "$left" ] || this_bytes=$left
		dd if="$SYSTEM" bs=1M skip=$((offset / 1048576)) count=$CHUNK_MB of="$tmp" 2>/dev/null
		if [ "$(wc -c < "$tmp" | tr -d ' ')" != "$this_bytes" ]; then
			dd if="$SYSTEM" bs=4096 skip=$((offset / 4096)) count=$((this_bytes / 4096)) of="$tmp" 2>/dev/null
		fi
		remote=/tmp/dandelion-userdata-chunk.bin
		adb_push "$tmp" "$remote" || die "adb push failed for userdata chunk $i"
		adb_raw shell "dd if=$remote of=/dev/block/by-name/userdata bs=4096 seek=$((offset / 4096)) conv=notrunc 2>/dev/null && rm -f $remote" ||
			die "write failed for userdata chunk $i"
		rm -f "$tmp"
		say "  userdata chunk $i/$total_chunks"
		offset=$((offset + this_bytes))
	done
	adb_raw shell "sync" || true
	say "verifying userdata (reading $SYS_SIZE bytes back)"
	got=$(adb_raw exec-out "dd if=/dev/block/by-name/userdata bs=4096 count=$blocks 2>/dev/null" | sha256_stream)
	want=$(sha256_file "$SYSTEM")
	[ "$got" = "$want" ] || die "userdata readback mismatch (wanted $want, got $got)"
	say "  userdata: written and verified (sha256 $want)"
fi

printf '%s\n' "$BACKUP" > "$ROOT/backup/latest-setup.txt"
say "done. rebooting..."
adb_raw reboot >/dev/null 2>&1 || true
say "The phone should now boot XNU. To read the kernel log later, boot recovery and run tools/xnulog-pull.sh."

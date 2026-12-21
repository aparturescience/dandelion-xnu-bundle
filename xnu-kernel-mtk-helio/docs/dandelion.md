# Redmi 9A (dandelion) XNU port

Xiaomi Redmi 9A (M2006C3LC, `dandelion`) uses a MediaTek Helio G25 (MT6762G / MT6765): eight
Cortex-A53 cores, 2 GB of RAM and a 720 x 1600 panel. This port starts XNU 8796 (Darwin 22.5.0)
from the phone's eMMC and reaches the home screen.

## Status

- Boots to the home screen. The current prebuilt ESP image contains the kernel with the
  `fb_zero` zero-copy display path and its log messages; it booted to the home screen on the
  test phone.
- Working: eight cores (`cpus=8`), MT6357 keys and cpufreq (`mtk_cpufreq=2`), NT36525B touch
  (`touch-nt36525b`), eMMC root, software framebuffer (`fbscale=2`, `fb_filter=0`, `fb_threads=4`,
  `fb_zero=1`) and the eMMC kernel log (`xnulog`).
- Not part of this port: the PowerVR GE8320 GPU, Wi-Fi, Bluetooth, camera, sound, sensors and
  modem. See [powervr-porting.md](powervr-porting.md) for the GPU notes.

## How it boots

```
LK -> boot (boot-uefi.img)
   -> Mu-Silicium UEFI + UniXNU
      -> reads the FAT filesystem in the first 64 MiB of the GPT partition esp
         -> EFI/UniXNU/unixnu.toml
         -> EFI/UniXNU/Payloads/kernel.macho + kernel.macho.adt
            -> XNU
               -> root APFS volume at the start of userdata (system.apfs)
               -> embedded small root.apfs as /dev/md1, mounted at /hakios
```

The kernel image carries the small root image (`userland/root.apfs`, about 4 MB) as an embedded
`/dev/md1`. The larger system APFS image (`userland/system.apfs`, about 2.4 GB) must be on the
phone: the kernel reads it from the GPT partition named `userdata` because the boot arguments
include `emmc_root=1 emmc_partition=userdata`.

## eMMC layout

The phone's GPT has 61,071,360 sectors of 512 bytes. These entries are used by this port:

| GPT name | Sectors | Size | Use |
| --- | --- | --- | --- |
| `boot` | 2,855,936..2,987,007 | 64 MiB | `boot-uefi.img` (UEFI + UniXNU) |
| `esp` | 3,047,424..12,464,127 | 4608 MiB (EFI System) | first 64 MiB is the FAT image; the tail holds `xnulog` |
| `xnulog` | 12,464,128..12,484,607 | 10 MiB | eMMC kernel log ring |
| `userdata` | 34,357,248..60,950,494 | about 12.7 GiB | start holds `system.apfs`; Android data is not preserved |

`esp` is a 4.5 GiB partition, but only its first 64 MiB is formatted as FAT. The rest is unused
except for the 10 MiB `xnulog` partition at the end.

## One-command setup

`setup.sh` prepares the phone to boot XNU. It needs:

- An unlocked bootloader and the phone in OrangeFox recovery, with a root adb shell (`id -u` is 0).
- `adb` on the host. If it is not in `PATH`, set `ADB=/path/to/adb` or pass `--adb PATH`.
- Python 3 only when the GPT needs a new partition (`esp` or `xnulog` is missing). The script
  tries `python3` then `python`; set `PYTHON=/path/to/python3` to choose one.
- The prebuilt files in `prebuilt/` (`boot-uefi.img`, `dandelion-esp.img`, `unixnu.toml`).
- A local `userland/system.apfs` (about 2.4 GB). It is not stored in git because it is larger than
  GitHub's file limit and contains the system's files. Use an existing copy with `--system PATH`
  (or `SYSTEM_APFS`), or build it as described in [building.md](building.md):
  `system/fetch.sh` then `userland/build.sh`.

Run from this repository:

```sh
ADB=/path/to/adb ./setup.sh
```

For a non-interactive run (still overwrites the phone):

```sh
ADB=/path/to/adb ./setup.sh --yes
```

Options:

| Option | Effect |
| --- | --- |
| `--yes` | Do not ask for confirmation. The phone is wiped the same way. |
| `--system PATH` | Use this `system.apfs`. |
| `--boot PATH` | Use this boot image instead of `prebuilt/boot-uefi.img`. |
| `--esp PATH` | Use this 64 MiB ESP image instead of `prebuilt/dandelion-esp.img`. |
| `--adb PATH` | Use this adb program. |
| `--serial S` | Select one adb device. |

What `setup.sh` does:

1. Checks that the adb shell is root and that the dandelion block devices exist.
2. Makes a backup in `backup/setup-<time>/`: the primary and backup GPT, the `boot` partition and
   the first 64 MiB of `esp`.
3. Calls `tools/dandelion-partition.sh`. It adds `esp` (4608 MiB, EFI System) if missing and
   `xnulog` (10 MiB at the end of `esp`) if missing. If `esp` is newly added, reboot into recovery
   and run `./setup.sh` again.
4. Writes `prebuilt/boot-uefi.img` to `/dev/block/by-name/boot` and verifies the SHA-256 readback.
5. Writes `prebuilt/dandelion-esp.img` to the first 64 MiB of `/dev/block/by-name/esp` and verifies
   the SHA-256 readback.
6. Writes `userland/system.apfs` to the start of `/dev/block/by-name/userdata` in 64 MiB chunks
   and verifies the full SHA-256 readback. If the first 4096 bytes already match, it skips this
   write.
7. Reboots the phone.

**Warning:** step 6 overwrites the start of `userdata`, so Android apps and their data are lost.
The script does not back up `userdata`. Keep a stock firmware package and a way to enter fastboot
before running it.

Never write `kernel.macho` directly to `boot`: `boot` must stay an Android boot image
(`ANDROID!` magic). The kernel is loaded by UniXNU from `esp`.

## Partition scripts

### `tools/dandelion-partition.sh`

Ensures the GPT has `esp` and `xnulog`. It works on the phone through a root adb shell and only
writes the GPT sectors. It always saves the old primary and backup GPT first.

```sh
ADB=/path/to/adb tools/dandelion-partition.sh
ADB=/path/to/adb tools/dandelion-partition.sh --yes
```

Exit codes: `0` means both partitions exist; `2` means `esp` was added and the phone must reboot
to recovery before running it again; `1` is an error.

### `tools/gpt-add-part.py`

A host-only editor for dumps of the primary and backup GPT. It never writes to a phone. It can add
a partition from a free aligned gap (`--free`) or shrink another partition (`--shrink PART`), and
supports `--type linux`, `--type esp` or `--type apfs`.

Examples:

```sh
# Add the 4608 MiB EFI System partition in the free 4.5 GiB area (first install).
tools/gpt-add-part.py gpt-primary.bin gpt-secondary.bin 61071360 \
    --name esp --type esp --mib 4608 --free

# Add the 10 MiB log partition at the end of esp.
tools/gpt-add-part.py gpt-primary.bin gpt-secondary.bin 61071360 \
    --name xnulog --type linux --mib 10 --shrink esp
```

The phone's GPT is at the start of `/dev/block/mmcblk0` (34 sectors: MBR, header, 32-sector
entry array) and at the end of the disk (the last 34 sectors: entry array and header). To edit
the GPT by hand, dump those two 17 KiB regions, run `gpt-add-part.py`, check the printed ranges
and the `.new` files, then write them back with `dd` from recovery. A reboot is required before
new block devices appear in `/dev/block/by-name/`.

### Backup and restore

Each run of `setup.sh` stores backups under `backup/setup-<time>/` (ignored by git):

- `gpt-primary.bin`, `gpt-secondary.bin`: the GPT before any change.
- `boot.img`: the 64 MiB `boot` partition before the write.
- `esp-head-64m.img`: the first 64 MiB of `esp` before the write.
- `gpt-primary-readback.bin`, `gpt-secondary-readback.bin`: readback after a GPT change.

To restore the GPT from recovery (replace `TOTAL` with `/sys/block/mmcblk0/size`):

```sh
adb push backup/setup-<time>/gpt-primary.bin /tmp/gpt-p.bin
adb push backup/setup-<time>/gpt-secondary.bin /tmp/gpt-s.bin
adb shell 'dd if=/tmp/gpt-p.bin of=/dev/block/mmcblk0 bs=512 seek=0 && \
           dd if=/tmp/gpt-s.bin of=/dev/block/mmcblk0 bs=512 seek=$((TOTAL - 34)) && sync'
```

To restore `boot`, push `boot.img` to `/tmp/boot.img` and run
`dd if=/tmp/boot.img of=/dev/block/by-name/boot bs=4096`. To restore the ESP start, push
`esp-head-64m.img` and run `dd if=/tmp/esp-head-64m.img of=/dev/block/by-name/esp bs=4096`.
Then run `sync` and reboot to recovery.

## Build from source

The board description is `devices/dandelion/board.toml`; the SoC description is `soc/mt6765.toml`.
The kernel build uses the usual dependencies from [building.md](building.md) (`kernel/deps/setup.sh`)
and the local Android/host tools.

```sh
cd xnu-kernel-mtk-helio
THEOS=$HOME/theos HAKIOS_DEVICES=$HOME/hakios-devices MACHINE=MT6765 \
  DSYMUTIL=/usr/lib/llvm-21/bin/dsymutil ./kernel/build.sh
```

The Mach-O output is
`../xnu-8796-hakios/BUILD/obj/DEVELOPMENT_ARM64_MT6765/mach.development.mt6765`.

Note: `kernel/patches/0003-iokit.patch` embeds `userland/root.apfs` with the relative path
`../xnu-kernel-mtk-helio/userland/root.apfs`. Keep the repository directory named
`xnu-kernel-mtk-helio`, or change that path in the patch to your checkout before building.
`userland/root.apfs` is built by `userland/build.sh` and must exist before the kernel build.

To rebuild the small FAT ESP image after a kernel build (mtools is needed):

```sh
cp prebuilt/dandelion-esp.img /tmp/dandelion-esp-new.img
mcopy -o -i /tmp/dandelion-esp-new.img kernel.macho ::/EFI/UniXNU/Payloads/kernel.macho
mcopy -o -i /tmp/dandelion-esp-new.img kernel.macho.adt ::/EFI/UniXNU/Payloads/kernel.macho.adt
mcopy -o -i /tmp/dandelion-esp-new.img prebuilt/unixnu.toml ::/EFI/UniXNU/unixnu.toml
fsck.fat -n /tmp/dandelion-esp-new.img
```

The FAT image must stay at or below 64 MiB. The current boot arguments in `prebuilt/unixnu.toml`
are the tested set: `cpus=8`, `fbscale=2`, `fb_filter=0`, `fb_threads=4`, `mtk_cpufreq=2`,
`fb_zero=1`, `emmc_root=1`, `emmc_partition=userdata`. Keep `cpus=8`. Do not use `fbfit=3` with
`fbscale=1`: that combination produced a black screen. Keep `emmc_root=1 emmc_partition=userdata`
beside `rd=md0` so the APFS root on `userdata` is mounted.

## Kernel log

The kernel writes its console log to the `xnulog` partition. To read it, boot recovery and run:

```sh
ADB=/path/to/adb tools/xnulog-pull.sh xnulog.txt
```

See [emmc-log.md](emmc-log.md) for the format and manual `dd` commands.

## Prebuilt files

`prebuilt/` contains:

- `boot-uefi.img`: the 63.9 MB Android boot image with Mu-Silicium UEFI and UniXNU.
- `dandelion-esp.img`: the 64 MiB FAT image with the current `kernel.macho`, `kernel.macho.adt`
  and `unixnu.toml`.
- `unixnu.toml`: the UniXNU configuration stored in the image (for reference or repacking).
- `SHA256SUMS`: checksums of those files.

`userland/system.apfs` is not included. It must come from the local build or another local copy.

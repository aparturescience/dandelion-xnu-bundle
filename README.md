# Redmi 9A (dandelion) XNU kernel bundle

One folder with every source and tool needed to compile the XNU 8796 kernel for the
Xiaomi Redmi 9A (dandelion, MT6765 / Helio G25) on Linux / WSL. The kernel built from
these files is the one that booted to the home screen.

The originals in `~` (`~/xnu-kernel-mtk-helio`, `~/xnu-8796-hakios`, `~/theos`,
`~/hakios-devices`) were only read, never changed.

## Contents

| Path | What it is |
| --- | --- |
| `xnu-kernel-mtk-helio/` | The project: `kernel/overlay`, `kernel/patches`, build scripts, `kernel/deps` (already prepared), `userland/root.apfs`, `prebuilt/` (boot image, ESP image, `unixnu.toml`), docs, tools. |
| `theos/` | Theos SDK `iPhoneOS16.5.sdk` and Linux cctools (`ld64`) that the kernel build calls. |
| `hakios-devices/` | Board package (`dandelion/board.toml`). |
| `meta/xnu-8796-hakios-git/` | Git data of the assembled XNU source tree. `bootstrap.sh` restores it to `xnu-8796-hakios/`. |
| `extras/dandelion-kernel.adt` | Device tree blob for the ESP image (taken from `prebuilt/dandelion-esp.img`). |
| `bootstrap.sh` | Restores `xnu-8796-hakios/` from `meta/`. |
| `build-dandelion.sh` | Builds the kernel. Changes local files only. Does not use adb or fastboot. |
| `repack-esp.sh` | Writes `out/dandelion-esp.img` with the new kernel. Does not flash. |

Symlinks in `kernel/deps` point to `../theos` with relative paths, so this folder works
from any path. The folder name `xnu-kernel-mtk-helio` and the sibling `xnu-8796-hakios`
must stay as they are: patch `0003-iokit.patch` embeds `../xnu-kernel-mtk-helio/userland/root.apfs`.

## Host tools needed (Linux / WSL, Ubuntu)

`clang` (21), `dsymutil`, `flex`, `bison`, `m4`, `make`, `git`, `python3`, `rsync`.
For `repack-esp.sh` only: `mcopy` (mtools) and `fsck.fat` (dosfstools).
No network is needed to build the kernel.

## Build

```sh
cd ~/dandelion-xnu-bundle
./build-dandelion.sh
```

After a fresh `git clone`, run `./bootstrap.sh` once first (the build script does it
for you). The same build with the original environment variables:

```sh
cd xnu-kernel-mtk-helio
THEOS="$PWD/../theos" HAKIOS_DEVICES="$PWD/../hakios-devices" MACHINE=MT6765 \
  DSYMUTIL=/usr/lib/llvm-21/bin/dsymutil ./kernel/build.sh -j8 -k
```

Output:

```
xnu-8796-hakios/BUILD/obj/DEVELOPMENT_ARM64_MT6765/mach.development.mt6765
```

`-k` is needed. One harmless error (installing lldbmacros) ends `make` with code 2.

Tested: `./build-dandelion.sh` completed in this bundle (WSL Ubuntu, 4 cores) and wrote
`mach.development.mt6765` (19,342,480 bytes, Mach-O 64-bit arm64).

### One path fix in this bundle copy

In the original repository, `kernel/patches/0003-iokit.patch` embeds `root.apfs` with
`../xnu-kernel-mtk-helio/userland/root.apfs`. The compiler runs inside
`BUILD/obj/DEVELOPMENT_ARM64_MT6765/iokit/DEVELOPMENT`, so that path does not resolve and the
build stops at `IOKitBSDInit.cpo` ("Could not find incbin file"). The copy of this patch in the
bundle uses `../../../../../../xnu-kernel-mtk-helio/userland/root.apfs`, which resolves to the
same file from the object directory. The original folder was not changed.

## Make the ESP image (optional)

```sh
./repack-esp.sh
```

This writes `out/dandelion-esp.img` (64 MiB FAT, <= 64 MiB) with the new
`kernel.macho`, `kernel.macho.adt` and `prebuilt/unixnu.toml`. Nothing is flashed.

## Boot rules for the phone (from the tested port)

- Never write a raw XNU Mach-O to the `boot` partition. The kernel is loaded by UniXNU from `esp`.
- Boot arguments in `prebuilt/unixnu.toml` are the tested set. Keep `cpus=8`, `fbscale=2`,
  `fb_filter=0`, `fb_threads=4`, `fb_zero=1`, `mtk_cpufreq=2`, `emmc_root=1`, `emmc_partition=userdata`, `rd=md0`.
- Do not use `fbfit=3` with `fbscale=1` (black screen).

## NOT in this folder (too large for GitHub)

- `userland/system.apfs` (about 2.3 GiB): the system APFS image that the phone boots to
  the home screen. It is **not needed to compile the kernel**. `userland/root.apfs` (4 MiB)
  is here and is embedded in the kernel. For a fresh copy of `system.apfs`, copy
  `~/xnu-kernel-mtk-helio/userland/system.apfs` to `xnu-kernel-mtk-helio/userland/system.apfs`,
  or build it with `system/fetch.sh` then `userland/build.sh` (needs network and about 13 GB
  for `system/`).
- `xnu-kernel-mtk-helio/system/` (13 GiB, fetched Apple system files for `system.apfs`).
- `xnu-kernel-mtk-helio/backup/` (phone backup images).
- `mu-silicium/` UEFI source tree (5.7 GiB). The ready boot image is in
  `xnu-kernel-mtk-helio/prebuilt/boot-uefi.img`.
- `xnu-8796-hakios/BUILD/` (old object files). The build makes it again.

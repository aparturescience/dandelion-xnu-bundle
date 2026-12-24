# ios-dandelion

**Apple's iOS 16 running on a Redmi 9A.**

This project ports Apple's open-source XNU kernel (xnu-8796, the iOS 16 generation) to the Xiaomi Redmi 9A (`dandelion`, MediaTek Helio G25 / MT6762G / MT6765). On top of it runs the **unmodified iOS 16.5 (20F66) userland of the iPhone X**: launchd, the system daemons, backboardd, SpringBoard and the stock apps.

As of **2026-12-21** the kernel boots to the **iOS home screen** (the first boot takes about 24 minutes on the Apple logo). The touchscreen and hardware buttons work. Rendering runs entirely on the CPU; there is no GPU driver.

This repository is a self-contained build bundle for the port: the kernel overlay and patches, the assembled XNU tree data, the iPhoneOS 16.5 SDK and Linux cctools, the dandelion board package, prebuilt boot/ESP images, and scripts to build the kernel, repack the ESP and read the phone's kernel log.

> Experimental bring-up, not a usable phone OS. Many things are missing or stubbed (see below), and Apple's security model is mostly switched off. It installs into the `userdata` partition and so **erases Android's user data**. `setup.sh` also writes `boot`, the first 64 MiB of `esp`, and the GPT (adding `esp` and `xnulog`).

## What works

| Area | State |
| --- | --- |
| Boot | Stock Redmi 9A bootloader/LK → `boot` partition (`boot-uefi.img`: Mu-Silicium UEFI + UniXNU) → XNU loaded from the FAT image in the first 64 MiB of `esp`. The kernel is never written raw to `boot` |
| CPU | All 8 Cortex-A53 cores via PSCI (`cpus=8`), 16K pages, GICv3 interrupts, 13 MHz arch timer, MT6357 cpufreq (`mtk_cpufreq=2`) |
| Memory | 2 GB RAM (640 MB Useable) |
| Storage | eMMC host (MSDC0); the iOS root is a read-only APFS image (`system.apfs`) at the start of `userdata`; the small embedded `root.apfs` is `/dev/md1`, mounted on `/hakios` |
| iOS userland | Real iPhone X iOS 16.5 (20F66) root filesystem, OS/App cryptexes and dyld shared cache; launchd and the system daemons run |
| Display | Software framebuffer with zero-copy OVL0 scanout (`fb_zero=1`, `fbscale=2`, `fb_filter=0`, `fb_threads=4`) on the 720×1600 panel; CoreAnimation renders in software |
| GUI | backboardd, SpringBoard, lock screen and home screen |
| Touch | Novatek NT36525B on SPI3 with HELITAI panel firmware embedded in the kernel; delivered as HID digitizer events |
| Buttons | MT6357 top-status power/home keys and keypad-matrix volume keys |
| Kernel log | Persistent 10 MiB `xnulog` partition on eMMC; survives reboot and is read from recovery |
| Device identity | iPhone X iOS 16.5 userland; the phone currently reports itself as an iPod |

## What does not work (yet)

- **GPU:** the PowerVR GE8320 is not started; there is no GPU driver. Everything is drawn by the CPU.
- **No Wi-Fi, Bluetooth, cellular/modem, audio, camera, sensors or SEP.** Those parts are not in this port; daemons for them may start and fail.
- **Read-only root:** the APFS image on `userdata` is read-only. The only eMMC writes the kernel makes are the kernel log in `xnulog`.
- **Few apps:** the image has only what is on the system volume. There is no App Store and no Apple ID.
- **Device identity:** the phone currently identifies itself as an iPod instead of an iPhone X (`iPhone10,3`). The iPhone X system image still boots and runs.
- **Slow first boot:** about 24 minutes on the Apple logo.
- **Security is off:** permissive code signing (AMFI) and sandbox policies, a stub AppleKeyStore, and no data protection. Do not put anything personal on it.

## How it boots

```
LK (stock Redmi 9A bootloader, unlocked)
  -> boot partition: boot-uefi.img (Mu-Silicium UEFI + UniXNU)
     -> FAT filesystem in the first 64 MiB of the GPT partition esp
        -> EFI/UniXNU/unixnu.toml
        -> EFI/UniXNU/Payloads/kernel.macho + kernel.macho.adt
           -> XNU -> eMMC (MSDC0) -> read-only APFS root at the start of userdata (system.apfs)
              -> embedded root.apfs as /dev/md1, mounted at /hakios
              -> dyld + shared cache -> launchd -> daemons -> backboardd + SpringBoard
```

The eMMC layout used by the port:

| GPT name | Size | Use |
| --- | --- | --- |
| `boot` | 64 MiB | `boot-uefi.img` (Mu-Silicium UEFI + UniXNU) |
| `esp` | 4608 MiB (EFI System) | first 64 MiB is the FAT image; the tail holds `xnulog` |
| `xnulog` | 10 MiB | eMMC kernel log ring |
| `userdata` | about 12.7 GiB | start holds `system.apfs`; Android data is overwritten |

The kernel draws its console into the framebuffer and keeps a persistent log ring in the `xnulog` partition, so you can read a boot without a serial cable. See [Read the kernel log](#read-the-kernel-log) below.

The tested boot arguments are in `xnu-kernel-mtk-helio/prebuilt/unixnu.toml`. The less obvious ones:

| Boot-arg | Effect |
| --- | --- |
| `emmc_root=1 emmc_partition=userdata` | Root on the eMMC `userdata` partition, read-only |
| `cpus=8` | Start all eight Cortex-A53 cores; keep this |
| `fb_zero=1` | Zero-copy scanout: OVL0 layer 0 reads full-screen surfaces directly instead of copying them to the boot framebuffer |
| `fbscale=2 fb_filter=0 fb_threads=4` | Software framebuffer scaling, filter and thread count |
| `mtk_cpufreq=2` | Raise CPU clocks through the MT6357 (not `cpufreq=`, which is the Qualcomm port's) |
| `hakios_board=dandelion` | Name the board when UEFI does not pass `/chosen/darwin-board` |

Keep `cpus=8`, `fb_zero=1`, and `emmc_root=1 emmc_partition=userdata` beside `rd=md0`. Do not use `fbfit=3` with `fbscale=1`: that combination produced a black screen.

## How to do it yourself

You need a Redmi 9A (`dandelion`, M2006C3LC) with an **unlocked bootloader**, a Linux PC (or WSL Ubuntu), and a phone in OrangeFox recovery (or rooted Android) with adb root. **Everything on `userdata` is lost.** Bootloaders, recovery, modem and persist partitions are never touched, but `setup.sh` does write `boot`, `esp`, `userdata` and the GPT.

### 0. Back up the phone

`setup.sh` saves the GPT, `boot` and the first 64 MiB of `esp` under `xnu-kernel-mtk-helio/backup/setup-<time>/`. It does **not** back up `userdata`. Before the first flash, also pull `persist`, `modemst1`, `modemst2`, `fsg`, `fsc` and your stock `boot`/`dtbo`/`vbmeta` images, and keep them out of git. `backup/` is already ignored.

The phone must be in recovery with a root adb shell (`adb shell id -u` prints `0`).

### 1. Build the kernel

Host tools: `clang` 21, `dsymutil`, `flex`, `bison`, `m4`, `make`, `git`, `python3`, `rsync`. For the ESP repack only: `mcopy` (mtools) and `fsck.fat` (dosfstools). No network is needed to build the kernel.

From the bundle root:

```sh
./bootstrap.sh          # restores xnu-8796-hakios/ from meta/ (build-dandelion.sh also does this)
./build-dandelion.sh
```

The output is:

```
xnu-8796-hakios/BUILD/obj/DEVELOPMENT_ARM64_MT6765/mach.development.mt6765
```

`-k` is needed: one harmless error (installing `lldbmacros`) ends `make` with code 2. To run the same build with the original environment variables:

```sh
cd xnu-kernel-mtk-helio
THEOS="$PWD/../theos" HAKIOS_DEVICES="$PWD/../hakios-devices" MACHINE=MT6765 \
  DSYMUTIL=/usr/lib/llvm-21/bin/dsymutil ./kernel/build.sh -j8 -k
```

The bundle keeps `xnu-8796-hakios` in `meta/xnu-8796-hakios-git/` so the whole bundle is one git repository. `kernel/deps` symlinks point to `../theos` with relative paths. Keep the folder name `xnu-kernel-mtk-helio` and its sibling `xnu-8796-hakios`: `kernel/patches/0003-iokit.patch` embeds `userland/root.apfs`. In this bundle copy that patch uses the relative path `../../../../../../xnu-kernel-mtk-helio/userland/root.apfs`, because clang runs from `BUILD/obj/DEVELOPMENT_ARM64_MT6765/iokit/DEVELOPMENT`; the original folder was not changed.

### 2. Make the ESP image (optional)

```sh
./repack-esp.sh
```

This copies `xnu-kernel-mtk-helio/prebuilt/dandelion-esp.img` to `out/dandelion-esp.img` and replaces `kernel.macho`, `kernel.macho.adt` and `unixnu.toml`, then checks the FAT with `fsck.fat`. It writes a local file only; it never flashes. The prebuilt ESP image is tracked in `prebuilt/`; `out/` is ignored. Use the new image with `setup.sh --esp ../out/dandelion-esp.img` (from `xnu-kernel-mtk-helio`) or `xnu-kernel-mtk-helio/setup.sh --esp out/dandelion-esp.img` (from the bundle root).

### 3. Build the iOS root image (local only)

`system.apfs` is **not in git**: it is about 2.4 GiB and contains Apple's system files. Build it locally from the iPhone X (iPhone10,3) iOS 16.5 (20F66) IPSW. The fetch scripts are tracked in `xnu-kernel-mtk-helio/system/`; the downloaded and extracted files are ignored.

Needs `python3`, `cc`, `7z` (7-Zip 23 or newer; it reads APFS), network access to Apple's CDN and about 13 GB of disk. `system/fetch.sh` reads the three disk images out of the IPSW with HTTP range requests (about 7.4 GB) and lays out `rootfs/`, `cryptex/`, `cryptex-app/`, the dyld shared cache, `system.files`/`system.manifest` and `var.skel`:

```sh
cd xnu-kernel-mtk-helio
./system/fetch.sh
THEOS="$PWD/../theos" ./userland/build.sh
```

The result is `userland/system.apfs` (about 2.4 GiB) and `userland/root.apfs` (about 4 MiB). If `root.apfs` changed, rebuild the kernel and ESP so the embedded root matches:

```sh
cd ..
./build-dandelion.sh
./repack-esp.sh
```

Alternatively, copy an existing local `system.apfs` to `xnu-kernel-mtk-helio/userland/system.apfs`, or pass `--system PATH` to `setup.sh`.

### 4. Flash the phone

From the bundle root, using the freshly built ESP (or omit `--esp` to use the prebuilt one):

```sh
ADB=/path/to/adb xnu-kernel-mtk-helio/setup.sh --esp out/dandelion-esp.img
```

Or from `xnu-kernel-mtk-helio/`:

```sh
ADB=/path/to/adb ./setup.sh --esp ../out/dandelion-esp.img
```

`setup.sh`:

1. Checks that the adb shell is root and that the dandelion block devices exist.
2. Backs up the GPT, `boot` and the first 64 MiB of `esp` into `backup/setup-<time>/`.
3. Adds the 4608 MiB `esp` partition if missing, and the 10 MiB `xnulog` partition at the end of `esp` if missing. If `esp` was newly added, reboot into recovery and run `setup.sh` again.
4. Writes `prebuilt/boot-uefi.img` to `boot` and verifies the SHA-256 readback.
5. Writes the 64 MiB FAT ESP image to the first 64 MiB of `esp` and verifies the SHA-256 readback.
6. Writes `userland/system.apfs` to the start of `userdata` in 64 MiB chunks and verifies the full SHA-256 readback (skipped if the first 4096 bytes already match).
7. Reboots the phone.

Options: `--yes` (no confirmation), `--system PATH`, `--boot PATH`, `--esp PATH`, `--adb PATH`, `--serial S`. The first boot takes about 24 minutes on the Apple logo. Keep a stock firmware package and a way into fastboot before flashing. Restore commands for the GPT, `boot` and `esp` backups are in [`xnu-kernel-mtk-helio/docs/dandelion.md`](xnu-kernel-mtk-helio/docs/dandelion.md).

## Read the kernel log

The kernel writes its console log to the `xnulog` GPT partition (10 MiB at the end of `esp`). The log survives reboot and is written every second and on panic/loader return. Because booted iOS does not expose adb, boot OrangeFox recovery (or rooted Android) to pull it.

From the bundle root:

```sh
ADB=/path/to/adb ./pull-xnulog.sh xnulog.txt
```

Or use the script in the port directly:

```sh
ADB=/path/to/adb xnu-kernel-mtk-helio/tools/xnulog-pull.sh xnulog.txt
```

Set `ANDROID_SERIAL` to pick one phone. To pull and decode by hand:

```sh
adb exec-out 'dd if=/dev/block/by-name/xnulog bs=4096 2>/dev/null' > xnulog.bin
python3 xnu-kernel-mtk-helio/tools/xnulog.py xnulog.bin xnulog.txt
```

`xnulog.py` picks the newest valid `XLOG0001` header, unwraps the byte ring and writes the text. Boots are separated by `===== XNU boot: eMMC log =====`. The format and the manual recovery commands are in [`xnu-kernel-mtk-helio/docs/emmc-log.md`](xnu-kernel-mtk-helio/docs/emmc-log.md). Boot-args: `emmc_log=0` turns the log off; `emmc_log_partition=<name>` changes the partition name; `emmc_log_clear=1` makes the log start fresh at sector 0 so only the current boot is shown.

## Repository layout

| Path | What |
| --- | --- |
| `xnu-kernel-mtk-helio/` | The port: `kernel/overlay/`, `kernel/patches/`, board/SoC files, userland, tools, docs, `setup.sh`, prebuilt boot/ESP images |
| `xnu-kernel-mtk-helio/kernel/overlay/` | Added kernel sources: MT6765 platform, eMMC MSDC0, MT6357 keys/cpufreq, NT36525B touch, framebuffer, xnulog, APFS/ramfs, board selection |
| `xnu-kernel-mtk-helio/kernel/patches/` | The eight topic patches applied to Apple's `xnu-8796.121.2` (Darwin 22.5.0) |
| `xnu-kernel-mtk-helio/system/` | `fetch.sh` and helpers that fetch the iPhone X 20F66 system files locally (fetched files are ignored) |
| `xnu-kernel-mtk-helio/userland/` | `init`, `stage0`, libraries and tests; `build.sh` makes `root.apfs` and `system.apfs` |
| `xnu-kernel-mtk-helio/tools/xnulog-pull.sh`, `xnulog.py` | Read and decode the persistent eMMC kernel log |
| `xnu-kernel-mtk-helio/docs/dandelion.md`, `emmc-log.md` | Full port notes, eMMC layout, setup/restore steps and log format |
| `theos/` | iPhoneOS 16.5 SDK and Linux cctools (`ld64`) used by the kernel build |
| `hakios-devices/` | Board packages, including `dandelion/board.toml` |
| `meta/xnu-8796-hakios-git/` | Git data of the assembled XNU source tree; `bootstrap.sh` restores `xnu-8796-hakios/` |
| `extras/dandelion-kernel.adt` | Device tree blob used in the ESP image |
| `bootstrap.sh`, `build-dandelion.sh`, `repack-esp.sh`, `pull-xnulog.sh` | Restore, build, repack and log-pull entry points |

Not in git: `xnu-kernel-mtk-helio/userland/system.apfs`, the fetched `xnu-kernel-mtk-helio/system/` files, `backup/`, `build/`, `out/`, `xnu-8796-hakios/BUILD/`, and the `mu-silicium/` UEFI source tree (the ready `boot-uefi.img` is in `prebuilt/`). They contain Apple's files, large build products or phone data.

## Kernel patches

| # | What |
| --- | --- |
| 0001-build | Toolchain compatibility on Linux/macOS, configuration, file lists, overlay files |
| 0002-platform-arm64 | Generic arm64 machine: loader boot protocol, GICv3, PSCI secondary cores, non-PPL pmap, console |
| 0003-iokit | IOKit without Apple's platform drivers; eMMC/RAM root, embedded `root.apfs` as `/dev/md1` |
| 0004-mach | Scheduling with slower cores, per-CPU data, panics/fatal exceptions to the loader log, AMFI and Sandbox stand-ins |
| 0005-vm | Shared region accepts a cache inside the Preboot `Cryptexes` directory |
| 0006-bsd-process | Exec injection, no library validation, entitlements answered, memory-pressure thresholds, diagnostics |
| 0007-vfs | `apfs` and `ramfs` registered, root on RAM disk or flash, bind-mount for process 1 |
| 0008-vm-osfmk | VM compressor backing store and page handling used by the port |

The dandelion board file is `xnu-kernel-mtk-helio/devices/dandelion/board.toml` and the SoC file is `xnu-kernel-mtk-helio/soc/mt6765.toml`. What each patch changes in Apple's files is in [`xnu-kernel-mtk-helio/kernel/patches/README.md`](xnu-kernel-mtk-helio/kernel/patches/README.md).

## Key hardware facts

- SoC: MediaTek Helio G25 (MT6762G / MT6765), eight Cortex-A53 cores, 2 GB RAM, 720×1600 panel.
- eMMC: MSDC0 at `0x11230000`. `boot` is 64 MiB; `esp` is 4608 MiB with only its first 64 MiB formatted as FAT and a 10 MiB `xnulog` partition at the end; `userdata` is about 12.7 GiB with `system.apfs` at its start.
- GICv3: distributor `0x0c000000`, redistributor `0x0c100000`; 13 MHz architectural timer; PSCI through `smc`.
- Display: software framebuffer and zero-copy OVL0 scanout (`fb_zero=1`); the PowerVR GE8320 is not started.
- Touch: Novatek NT36525B on SPI3 with the HELITAI panel firmware in `nt36525b_hlt.h`.
- Buttons: MT6357 top-status power/home keys and the keypad matrix for volume keys.

More in [`xnu-kernel-mtk-helio/docs/dandelion.md`](xnu-kernel-mtk-helio/docs/dandelion.md).

## Credits

Built on Apple's open-source releases (xnu, libpthread, libdispatch and others), the HakiOS `xnu-kernel-mtk-helio` project and its `hakios-devices` packages, Mu-Silicium UEFI and UniXNU, Theos and its Linux cctools, 7-Zip, and OrangeFox Recovery. Device-tree evidence for the Redmi 9A came from `licg89/UniXNU-dandelion`. iOS itself is Apple's and is not distributed here.

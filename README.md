# dandelion-xnu-bundle

**Apple's iOS 16.5 running on a Xiaomi Redmi 9A (`dandelion`) with bare-metal U-Boot boot and PowerVR GE8320 GPU acceleration.**

This project ports Apple's open-source XNU kernel (`xnu-8796`, iOS 16 generation) to the Xiaomi Redmi 9A (`dandelion`, MediaTek Helio G25 / MT6762G / MT6765). On top of it runs the **iOS 16.5 (20F66) userland**: launchd, system daemons, backboardd, SpringBoard, and stock apps.

**UniXNU / Mu-Silicium UEFI has been removed.** This repository now uses the standalone **HakiOS-only U-Boot + bare-metal shim** boot stack (`u-boot/`, `shim/`, `dtb/`, `tools/`, `scripts/`, `build_all.sh`) and includes the **PowerVR Rogue GE8320 (`BVNC 22.87.104.18`) GPU driver** (`HakiosPVR`, `mtk_gpu.c`, `mesa-pvr/`).

## Current status (2027-01-02)

The device boots to SpringBoard with 8 cores, PowerVR GE8320 GPU acceleration (`fbscale=2`, `fb_zero=1`, `fb_beat=1`), working **MT6631N Wi-Fi (`en0`)** (Settings toggle, scan, WPA2 join, NTP `timed` date sync, and `var_store` password persistence), **MT6765 + MT6357 speaker audio (`mtk_audio=1`)**, **MIPI DSI0 backlight control** (DCS `0x51`, `0..2047`, power button turns backlight off/on cleanly), and `chronod`/`analyticsd` dropped from `root.apfs`.

- **Display / Backlight**: `dandelion` drives its panel backlight via `MT65XX_LED_MODE_CUST_LCM` (MIPI DSI0 `0x14014000` video-mode DCS `0x51` long write, `0..2047`), not `DISP_PWM0`. `MiniIOMobileFramebuffer.cpp` now wires `setBacklightPower()` / `setBrightness()` to `DSI0` DCS `0x51` with live sysctls (`kern.hakios.dsi_bl` with `CTLFLAG_ANYBODY`, `dsi_fmt`, and register snapshots). Power-button sleep/wake turns the backlight fully off and restores it, and the **Control Center brightness slider** is wired in `inject_sb.c` (`BrightnessSystemClient`, `BKSDisplayBrightness`, and `CCUIDisplayModuleViewController` slider action, clamped to `10..2047` so it never blacks out the screen).
- **UI performance**: GPU hangs, CCCB wrap deadlocks, JETSAM/FW-heap OOMs, `1.89 s` synchronous `VM_UNMAP` stalls (`g_def_bo[256]`), `186 ms` WC `bzero`, 232 SPM parameter-buffer OOM partial renders (`16 MB` global freelist), and per-surface EOT/loadop USC shader recompilation (`g_eot_tmpl`) are resolved. **SpringBoard scrolling reaches up to ~60 fps** (92% of busy frames within 18 ms, `p50 = 16.5 ms`), and Settings / app switching are noticeably smoother.
- **Known remaining issues**: Microphone capture (`/dev/hakios-mic` in `mtk_audio.c`) is WIP (48 kHz DMA works, debugging MT6357 uplink ADC path); short speaker sounds (e.g. charging chime) can have static/cutoff; `/jb/sbin/reboot` hangs with backlight on; display flicker / horizontal stripes still occur even with `pvr_slc=0` + `fb_beat=1`.
- **Handoff & logs**: [`docs/handoff/HANDOFF_CURRENT.md`](docs/handoff/HANDOFF_CURRENT.md), logs in `docs/handoff/logs/`, optimization history in [`docs/handoff/PERF_NOTES.md`](docs/handoff/PERF_NOTES.md).

## What works

| Area | State |
| --- | --- |
| Boot | Stock Redmi 9A LK → `u-boot/prebuilt/boot-uboot-hakios.img` → bare-metal `shim/` → `/cache/hakios/dandelion.payload` (`XNU` + `ADT` + `DTB`). **No UniXNU, no UEFI.** |
| CPU | `cpus=8`: cluster 0 `4×1900 MHz` and cluster 1 `4×1500 MHz` via `mtk_cpufreq=3` (both with `POSDIV=/2`; a live switch to `POSDIV=0` panics), Vproc 993.75 mV / VSRAM 1093.75 mV (matches the working Android recovery OPP table). LK left the ARMPLL hardware-control bits set, which made `ARMPLL_CON1` writes read-only; XNU now clears `PLLON_CON0/1` as the MTK clock driver does. DTB marks cluster 1 `small-core`, and `fb_stats=1` is currently enabled for FPS measurement |
| Memory | **~1.66 GiB (`1632 MB`) usable RAM** (out of 2 GiB), 16K pages, `vm_compressor=2` |
| GPU | **PowerVR Rogue GE8320 (`BVNC 22.87.104.18`) @ `650 MHz` (`mtk_gpu=3`)** via `HakiosPVR.cpp` (64 KB CCCB, backpressure 56, 16 MB initial global freelist, right-sized BO/HWRT/FL pools, flag-gated WC `bzero`) + Mesa 26.3.2 Vulkan + Zink (`g_def_bo[256]` deferred unmap, `PVR_RT_POOL_MAX=96`, loadop USC cache, zero-miss `g_eot_tmpl` imm32 template patcher) + `eagl.c` client-side state/sync fast paths. Zero-copy `OVL0` display scanout (`fb_zero=1`, `fb_beat=1`, `fbscale=2`), up to ~60 fps SpringBoard scrolling (0 GPU hangs / 0 JETSAM; display flicker & heavy-screen tuning WIP) |
| Display / Backlight | MIPI **DSI0 (`0x14014000`) DCS `0x51`** video-mode backlight (`0..2047`) in `MiniIOMobileFramebuffer.cpp` + Control Center slider wiring in `inject_sb.c` (`10..2047` range; power-button sleep/wake turns backlight fully off/on) |
| Audio | **MT6765 + MT6357 + GPIO153 speaker audio (`mtk_audio=1`)** via `mtk_audio.c` + `hakios_audio.c` with `mediaserverd` enabled. Microphone capture (`/dev/hakios-mic`, 48 kHz `VUL` DMA + MT6357 uplink + `kern.hakios.mic_*` diagnostics) is WIP |
| Wi-Fi | **MediaTek MT6631N CONNSYS (`en0`)** (`connsys_cal=1`, `connsys_step=17`, `wifi=1`) using exact Redmi stock `_1_1` firmware: working Settings toggle, scan, WPA2 join (`hakios_apple80211.c`), NTP date sync (`com.apple.timed`), and `var_store` persistence (`watch 120`) |
| Storage | eMMC host (MSDC0); read-only APFS root (`system.apfs`) on `xnusys`; embedded `root.apfs` on `/dev/md1` mounted at `/hakios`; persistent `/private/var` via `var_store=1` |
| Touch | Novatek NT36525B on SPI3 (HELITAI and BOE Dijing panel firmware support: `nt36525b_hlt.h`, `nt36525b_djn.h`) |
| Buttons | MT6357 power/home keys and keypad-matrix volume keys |
| Kernel log | Persistent 10 MiB `xnulog` partition on eMMC; read from OrangeFox Recovery |
| Device identity | `iPhone10,3` / `D22AP` ADT identity (Home bar & gesture edge layout) |

## Release userland defaults

`xnu-kernel-mtk-helio/userland/build-release.sh` rebuilds `root.apfs` for daily use: `QUIET=1`
(launchd stderr dropped), `OSLOG` empty (no daemon os_log duplicated to `/dev/console`),
`RC_JOBS=rc.jobs.idle` (the boot test suite and `cpu_test 240 &` are opt-in with
`RC_JOBS=rc.jobs`, `rc.jobs.fps`, ...), and `analyticsd`/`diagnosticd` left out. `SKIP_SYSTEM=1`
skips rebuilding the 2.4 GiB `system.apfs` when only `root.apfs` changed.

Built-in profilers are off by default now. Boot args: `glprof=1` (per-GL-call timing in
`eagl.c`), `glslow=US`, `glframes=1`, `pvr_stats=1` (kernel STAT/IO lines), `fb_stats=1`
(framebuffer 5 s summary and CPU clock measurement). Mesa/Zink profilers:
`glenv=HAKIOS_PVR_PROF=1`. The Mesa shader cache directory is
`/private/var/mobile/Library/Caches/mesa_cache_<uid>` (persisted by `var_store`), not `/private/var/tmp`.

## Boot flow

```
LK (stock Redmi 9A bootloader, unlocked)
  -> boot partition: u-boot/prebuilt/boot-uboot-hakios.img
     -> bare-metal shim (shim/) loads /cache/hakios/dandelion.payload
        -> XNU (mach.development.mt6765) + ADT + DTB
           -> eMMC (MSDC0) -> APFS root (xnusys) + var_store
              -> embedded root.apfs (/dev/md1 -> /hakios) with Mesa PowerVR + Zink
              -> launchd -> backboardd + SpringBoard (GPU-accelerated)
```

> Note: `xnu-kernel-mtk-helio/fw/rogue_22.87.104.18_v1.fw` is committed in this repository; iOS system images (`system.apfs`) are NOT committed (see `.gitignore`).

## Key boot-args (`build_all.sh`)

| Boot-arg | Effect |
| --- | --- |
| `cpus=8` | All 8 cores: cluster 0 (1900 MHz) + cluster 1 (1500 MHz) |
| `mtk_cpufreq=3` | Cluster 0 1900 MHz, cluster 1 1500 MHz (`POSDIV=/2`), Vproc 993.75 mV / VSRAM 1093.75 mV |
| `mtk_gpu=3` | Enable PowerVR GE8320 @ `650 MHz` |
| `fb_zero=1 fb_beat=0` | Zero-copy `OVL0` direct scanout with immediate async fence flip |
| `var_store=1` | Persistent `/private/var` archive store on eMMC |
| `emmc_root=1 emmc_partition=xnusys` | Boot APFS root from `xnusys` partition |

## Repository layout

- `xnu-kernel-mtk-helio/kernel/` — XNU overlay (`HakiosPVR.cpp`, `mtk_gpu.c`, `mtk_emmc.c`, `mtk_touch_nvt.c`, `nt36525b_djn.h`, `MiniIOMobileFramebuffer.cpp`, ...) and patches (`0001..0008`)
- `xnu-kernel-mtk-helio/userland/` — HakiOS userland sources (`eagl.c`, `init.c`, `inject.c`, `gl_egl_zink.c`, `pvr_vk_test.c`, ...)
- `mesa-pvr/` — reproducible Mesa 26.3.2 PowerVR + Zink patchset, `hakios-drm` IOKit shim, and `cross-ios.ini`
- `u-boot/`, `shim/`, `dtb/`, `tools/`, `scripts/`, `build_all.sh` — standalone bare-metal HakiOS U-Boot + shim payload builder (replaces UniXNU)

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
| `docs/handoff/` | Current handoff (`HANDOFF_CURRENT.md`), performance notes and saved boot logs |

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
- Display: software framebuffer and zero-copy OVL0 scanout (`fb_zero=1`); with `mtk_gpu=3` the PowerVR GE8320 runs the MIPS firmware and Mesa Zink renders through `HakiosPVR` (software fallback with `gl=0` is kept).
- Touch: Novatek NT36525B on SPI3 with the HELITAI panel firmware in `nt36525b_hlt.h`.
- Buttons: MT6357 top-status power/home keys and the keypad matrix for volume keys.

More in [`xnu-kernel-mtk-helio/docs/dandelion.md`](xnu-kernel-mtk-helio/docs/dandelion.md).

## Credits

Built on Apple's open-source releases (xnu, libpthread, libdispatch and others), the HakiOS `xnu-kernel-mtk-helio` project and its `hakios-devices` packages, Mu-Silicium UEFI and UniXNU, Theos and its Linux cctools, 7-Zip, and OrangeFox Recovery. Device-tree evidence for the Redmi 9A came from `licg89/UniXNU-dandelion`. iOS itself is Apple's and is not distributed here.

# CONNSYS bring-up prompt (Redmi 9A, dandelion)

## How to build

Work in WSL Ubuntu. All commands run from the bundle root.

1. Restore the XNU source tree (idempotent):
   `./bootstrap.sh`

2. Build the kernel:
   `./build-dandelion.sh -j4 -k`
   - `-k` is needed: one harmless error (installing lldbmacros) ends make with code 2.
   - Output: `xnu-8796-hakios/BUILD/obj/DEVELOPMENT_ARM64_MT6765/mach.development.mt6765`

3. Firmware (proprietary, not in git):
   - PowerVR: place the firmware at `xnu-kernel-mtk-helio/fw/rogue_22.87.104.18_v1.fw` (pulled from the phone: `/vendor/firmware/rgx.fw`).
   - CONNSYS: place the 5 firmware files in `xnu-kernel-mtk-helio/kernel/deps/build/connsys-fw/firmware/` (pulled from the phone: `/vendor/firmware/WIFI_RAM_CODE_soc1_0_1_1.bin` and the 4 `soc1_0_*_1_1_hdr.bin` files, renamed to the `_1a_1` names the code expects).

4. Toolchain needed: clang 21, dsymutil, flex, bison, m4, make, python3. dsymutil is at `/usr/lib/llvm-21/bin/dsymutil`.

## What we did

- Re-cloned `https://github.com/aparturescience/dandelion-xnu-bundle` into `~/abc/dandelion-xnu-bundle` (WSL Ubuntu).
- Ran `bootstrap.sh` to restore `xnu-8796-hakios` from `meta/`.
- Pulled the PowerVR firmware (`rgx.fw`) from the phone and staged it as `rogue_22.87.104.18_v1.fw`.
- Pulled the CONNSYS firmware from the phone (`/vendor/firmware`) and staged it under `connsys-fw/firmware/` with the `_1a_1` names the code expects.
- Built the kernel. Result: `mach.development.mt6765` (23,947,344 bytes).
- Nothing was flashed or pushed to the phone.

## What were the fixes

- PowerVR firmware missing: `mtk_gpu.o` embeds `rogue_22.87.104.18_v1.fw` via `.incbin`. The file was not in the repo (proprietary). Fixed by pulling `/vendor/firmware/rgx.fw` from the phone and staging it at the expected path.
- CONNSYS firmware missing: `mtk_connsys.c` reads `/fw/connsys/*.bin` at runtime. The repo does not ship these. Fixed by pulling them from the phone.
- CONNSYS filename mismatch: the phone ships the `_1_1` revision, but the code expects `_1a_1`. Fixed by renaming the pulled files to the `_1a_1` names.
- (From earlier work, kept in this tree) CONNSYS memory hole carve-out for EMI `0xA8000000` (4 MB) and Wi-Fi DMA/BTIF TX `0xAC000000` (2 MB) in `pmap.c`, `arm_vm_init.c`, `start.s`, `vm_resident.c`.
- (From earlier work) Panic fix: `conn_misc_on = 0x180c1000` is only 4 KB-aligned, so `ml_io_unmap` called `pmap_remove` on a misaligned range and panicked in `write_pte_fast`. Fixed by mapping from `trunc_page(conn_misc_on)` for 2 pages (0x8000) and unmapping 0x8000, keeping the register offset.
- (From earlier work) CONNSYS log visibility: kept lines now go through `loader_log_putc` instead of `printf`.

## What is next

- Verify the kernel boots on the phone (push payload, boot, pull eMMC log). Do not flash until the user confirms.
- Check that CONNSYS step 5 (firmware download) succeeds with the renamed `_1_1` firmware; if the chip rejects it, get the correct `_1a_1` firmware or update the filenames in `mtk_connsys.c`.
- GPU is deferred per user request ("ignore that for now, it is laggier than software rendering"). The firmware was staged only so the kernel compiles.
- The eMMC log ring buffer wraps early kernel messages, so CONNSYS lines are not visible in captures. The 10-second reprint mechanism (`hakios_keep_reprint` in `mtk_mali.c`, `connsys_log_thread` in `mtk_connsys.c`) did not surface in earlier logs and may need rework.
- System image (`system.apfs`) rebuild with `SYSTEM=1` if CONNSYS firmware should ship in `/fw/connsys` for runtime loading.
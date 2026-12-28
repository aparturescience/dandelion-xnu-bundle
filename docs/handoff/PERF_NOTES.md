# HakiOS dandelion — performance notes (2026-12-28)

Target: iOS 16.5 / XNU 8796 on Redmi 9A (`dandelion`, 4×A53 @ 1900 MHz, 2 GiB RAM, PowerVR GE8320 @ 650 MHz, Mesa 26.3.2 PowerVR Vulkan + Zink).

## What was changed for speed

### System / userland boot (root.apfs)
- **Boot test workload removed from daily image.** The default `rc.jobs` ran `pvr_vk_test`, `zink_gl_test`, `cpu_test`, and `cpu_test 240 &` on every boot. Release builds now use `rc.jobs.idle` (tests stay available via `RC_JOBS=rc.jobs`, `rc.jobs.fps`, ...).
- **Console/log storm silenced for release.** `build-release.sh` builds with `QUIET=1` (launchd stderr → `/dev/null`) and `OSLOG=` (no `OS_ACTIVITY_DT_MODE` in daemon plists; backboardd no longer copies os_log to `/dev/console`). Every console byte otherwise goes through a per-char IRQ-off ring lock + UART/framebuffer path.
- **`analyticsd` and `diagnosticd` dropped** from the release job list (`analyticsd` was crash-looping, 53 times in one boot log, spamming logs and restarting).
- **Removed `serial=3` boot arg** (started a 16 ms serial-keyboard timer forever); fixed the stale cmdline in `scripts/build_payload.sh` (`cpus=4`, `mtk_cpufreq=3`, `mtk_gpu=3`, `glblit=0`, `fb_beat=0`).
- **Persistent Mesa shader-cache path** when enabled: `/private/var/mobile/Library/Caches/mesa_cache_<uid>` (saved by var_store) instead of `/private/var/tmp` (explicitly skipped by `var_store`).

### Rendering / GPU userspace
- **`eagl.c` instrumentation off by default.** Per-GL-call `now_us()` timestamps + profile counters + per-frame summary lines now only run with `glprof=1` (or `glslow=US`). `census_report()` no longer allocates/reads the clock every frame when census is off. `glGetError()` after every call during the first 60 frames reduced to 10.
- **Mesa/Zink profilers off by default.** `pvr-prof`/`pvr-qsub`/`pvr-qslow`/`pvr-bop`/`zink-b`/`zink-fl` timing/counters and log writes only when `HAKIOS_PVR_PROF=1` is in the environment (boot arg: `glenv=HAKIOS_PVR_PROF=1`).
- **Hidden IOKit calls reduced.** `hakios_drm_done_gen()` no longer queries the kernel for every BO/RT/VMA operation while the GPU is busy (throttled to ~0.5 ms, safe lower bound); `drmSyncobjWait` returns immediately when the cached done generation already covers the target; per-ioctl timing/stat arrays only update with the profiler on.
- **PVR internal EOT shader cache.** `pvr_usc_eot_binary()` caches the encoded EOT USC binary by exact EOT properties (64-entry bounded table); dynamic render passes and per-job EOT generation reuse it instead of running NIR → PCO → USC every time.

### Kernel GPU/display driver
- **Hot-path logs gated**: HakiosPVR `STAT`/`IO` lines, per-request log and free-list creation log require `pvr_stats=1`; framebuffer 5-second summary, `hakios_core_mhz()` interrupts-off measurement and surface-churn log require `fb_stats=1`; `fbtrace` and `surftrace` default to 0; periodic `fb_zero: straight` line removed (first frame only).
- **Shorter busy-spins**: `pvr_wait_ufo()` and `hakios_pvr_wait_fence()` spin 24×2 µs instead of 200×2 µs before sleeping on the GPU IRQ; KCCB ring/command wait spins 24 iterations instead of 200.

## Known remaining costs (not changed, require on-device validation)
- Kernel is still a `DEVELOPMENT` build with UBSAN signed-overflow checks, `-ftrivial-auto-var-init=zero`, DTrace/KPERF/KPC/IOKitStats/IOTracking/ZLEAKS/MACH_ASSERT etc.; a trimmed/RELEASE-like config is the largest remaining kernel-wide CPU win.
- Kernel still holds one global `gPvrLock` across every `externalMethod` (including synchronous MMU/KCCB waits and standalone transfer/compute jobs that wait `waitAllQueuesIdle` + `pvr_wait_ufo`); splitting to a per-client lock and making standalone jobs asynchronous is the largest remaining GPU-pipeline win.
- `MiniIOSurfaceClearKept()` zeroes kept full-screen surface memory on the presenter thread after every swap; `handleSurface()` flushes the full ~5 MB surface cache.
- eMMC is synchronous PIO under one lock; `emmc_log` still writes kernel/log deltas once a second.
- FPS on the real screen has not been measured yet: every recent SpringBoard boot dies from FW-heap exhaustion before the 5-second `fb_stats` summary (`frames in ... ms`) is emitted; see the current-status section below.

## Profiling / verification boot args
- `glprof=1` — per-GL-call timing + eagl frame summaries.
- `touch_lat=1` — per-frame swap/scanout timestamps (`tools/latency.py`).
- `glframes=1` — one line per frame.
- `pvr_stats=1` — HakiosPVR periodic STAT/IO lines.
- `fb_stats=1` — framebuffer frame stats + CPU MHz measurement.
- `glenv=HAKIOS_PVR_PROF=1` — Mesa/Zink/shim profilers (`pvr-prof`, `pvr-qsub`, `pvr-qslow`, `pvr-bop`, `zink-b`, `zink-fl`).


## Follow-up (second boot log + cluster/firmware-heap fixes)

- Log showed the UI freeze/blink at ~4:41: `HakiosPVR: sel=0x4b err=0xe00002bd` (`CreateHwrtDataset` out of memory) followed by `MESA: error: ZINK: vkEndCommandBuffer failed (VK_ERROR_INITIALIZATION_FAILED)`.
  - Cause: FW heap (16 MiB MIPS heap, ~14.8 MiB usable in 8 KiB pairs) pinned by per-process RT-dataset pools (`PVR_RT_POOL_MAX=256` in Mesa, `fHwrtPool=64` in kernel) amplified by stale `done_gen` pool misses (our 0.5 ms throttle made busy RT datasets look unusable → new dataset per render pass).
  - Fix: `hakios_drm_done_gen_fresh()` retry in RT/BO pool on a busy match; `PVR_RT_POOL_MAX` 256→48; `PVR_HWRT_POOL_MAX` 64→16; diagnose FW heap allocation failures.
- Cluster 1: LK leaves ARMPLL HW-control bits set in `PLLON_CON0`; `ARMPLL_CON1` (0x210) reads back unchanged. XNU now applies the MTK clock driver's `AP_PLL_CON3 & 0xFFFFFFE1` + `PLLON_CON0/1 & 0x01041041`, sets MCUCFG MP0/MP1 source=ARMPLL, DIV=1, and uses Vproc 993.75 mV / VSRAM 1093.75 mV (measured from the working Android recovery OPP table). Live switches to `POSDIV=0` panic the kernel, so the final setting is cluster 0 1900 MHz and cluster 1 1500 MHz with `POSDIV=/2` (commit `0d164b0f`). Payload now boots `cpus=8`.
- Kernel MMU flushes are coalesced: FW object alloc/free only marks `g_pvr_mmu_dirty`; `handleSubmitJobs` flushes once per submit (previously one synchronous KCCB MMUCACHE per object — 3–9 per HWRT set/context/free list).
- Load-op PDS uploads deduplicated per view (normal + partial-render register snapshots share one upload).

## Current status and active blocker (2026-12-28 13:35)

Full handoff (constraints, evidence, build commands, file map): `dandelion-xnu-bundle/docs/handoff/HANDOFF_CURRENT.md`; logs in `dandelion-xnu-bundle/docs/handoff/logs/`.

- **State on device:** payload `6213e511bc789b295b175a485352f968` (built 13:24) boots to SpringBoard with 8 cores (cluster 0 = 1899 MHz, cluster 1 = 1499 MHz, Vproc 993 mV / VSRAM 1093 mV), PowerVR FW/MMU/KCCB OK, Zink ES 3.1 context OK and `fb_zero` direct OVL0 scanout OK.
- **Blocker (unchanged):** ~1–2 min after SpringBoard starts the GPU firmware heap is exhausted:
  `mtk_gpu: FW heap allocation failed (size=384 need_pages=2 cursor=1284)` → `HakiosPVR: sel=0x4b err=0xe00002bd` → `HakiosPVR: pools hwrt=456 fl=458 ctx=4 vm=2 bo=3811 hwrtPool=0 fwPages=3821` → `MESA: error: ZINK: vkEndCommandBuffer failed (VK_ERROR_INITIALIZATION_FAILED)` → JETSAM kills system daemons.
- **Proven fact:** with `PVR_RT_POOL_MAX=48` in Mesa (`pvr_rt_dataset.c`), 456 live kernel HWRT slots mean `DRM_IOCTL_PVR_DESTROY_HWRT_DATASET` / `destroyHwrtSlot()` is not reached for ~400+ RT datasets; `hwrtPool=0` shows they are never returned to the kernel pool either.
- **Leading hypothesis (to verify, not proven):** Zink batch states are never recycled because their fence never completes — `find_completed_batch_state()` (`zink_batch.c:435`) needs `fence.completed`/`last_finished`, which depend on the timeline semaphore `screen->sem` wait (`zink_screen.c:2646`). In the shim (`hakios-drm/hakios_drm_pvr.c`) timeline/syncobj bookkeeping is fragile: `HAKIOS_TL_MAX=32`, `HAKIOS_MAX_SYNCOBJS=4096` with `so_get_gen()` returning `UINT64_MAX` on slot collision (line 742), `drmSyncobjCreate()` ignores `DRM_SYNCOBJ_CREATE_SIGNALED`, and `target_gen==0` falls into kernel `waitAllQueuesIdle()` instead of returning `done_gen`. If the timeline point gets `UINT64_MAX` (or the handle's hash slot is overwritten after ~4096 syncobj creations), `drmSyncobjTimelineWait(..., 0)` returns timeout forever → cmdbufs/command pools/rstates/RT datasets/BOs accumulate.
- **First diagnostic steps:** boot once with `glenv=HAKIOS_PVR_PROF=1` (prints `pvr-so: sub=... sig=... cur=... done=...`), add create/destroy counters for HWRT/free-list in kernel + `g_rt_pool` occupancy and Zink batch/fence counters, then try a fixed handle→gen table (no collisions), `HAKIOS_TL_MAX` ≥ 256, honoring `CREATE_SIGNALED`, and a non-blocking target 0 path in `hakios_wait_gen`.

# Mesa 26.3.2 PowerVR GE8320 + Zink patches (HakiOS / dandelion)

This directory contains the reproducible Mesa patchset used to build hardware-accelerated OpenGL ES (via Zink + Vulkan) for the PowerVR Rogue GE8320 (`BVNC 22.87.104.18`) on iOS 16.5 / XNU 8796 (`HakiosPVR`).

## Contents

- `patches/mesa-26.3.2-hakios-pvr.patch` — diff against upstream Mesa 26.3.2 (PVR Vulkan driver, Zink, EGL, DRI, runtime fixes)
- `files/src/hakios-drm/` — IOKit `HakiosPVR` libdrm shim (`hakios_drm_pvr.c`) with collision-free dynamic syncobj table + per-handle timeline ring (`HAKIOS_TL_RING=512`) and fence-aware `kPvrVmUnmap`
- `cross-ios.ini` — Meson cross file for `arm64-apple-ios16.5`

## Key optimizations included (`zink55`–`zink64`)

- Collision-free dynamic syncobj handle table (`g_so_tab` + freelist) with per-handle timeline ring (`HAKIOS_TL_RING=512`), `DRM_SYNCOBJ_CREATE_SIGNALED`/`Reset`/`WAIT_AVAILABLE` support, and condvar `WAIT_FOR_SUBMIT`
- GPU retirement fence guards (`retire_gen <= done_gen`) on `pvr_bo_pool` (`512` slots / `112 MiB`, `CPU_MAPPED || 0` only) and `pvr_rt_dataset` pool (`160` slots, retired-first + fence-aware eviction)
- Fence-aware `kPvrVmUnmap` (`hakios_vm_unmap_ex`) and 128-entry deferred VMA unmap ring in `pvr_unbind_memory()` (zero-wait, GPU-fence safe) (`vkDestroyBuffer`/`vkDestroyImage`)
- Zink `threaded_context` and `threaded_submit` disabled on `__APPLE__` to cut per-frame lock/flush overhead
- Exact-key cache of compiled EOT USC shaders (`pvr_usc_eot_binary()`, 64 entries) — dynamic render passes no longer re-run NIR→PCO→USC for the same EOT state
- Profilers (`pvr-prof`, `pvr-qsub`, `pvr-qslow`, `pvr-bop`, `zink-b`, `zink-fl`) are off by default; set `HAKIOS_PVR_PROF=1` (or `glenv=HAKIOS_PVR_PROF=1` in boot args) to enable them
- `hakios_drm_done_gen()` queries are throttled to ~0.5 ms and `drmSyncobjWait` short-circuits when the cached done generation already covers the target; per-ioctl timing/counters only run with the profiler on

## Apply to upstream Mesa 26.3.2

```sh
tar xf mesa-26.3.2.tar.xz
cd mesa-26.3.2
patch -p1 < /path/to/mesa-pvr/patches/mesa-26.3.2-hakios-pvr.patch
cp -r /path/to/mesa-pvr/files/src/hakios-drm src/
```

Build with Meson using `cross-ios.ini` into `build-vk` (`libvulkan_powervr_mesa.dylib`) and `build-zink` (`libgallium-26.3.2.dylib`), strip with `llvm-strip -x`, fix install names to `/hakios/lib/`, and pack into `userland/root.apfs`.

> Note: the PowerVR firmware blob `rogue_22.87.104.18_v1.fw` is proprietary and is NOT included in this repository. Place your device's extracted copy under `xnu-kernel-mtk-helio/fw/` (gitignored).

# Xiaomi Redmi 9A (dandelion)

Initial HakiOS board package for the MT6762G / MT6765 platform.

## Evidence

- Device tree and reported bring-up data: `licg89/UniXNU-dandelion`, `dts/dandelion.dts` and `HANDOFF.md`.
- SoC identification: MT6762G / MT6765; eight Cortex-A53 cores; GICv3 and 13 MHz architectural timer.
- eMMC host: MSDC0 at `0x11230000`.
- GPU: Xiaomi lists IMG PowerVR GE8320. The Handoff text has a conflicting Mali-G72 label; no GPU feature is enabled here.

This package intentionally leaves `features` empty. HakiOS device code expects its own Android-kernel chain loader, while the requested path uses Mu-Silicium UEFI. Loader addresses, ramoops zones, display parameters, and the DarwinBoot device-tree contract must be reconciled before enabling the HakiOS loader or any device driver.

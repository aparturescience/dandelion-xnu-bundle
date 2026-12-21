# Dandelion PowerVR bring-up

The Redmi 9A uses a PowerVR GE8320. The Mali driver is for a different GPU.
The display currently uses the software framebuffer.

## Resources

The local Android device tree at
`UniXNU-dandelion/dts/dandelion.dts` lists

- `mfg_doma@13000000`: register range 0x13000000, size 0x80000.
- `mfg_cfg@13ffe000`: register range 0x13ffe000, size 0x1000.
- `RGX`: interrupt specifier <0 0x103 0x08>.
- `gpufreq`: clock names for the GPU mux and MFG power domains.

The SoC table records the two register bases as `rgx` and `mfgcfg`.
These entries do not enable the GPU or map registers.

## Work remaining

1. Establish the exact GPU revision (BVNC) and firmware version on this phone.
2. Find the matching vendor driver and firmware. Record the clock, power,
   regulator and firmware startup requirements from the matching sources.
3. Choose a driver interface and implement the kernel support for it.
   Mesa's PowerVR Vulkan driver expects a compatible kernel interface and
   firmware. Support varies by GPU revision.
4. Run a small rendering test and verify the pixels. Keep the software
   framebuffer available during bring-up.

No GPU job has run on this port yet. The register addresses alone do not
establish that the GPU is powered or ready.

## Read-only probe

`mtk_gpu=1` reads SPM PWR_STATUS (0x180) and PWR_STATUS_2ND
(0x184), plus TOPCKGEN CLK_CFG_1 (0x50). It logs both raw power
words and the MFG mux selection and gate bit through hakios_keep.
Absent, zero, and other values leave the probe off. The probe checks
the board name and SoC addresses before mapping. It never reads RGX
or MFGCFG, writes registers, or changes the framebuffer.

The raw power words do not establish GPU readiness. Confirm the MFG
domain masks against the matching MT6765 power-domain implementation
before decoding them. The MFG mux uses bits 1:0 for 26 MHz, MFGPLL,
SYSPLL_D3 and UNIVPLL_D3 respectively, and bit 7 for its gate.

## Interface and plan

The local dandelion device tree gives SPM at 0x10006000, TOPCKGEN at
0x10000000, APMIXED at 0x1000c000, RGX at 0x13000000 (0x80000 bytes)
and MFGCFG at 0x13ffe000 (0x1000 bytes). RGX has GIC SPI 259, which
is GIC interrupt ID 291. The tree specifies interrupt flags 0x08.
Its GPU frequency node names MFG async, MFG and MFG core0 power
domains. Confirm the interrupt polarity on the device before enabling it.
The device tree also names the GPU supply through the frequency node.

Linux clock definitions describe the mux and MFGPLL. The vendor
MFGCFG clock gate and reset details still need confirmation for this
board. No voltage or frequency is selected by the probe.

Next, identify the exact RGX BVNC and firmware image from the matching
Android driver. Confirm regulator limits and the power, bus protection,
clock and reset sequence. Add a separate opt-in power stage with bounded
waits and rollback. Only read RGX identification after power and clocks
are confirmed. Then implement firmware memory, a GPU MMU, interrupts
and command queues. Check the firmware page size and map 4K GPU pages
within 16K XNU pages without exposing adjacent allocations.

A display blit or scale path needs a separate supported display engine
or a working RGX submission path. Keep fbscale=2 until measured.
Mesa PowerVR provides Vulkan on selected revisions and uses Zink for
OpenGL ES. GE8320 support and firmware compatibility must be verified.
CoreAnimation and Metal also need a compatible userspace interface and
translation or integration with the existing graphics stack.

References

- Local: UniXNU-dandelion/dts/dandelion.dts
- Linux clocks: https://github.com/torvalds/linux/blob/master/drivers/clk/mediatek/clk-mt6765.c
- Mesa: https://docs.mesa3d.org/drivers/powervr.html

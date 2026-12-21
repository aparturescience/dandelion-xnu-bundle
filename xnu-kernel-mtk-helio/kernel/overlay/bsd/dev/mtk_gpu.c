/*
 * Dandelion PowerVR status probe. No GPU access or power changes.
 * Read only always-on SPM and TOPCKGEN registers. Do not read RGX or
 * MFGCFG while their power and clock state is unknown.
 */
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include "hakios_board.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void hakios_keep(const char *format, ...) __printflike(1, 2);

static uint32_t
gpu_status_read(vm_offset_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

void
mtk_gpu_init(void)
{
	const struct hakios_board *board;
	uint32_t mode = 0, status, status2, mux;
	vm_offset_t spm, top;

	if (!PE_parse_boot_argn("mtk_gpu", &mode, sizeof(mode)) || mode != 1) {
		return;
	}
	board = hakios_board();
	if (board == NULL || strcmp(board->name, "dandelion") != 0 ||
	    strcmp(board->soc, "mt6765") != 0 ||
	    board->blocks.spm != 0x10006000 || board->blocks.topckgen != 0x10000000) {
		hakios_keep("mtk_gpu: unsupported board; probe skipped");
		return;
	}
	spm = ml_io_map(board->blocks.spm, 0x1000);
	top = ml_io_map(board->blocks.topckgen, 0x1000);
	if (spm == 0 || top == 0) {
		hakios_keep("mtk_gpu: cannot map status registers");
		return;
	}
	status = gpu_status_read(spm, 0x180);
	status2 = gpu_status_read(spm, 0x184);
	mux = gpu_status_read(top, 0x50);
	hakios_keep("mtk_gpu: SPM status %#x status2 %#x", status, status2);
	hakios_keep("mtk_gpu: MFG mux %u gate %u (TOPCKGEN %#x); RGX not read",
	    mux & 3u, (mux >> 7) & 1u, mux);
}

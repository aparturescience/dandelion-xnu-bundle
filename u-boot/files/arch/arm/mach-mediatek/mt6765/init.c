// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek MT6765 / MT6762G SoC initialization for chainloaded U-Boot
 */

#include <config.h>
#include <init.h>
#include <cpu_func.h>
#include <asm/global_data.h>
#include <asm/u-boot.h>
#include <asm/io.h>
#include <asm/system.h>
#include <linux/sizes.h>

DECLARE_GLOBAL_DATA_PTR;

#define MT6765_BANK0_START	0x48000000UL
#define MT6765_BANK0_SIZE	0x27000000UL	/* 624 MB -> 0x6f000000 */
#define MT6765_BANK1_START	0x97000000UL
#define MT6765_BANK1_SIZE	0x28a00000UL	/* 650 MB -> 0xbfa00000 */

#define RAMOOPS_CONSOLE_BASE	0x47d1f000UL
#define PERSISTENT_RAM_SIG	0x43474244U

struct ramoops_buf {
	u32 sig;
	u32 start;
	u32 size;
	u8 data[];
};

/*
 * Reserve generous page table space (256 KB = 64 tables) so simplefb's
 * mmu_map_region() can split 1 GB / 2 MB blocks down to 4 KB pages for
 * the non-2MB-aligned framebuffer at 0x7ec50000 without panicking.
 */
u64 get_page_table_size(void)
{
	return 0x40000;
}

void mt6765_ramoops_log(const char *s)
{
	volatile u32 *hdr = (volatile u32 *)RAMOOPS_CONSOLE_BASE;
	volatile u8 *data = (volatile u8 *)(RAMOOPS_CONSOLE_BASE + 12UL);
	u32 pos;

	if (hdr[0] != PERSISTENT_RAM_SIG) {
		hdr[0] = PERSISTENT_RAM_SIG;
		hdr[1] = 0;
		hdr[2] = 0;
	}
	pos = hdr[2];
	while (*s && pos < 0x3ff00U) {
		data[pos++] = (u8)*s++;
	}
	hdr[1] = pos;
	hdr[2] = pos;
	flush_dcache_range(RAMOOPS_CONSOLE_BASE, RAMOOPS_CONSOLE_BASE + 0x1000);
	flush_dcache_range(RAMOOPS_CONSOLE_BASE + ((pos + 12U) & ~0xfffU),
			   RAMOOPS_CONSOLE_BASE + ((pos + 12U) & ~0xfffU) + 0x1000);
}

int dram_init(void)
{
	/* Disable MediaTek TOPRGU watchdog so it doesn't reset during bootmenu */
	writel(0x22000000, (void *)0x10007000UL);

	mt6765_ramoops_log("[MT6765] dram_init reached!\n");

	gd->ram_base = MT6765_BANK0_START;
	gd->ram_size = MT6765_BANK0_SIZE;

	return 0;
}

int dram_init_banksize(void)
{
	gd->dram[0].start = MT6765_BANK0_START;
	gd->dram[0].size = MT6765_BANK0_SIZE;

#if CONFIG_NR_DRAM_BANKS > 1
	gd->dram[1].start = MT6765_BANK1_START;
	gd->dram[1].size = MT6765_BANK1_SIZE;
#endif

	return 0;
}

phys_addr_t board_get_usable_ram_top(phys_size_t total_size)
{
	return MT6765_BANK0_START + MT6765_BANK0_SIZE;
}

int print_cpuinfo(void)
{
	printf("CPU:   MediaTek MT6762G/MT6765 (8x Cortex-A53)\n");
	return 0;
}

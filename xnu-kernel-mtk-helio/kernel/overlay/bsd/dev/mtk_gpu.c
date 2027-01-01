/*
 * MediaTek MT6765 (dandelion) PowerVR GE8320 (Rogue, BVNC 22.87.104.18) kernel driver.
 *
 *   mtk_gpu=1  Read-only probe of SPM, TOPCKGEN, APMIXED MFGPLL, and MT6357 VCORE.
 *   mtk_gpu=2  Stage 1: VCORE >= 800 mV, MFGPLL 450 MHz, CLK_TOP_MFG_SEL -> MFGPLL,
 *              SPM MFG_ASYNC -> MFG (+ INFRA bus protect release) -> MFG_CORE0,
 *              read ROGUE_CR_CORE_ID / PBVNC (22.87.104.18).
 *   mtk_gpu=3  Stage 2: Everything in Stage 1 + embed & load rogue_22.87.104.18_v1.fw
 *              into MIPS 4K page table (16 KB = 1 XNU page), configure MIPS wrapper +
 *              BRN 63553 REMAP5 + MT6765 SLC bypass + AXI-ACE, clear SYS_BUS_SECURE,
 *              boot MIPS firmware until fwif_sysinit->firmware_started == 1, and send
 *              a live KCCB HEALTH_CHECK command via MTS_SCHEDULE!
 *
 * Register offsets and FWIF layouts match Linux drivers/gpu/drm/imagination/ (pvr_rogue_*).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/hakios_input.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include "hakios_board.h"
#include "mtk_gpu_pvr.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);
extern void pmap_set_cache_attributes(ppnum_t pn, unsigned int cacheattr);
extern unsigned int pmap_cache_attributes(ppnum_t pn);
extern void hakios_keep(const char *format, ...) __printflike(1, 2);

#define PVR_WIMG_DEFAULT 0x2u /* VM_WIMG_COPYBACK */
#define PVR_WIMG_WCOMB   0x6u /* VM_WIMG_WCOMB (Normal Non-Cacheable / Write-Combine) */
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge,
    void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);

SYSCTL_DECL(_kern_hakios);

static uint32_t g_pvr_stage;
static uint32_t g_pvr_clk_mhz;
static uint32_t g_pvr_vcore_mv;
static uint32_t g_pvr_core_id;
static uint32_t g_pvr_fw_started;
static uint32_t g_pvr_kccb_ok;
static uint32_t g_pvr_irqs;
static uint32_t g_pvr_irq_masked;
static uint32_t g_pvr_mmu_dirty;
static uint32_t g_pvr_slc_en = 0u;
static uint32_t g_pvr_ace_noncoh = 1u;
static bool g_pvr_slc_flush_ok;
static uint64_t g_pvr_bvnc_packed;
static bool g_pvr_ready;
static char g_pvr_bvnc[32] = "none";
static vm_offset_t g_rgx_base;
static vm_offset_t g_mfgcfg_base;

SYSCTL_UINT(_kern_hakios, OID_AUTO, pvr, CTLFLAG_RD | CTLFLAG_LOCKED, &g_pvr_stage, 0,
    "PowerVR GE8320 stage (1=probe..5=FW booted, 6=MMU+KCCB, 7=HakiosPVR ready)");
SYSCTL_UINT(_kern_hakios, OID_AUTO, pvr_clk_mhz, CTLFLAG_RD | CTLFLAG_LOCKED, &g_pvr_clk_mhz, 0,
    "PowerVR MFGPLL clock in MHz");
SYSCTL_UINT(_kern_hakios, OID_AUTO, pvr_vcore_mv, CTLFLAG_RD | CTLFLAG_LOCKED, &g_pvr_vcore_mv, 0,
    "MT6357 VCORE voltage in mV");
SYSCTL_UINT(_kern_hakios, OID_AUTO, pvr_core_id, CTLFLAG_RD | CTLFLAG_LOCKED, &g_pvr_core_id, 0,
    "ROGUE_CR_CORE_ID raw 32-bit value");
SYSCTL_UINT(_kern_hakios, OID_AUTO, pvr_fw_started, CTLFLAG_RD | CTLFLAG_LOCKED, &g_pvr_fw_started, 0,
    "1 when PowerVR MIPS firmware reported firmware_started");
SYSCTL_UINT(_kern_hakios, OID_AUTO, pvr_kccb_ok, CTLFLAG_RD | CTLFLAG_LOCKED, &g_pvr_kccb_ok, 0,
    "Number of KCCB commands executed by MIPS firmware");
SYSCTL_UINT(_kern_hakios, OID_AUTO, pvr_irqs, CTLFLAG_RD | CTLFLAG_LOCKED, &g_pvr_irqs, 0,
    "Hardware GIC SPI 259 (INTID 291) interrupts received from PowerVR MIPS FW");
SYSCTL_UINT(_kern_hakios, OID_AUTO, pvr_slc, CTLFLAG_RD | CTLFLAG_LOCKED, &g_pvr_slc_en, 0,
    "1 when PowerVR GE8320 64 KB SLC is enabled (boot-arg pvr_slc=0 forces bypass)");
SYSCTL_STRING(_kern_hakios, OID_AUTO, pvr_bvnc, CTLFLAG_RD | CTLFLAG_LOCKED, g_pvr_bvnc, sizeof(g_pvr_bvnc),
    "PowerVR Rogue BVNC identifier");

/* Embed rogue_22.87.104.18_v1.fw (116 KiB) for MT6765 bring-up. */
#if defined(MT6765)
__asm__(
	".section __DATA,__const\n"
	".p2align 4\n"
	".globl _pvr_fw_blob_start\n"
	"_pvr_fw_blob_start:\n"
	".incbin \"../../../../../../xnu-kernel-mtk-helio/fw/rogue_22.87.104.18_v1.fw\"\n"
	".globl _pvr_fw_blob_end\n"
	"_pvr_fw_blob_end:\n"
	".text\n"
);
extern const uint8_t pvr_fw_blob_start[];
extern const uint8_t pvr_fw_blob_end[];
#endif

/* ---- MMIO helpers ---- */

static inline uint32_t
rd32(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
wr32(vm_offset_t base, uint32_t off, uint32_t val)
{
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline uint64_t
rd64(vm_offset_t base, uint32_t off)
{
	return *(volatile uint64_t *)(base + off);
}

static inline void
wr64(vm_offset_t base, uint32_t off, uint64_t val)
{
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint64_t *)(base + off) = val;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static bool
wait_for32(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t want, uint32_t ms)
{
	for (uint32_t us = 0; us < ms * 1000u; us += 10u) {
		if ((rd32(base, off) & mask) == want) {
			return true;
		}
		delay(10);
	}
	return (rd32(base, off) & mask) == want;
}

/* ---- PMIC MT6357 VCORE via PWRAP WACS2 ---- */

#define PWRAP_WACS2_CMD         0x0c20u
#define PWRAP_WACS2_RDATA       0x0c24u
#define PWRAP_WACS2_VLDCLR      0x0c28u
#define PWRAP_FSM_IDLE          0u
#define PWRAP_FSM_WFVLDCLR      6u
#define PWRAP_POLL_LIMIT        200000u

#define MT6357_BUCK_VCORE_DBG0  0x1522u
#define MT6357_BUCK_VCORE_ELR0  0x152au
#define MT6357_VCORE_MIN_UV     518750u
#define MT6357_VCORE_STEP_UV    6250u
#define MT6357_VCORE_TARGET_SEL 0x2du   /* 800 mV */

static bool
pwrap_read16_locked(vm_offset_t pwrap, uint32_t addr, uint16_t *out)
{
	uint32_t spin;
	for (spin = 0; spin < PWRAP_POLL_LIMIT; spin++) {
		if (((rd32(pwrap, PWRAP_WACS2_RDATA) >> 16) & 7u) == PWRAP_FSM_IDLE) {
			break;
		}
	}
	if (spin == PWRAP_POLL_LIMIT) {
		return false;
	}
	wr32(pwrap, PWRAP_WACS2_CMD, (addr >> 1) << 16);
	for (spin = 0; spin < PWRAP_POLL_LIMIT; spin++) {
		if (((rd32(pwrap, PWRAP_WACS2_RDATA) >> 16) & 7u) == PWRAP_FSM_WFVLDCLR) {
			break;
		}
	}
	if (spin == PWRAP_POLL_LIMIT) {
		return false;
	}
	*out = (uint16_t)(rd32(pwrap, PWRAP_WACS2_RDATA) & 0xffffu);
	wr32(pwrap, PWRAP_WACS2_VLDCLR, 1u);
	return true;
}

static bool
pwrap_write16_locked(vm_offset_t pwrap, uint32_t addr, uint16_t val)
{
	uint32_t spin;
	for (spin = 0; spin < PWRAP_POLL_LIMIT; spin++) {
		if (((rd32(pwrap, PWRAP_WACS2_RDATA) >> 16) & 7u) == PWRAP_FSM_IDLE) {
			break;
		}
	}
	if (spin == PWRAP_POLL_LIMIT) {
		return false;
	}
	wr32(pwrap, PWRAP_WACS2_CMD, (1u << 31) | ((addr >> 1) << 16) | val);
	for (spin = 0; spin < PWRAP_POLL_LIMIT; spin++) {
		if (((rd32(pwrap, PWRAP_WACS2_RDATA) >> 16) & 7u) == PWRAP_FSM_IDLE) {
			return true;
		}
	}
	return false;
}

static uint32_t
vcore_sel_to_mv(uint16_t sel)
{
	return (MT6357_VCORE_MIN_UV + (uint32_t)(sel & 0x7fu) * MT6357_VCORE_STEP_UV) / 1000u;
}

static bool
mt6357_vcore_check_or_raise(vm_offset_t pwrap, bool allow_raise, uint32_t *mv_out)
{
	uint16_t dbg = 0, elr = 0;
	bool ok;

	mtk_pwrap_lock();
	ok = pwrap_read16_locked(pwrap, MT6357_BUCK_VCORE_DBG0, &dbg) &&
	    pwrap_read16_locked(pwrap, MT6357_BUCK_VCORE_ELR0, &elr);
	if (ok && allow_raise) {
		uint16_t cur = dbg & 0x7fu;
		if (cur < MT6357_VCORE_TARGET_SEL) {
			for (uint16_t s = cur + 1u; s <= MT6357_VCORE_TARGET_SEL; s++) {
				if (!pwrap_write16_locked(pwrap, MT6357_BUCK_VCORE_ELR0, (elr & ~0x7fu) | s)) {
					ok = false;
					break;
				}
				delay(10);
			}
			delay(100);
			if (ok) {
				ok = pwrap_read16_locked(pwrap, MT6357_BUCK_VCORE_DBG0, &dbg);
			}
		}
	}
	mtk_pwrap_unlock();

	if (ok && mv_out != NULL) {
		*mv_out = vcore_sel_to_mv(dbg);
	}
	return ok;
}

/* ---- APMIXED MFGPLL & TOPCKGEN CLK_TOP_MFG_SEL ---- */

#define APMIXED_MFGPLL_CON0     0x024cu
#define APMIXED_MFGPLL_CON1     0x0250u
#define APMIXED_MFGPLL_PWR_CON0 0x0258u
#define PLL_PWR_ON              (1u << 0)
#define PLL_ISO_EN              (1u << 1)
#define PLL_BASE_EN             (1u << 0)
#define PLL_PCW_CHG             (1u << 31)

#define TOP_CLK_CFG_UPDATE      0x0004u
#define TOP_CLK_CFG_1           0x0050u
#define TOP_CLK_CFG_1_SET       0x0054u
#define TOP_CLK_CFG_1_CLR       0x0058u

static uint32_t
pll_con1_to_mhz(uint32_t con1)
{
	uint32_t posdiv = 1u << ((con1 >> 24) & 7u);
	return (uint32_t)(((uint64_t)(con1 & 0x3fffffu) * 26u) / (1u << 14) / posdiv);
}

static uint32_t
mfgpll_enable_650mhz(vm_offset_t apmixed)
{
	/* VCO = 2600 MHz, posdiv = 4 (2 << 24) -> 650 MHz @ VCORE 800 mV (stock MT6765 top OPP). */
	uint32_t pcw = ((2600u << 14) / 26u) & 0x3fffffu;
	uint32_t con1 = (2u << 24) | pcw;

	wr32(apmixed, APMIXED_MFGPLL_PWR_CON0, rd32(apmixed, APMIXED_MFGPLL_PWR_CON0) | PLL_PWR_ON);
	delay(2);
	wr32(apmixed, APMIXED_MFGPLL_PWR_CON0, rd32(apmixed, APMIXED_MFGPLL_PWR_CON0) & ~PLL_ISO_EN);
	delay(2);
	wr32(apmixed, APMIXED_MFGPLL_CON1, con1);
	delay(1);
	wr32(apmixed, APMIXED_MFGPLL_CON0, rd32(apmixed, APMIXED_MFGPLL_CON0) | PLL_BASE_EN);
	delay(30);
	wr32(apmixed, APMIXED_MFGPLL_CON1, con1 | PLL_PCW_CHG);
	delay(30);

	return pll_con1_to_mhz(rd32(apmixed, APMIXED_MFGPLL_CON1));
}

/* ---- SPM MT6765 MFG power domains ---- */

#define SPM_PWR_STATUS          0x0180u
#define SPM_PWR_STATUS_2ND      0x0184u
#define SPM_PWR_RST_B           (1u << 0)
#define SPM_PWR_ISO             (1u << 1)
#define SPM_PWR_ON              (1u << 2)
#define SPM_PWR_ON_2ND          (1u << 3)
#define SPM_PWR_CLK_DIS         (1u << 4)
#define SPM_SRAM_PDN            (1u << 8)
#define SPM_SRAM_PDN_ACK        (1u << 12)
#define INFRA_TOPAXI_PROT_CLR   0x02a4u

struct mfg_domain {
	const char *name;
	uint32_t ctl_offs;
	uint32_t sta_mask;
	bool has_sram;
};

static const struct mfg_domain mt6765_mfg_domains[3] = {
	{ "MFG_ASYNC", 0x334u, 1u << 23, false },
	{ "MFG",       0x338u, 1u << 4,  true  },
	{ "MFG_CORE0", 0x34cu, 1u << 7,  true  },
};

static bool
spm_domain_on(vm_offset_t spm, const struct mfg_domain *d)
{
	uint32_t c = d->ctl_offs, bit = d->sta_mask;

	wr32(spm, c, rd32(spm, c) | SPM_PWR_ON);
	wr32(spm, c, rd32(spm, c) | SPM_PWR_ON_2ND);
	if (!wait_for32(spm, SPM_PWR_STATUS, bit, bit, 20) ||
	    !wait_for32(spm, SPM_PWR_STATUS_2ND, bit, bit, 20)) {
		return false;
	}
	wr32(spm, c, rd32(spm, c) & ~SPM_PWR_CLK_DIS);
	wr32(spm, c, rd32(spm, c) & ~SPM_PWR_ISO);
	wr32(spm, c, rd32(spm, c) | SPM_PWR_RST_B);
	if (d->has_sram) {
		wr32(spm, c, rd32(spm, c) & ~SPM_SRAM_PDN);
		if (!wait_for32(spm, c, SPM_SRAM_PDN_ACK, 0, 20)) {
			return false;
		}
	}
	return true;
}

/* ---- PowerVR Rogue GE8320 CR registers ---- */

#define ROGUE_CR_CLK_STATUS             0x0008u
#define ROGUE_CR_CORE_ID                0x0018u
#define ROGUE_CR_CORE_ID_PBVNC          0x0020u
#define ROGUE_CR_CORE_REVISION          0x0028u
#define ROGUE_CR_SOFT_RESET             0x0100u

#define ROGUE_CR_MIPS_WRAPPER_CONFIG    0x0810u
#define ROGUE_CR_MIPS_ADDR_REMAP1_CFG1  0x0818u
#define ROGUE_CR_MIPS_ADDR_REMAP1_CFG2  0x0820u
#define ROGUE_CR_MIPS_ADDR_REMAP2_CFG1  0x0828u
#define ROGUE_CR_MIPS_ADDR_REMAP2_CFG2  0x0830u
#define ROGUE_CR_MIPS_ADDR_REMAP3_CFG1  0x0838u
#define ROGUE_CR_MIPS_ADDR_REMAP3_CFG2  0x0840u
#define ROGUE_CR_MIPS_ADDR_REMAP5_CFG1  0x0858u
#define ROGUE_CR_MIPS_ADDR_REMAP5_CFG2  0x0860u
#define ROGUE_CR_MIPS_WRAPPER_IRQ_EN    0x08a0u
#define ROGUE_CR_MIPS_WRAPPER_IRQ_STAT  0x08a8u
#define ROGUE_CR_MIPS_WRAPPER_IRQ_CLR   0x08b0u
#define ROGUE_CR_MIPS_DEBUG_CONFIG      0x08d8u

#define ROGUE_CR_MTS_SCHEDULE           0x0b00u
#define ROGUE_CR_MTS_GARTEN_WRAPPER_CFG 0x0b50u

#define ROGUE_CR_SLC_CTRL_MISC          0x3800u
#define ROGUE_CR_SLC_CTRL_BYPASS        0x3828u
/* Bypass SLC for MMU page-table walks (DM_MMU + REQ_MMU_PC/PD/PT) and Host/FW
 * (DM_HOST_META + REQ_HOST/META) while keeping all graphics DMs cached in SLC. */
#define PVR_SLC_BYPASS_MMU_FW_MASK      0x0000000000003E30ULL
#define ROGUE_CR_AXI_ACE_LITE_CONFIG    0x38c0u
#define ROGUE_CR_SYS_BUS_SECURE         0xa100u

/* GE8320 (22.87.104.18) has PBE2_IN_XE + SYS_BUS_SECURE_RESET + MIPS + BRN 63553 */
#define ROGUE_SOFT_RESET_PBE2_XE_FULL   0xFFEFFFFFFFFFFC3DULL
#define ROGUE_SOFT_RESET_RASCALDUSTS    0x000001F8E0000000ULL /* RASCAL | DUST_A..H */
#define ROGUE_SOFT_RESET_GARTEN         0x0000000100000000ULL

/* ---- Stage 2: MIPS FW image + 4K Page Table + FWIF structures ---- */

#if defined(MT6765)

#define PVR_MIPS_FW_HEAP_BASE           0xC0000000u
#define PVR_MIPS_FW_HEAP_SIZE           (16u * 1024u * 1024u) /* 16 MB */
#define PVR_MIPS_FW_HEAP_MASK           (PVR_MIPS_FW_HEAP_SIZE - 1u)
#define PVR_MIPS_PAGE_SIZE              4096u
#define PVR_MIPS_PAGE_SHIFT             12u
#define PVR_MIPS_PT_ENTRIES             (PVR_MIPS_FW_HEAP_SIZE / PVR_MIPS_PAGE_SIZE) /* 4096 -> 16 KB */
#define PVR_MIPS_PTE_PFN_MASK_36        0x3FFFFFC0u
#define PVR_MIPS_PTE_DVG_UNCACHED       0x00000017u /* DIRTY|VALID|GLOBAL | UNCACHED(2)<<3 */

#define PVR_CONFIG_HEAP_OFF             (PVR_MIPS_FW_HEAP_SIZE - 3u * 65536u) /* 0x00FD0000 */
#define PVR_CONN_CTL_OFF                (PVR_CONFIG_HEAP_OFF + 0x00000u)      /* 0xC0FD0000 */
#define PVR_OSINIT_OFF                  (PVR_CONFIG_HEAP_OFF + 0x10000u)      /* 0xC0FE0000 */
#define PVR_SYSINIT_OFF                 (PVR_CONFIG_HEAP_OFF + 0x20000u)      /* 0xC0FF0000 */

#define PVR_KCCB_NUM_CMDS               128u
#define PVR_FWCCB_NUM_CMDS              32u
#define PVR_TRACE_DWORDS                12000u

#define MT6765_SYSIRQ_PA                0x10200000ULL
#define MT6765_SYSIRQ_BASE_OFF          0x0a80u
#define MT6765_RGX_SPI                  259u
#define MT6765_RGX_INTID                (32u + MT6765_RGX_SPI) /* 291 */

#define PVR_MMU_SYNC_LEVEL_2_FLAGS      0x0400081fu /* PT|PD|PC|TLB|PMTLB|CTX_ALL|INTERRUPT */

struct pvr_fw_info_hdr {
	uint32_t info_version;
	uint32_t header_len;
	uint32_t layout_entry_num;
	uint32_t layout_entry_size;
	uint64_t bvnc;
	uint32_t fw_page_size;
	uint32_t flags;
	uint16_t fw_ver_major;
	uint16_t fw_ver_minor;
	uint32_t fw_ver_build;
	uint32_t device_info_size;
	uint32_t padding;
};

struct pvr_fw_layout_ent {
	uint32_t id;
	uint32_t type;
	uint32_t base_addr;
	uint32_t max_size;
	uint32_t alloc_size;
	uint32_t alloc_offset;
};

struct elf32_ehdr_pvr {
	uint8_t  e_ident[16];
	uint16_t e_type, e_machine;
	uint32_t e_version, e_entry, e_phoff, e_shoff, e_flags;
	uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
};

struct elf32_phdr_pvr {
	uint32_t p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align;
};

struct rogue_mipsfw_boot_data_xnu {
	uint64_t stack_phys_addr;
	uint64_t reg_base;
	uint64_t pt_phys_addr[4];
	uint32_t pt_log2_page_size;
	uint32_t pt_num_pages;
	uint32_t reserved1;
	uint32_t reserved2;
};

static LCK_GRP_DECLARE(pvr_lock_group, "hakios-pvr");
static LCK_MTX_DECLARE(pvr_fw_lock, &pvr_lock_group);
static LCK_MTX_DECLARE(pvr_kccb_lock, &pvr_lock_group);

static uint32_t *g_mips_pt;
static uint64_t  g_mips_pt_pa;
/* 4 KB page bitmap over the 16 MB MIPS FW heap (4096 pages = 512 bytes) */
static uint8_t   g_fw_heap_bmp[PVR_MIPS_PT_ENTRIES / 8u];
static int       g_pvr_irq_event;

static struct pvr_fw_obj g_fw_code, g_fw_data;
static struct pvr_fw_obj g_conn_ctl, g_osinit, g_sysinit;
static struct pvr_fw_obj g_sysdata, g_osdata, g_runtime_cfg, g_gpu_util, g_hwrinfo, g_power_sync, g_fault_page;
static struct pvr_fw_obj g_mmucache_sync;
static struct pvr_fw_obj g_trace_ctl, g_trace_buf[2];
static struct pvr_fw_obj g_kccb_ctl, g_kccb, g_kccb_rtn;
static struct pvr_fw_obj g_fwccb_ctl, g_fwccb;

static inline void
w32_off(vm_offset_t base, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(base + off) = val;
}

static inline void
w64_off(vm_offset_t base, uint32_t off, uint64_t val)
{
	*(volatile uint64_t *)(base + off) = val;
}

static inline uint32_t
r32_off(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline uint64_t
r64_off(vm_offset_t base, uint32_t off)
{
	return *(volatile uint64_t *)(base + off);
}

static inline bool
fw_bmp_test(uint32_t pfn)
{
	return (g_fw_heap_bmp[pfn >> 3] & (1u << (pfn & 7u))) != 0;
}

static inline void
fw_bmp_set(uint32_t pfn)
{
	g_fw_heap_bmp[pfn >> 3] |= (uint8_t)(1u << (pfn & 7u));
}

static inline void
fw_bmp_clr(uint32_t pfn)
{
	g_fw_heap_bmp[pfn >> 3] &= (uint8_t)~(1u << (pfn & 7u));
}

static bool
pvr_alloc_wc_pages(vm_offset_t *va_out, uint32_t size)
{
	vm_offset_t va = 0;
	if (kmem_alloc(kernel_map, &va, size, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	for (uint32_t off = 0; off < size; off += (uint32_t)PAGE_SIZE) {
		uint64_t pa = kvtophys(va + off);
		if (pa != 0) {
			pmap_set_cache_attributes((ppnum_t)(pa >> PAGE_SHIFT), PVR_WIMG_WCOMB);
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
	*va_out = va;
	return true;
}

static void
pvr_free_wc_pages(vm_offset_t va, uint32_t size)
{
	if (va == 0) {
		return;
	}
	for (uint32_t off = 0; off < size; off += (uint32_t)PAGE_SIZE) {
		uint64_t pa = kvtophys(va + off);
		if (pa != 0) {
			pmap_set_cache_attributes((ppnum_t)(pa >> PAGE_SHIFT), PVR_WIMG_DEFAULT);
		}
	}
	kmem_free(kernel_map, va, size);
}

static bool
pvr_fw_alloc_at_locked(struct pvr_fw_obj *obj, uint32_t fw_off, uint32_t byte_size)
{
	uint32_t map_sz = (byte_size + PVR_MIPS_PAGE_SIZE - 1u) & ~(PVR_MIPS_PAGE_SIZE - 1u);
	uint32_t alloc_sz = (map_sz + (uint32_t)PAGE_SIZE - 1u) & ~((uint32_t)PAGE_SIZE - 1u);
	vm_offset_t va = 0;

	if (map_sz == 0 || fw_off + map_sz > PVR_MIPS_FW_HEAP_SIZE) {
		return false;
	}
	if (!pvr_alloc_wc_pages(&va, alloc_sz)) {
		return false;
	}
	obj->va = va;
	obj->size = alloc_sz;
	obj->map_size = map_sz;
	obj->fw_off = fw_off;
	obj->fw_addr = PVR_MIPS_FW_HEAP_BASE | (fw_off & PVR_MIPS_FW_HEAP_MASK);

	/* Map every 4K sub-page into MIPS flat 4K page table (uncached DVG) and mark bitmap. */
	uint32_t start_pfn = fw_off >> PVR_MIPS_PAGE_SHIFT;
	uint32_t npages = map_sz >> PVR_MIPS_PAGE_SHIFT;
	for (uint32_t i = 0; i < npages; i++) {
		uint64_t pa = kvtophys(va + (vm_offset_t)(i * PVR_MIPS_PAGE_SIZE));
		uint32_t pte = (uint32_t)(((pa >> PVR_MIPS_PAGE_SHIFT) << 6) & PVR_MIPS_PTE_PFN_MASK_36);
		pte |= PVR_MIPS_PTE_DVG_UNCACHED;
		g_mips_pt[start_pfn + i] = pte;
		fw_bmp_set(start_pfn + i);
	}
	__asm__ volatile("dsb sy" ::: "memory");
	return true;
}

static bool
pvr_fw_alloc_at(struct pvr_fw_obj *obj, uint32_t fw_off, uint32_t byte_size)
{
	bool ok;
	lck_mtx_lock(&pvr_fw_lock);
	ok = pvr_fw_alloc_at_locked(obj, fw_off, byte_size);
	lck_mtx_unlock(&pvr_fw_lock);
	return ok;
}

bool mtk_pvr_mmu_flush(void);

static uint32_t g_fw_cursor;

bool
mtk_pvr_fw_alloc_obj(struct pvr_fw_obj *obj, uint32_t byte_size)
{
	uint32_t map_sz = (byte_size + PVR_MIPS_PAGE_SIZE - 1u) & ~(PVR_MIPS_PAGE_SIZE - 1u);
	/* Align every dynamic FW object to even 8 KB MIPS TLB pairs so no two objects share a TLB entry! */
	uint32_t need = ((map_sz >> PVR_MIPS_PAGE_SHIFT) + 1u) & ~1u;
	uint32_t first_pfn = 0x00100000u >> PVR_MIPS_PAGE_SHIFT; /* +1 MB, past code/data (even) */
	uint32_t limit_pfn = PVR_CONFIG_HEAP_OFF >> PVR_MIPS_PAGE_SHIFT;
	bool ok = false;

	if (need == 0 || g_mips_pt == NULL) {
		return false;
	}
	lck_mtx_lock(&pvr_fw_lock);
	if (g_fw_cursor < first_pfn || g_fw_cursor >= limit_pfn) {
		g_fw_cursor = first_pfn;
	}
	g_fw_cursor &= ~1u;
	/* Round-robin across the FW heap in 8 KB (even PFN) steps so freed fw_addrs aren't immediately reused. */
	for (uint32_t pass = 0; pass < 2u && !ok; pass++) {
		uint32_t start_p = (pass == 0) ? g_fw_cursor : first_pfn;
		uint32_t end_p = (pass == 0) ? limit_pfn : g_fw_cursor;
		uint32_t run = 0, start = start_p;
		for (uint32_t p = start_p; p + 1u < end_p; p += 2u) {
			if (!fw_bmp_test(p) && !fw_bmp_test(p + 1u)) {
				if (run == 0) {
					start = p;
				}
				run += 2u;
				if (run >= need) {
					ok = pvr_fw_alloc_at_locked(obj, start << PVR_MIPS_PAGE_SHIFT,
					    need << PVR_MIPS_PAGE_SHIFT);
					if (ok) {
						g_fw_cursor = p + 2u;
					}
					break;
				}
			} else {
				run = 0;
			}
		}
	}
	lck_mtx_unlock(&pvr_fw_lock);
	if (ok && g_pvr_fw_started) {
		/* The firmware does not touch a new FW object before the next submit, and
		 * handleSubmitJobs() flushes the MMU once before kicking work.  Marking it
		 * dirty here avoids a synchronous KCCB MMUCACHE wait per FW object
		 * (context / free list / HWRT creation allocates 3-9 objects at a time). */
		os_atomic_store(&g_pvr_mmu_dirty, 1u, release);
	}
	if (!ok) {
		hakios_keep("mtk_gpu: FW heap allocation failed (size=%u need_pages=%u cursor=%u)",
		    byte_size, need, g_fw_cursor);
	}
	return ok;
}

void
mtk_pvr_fw_free_obj(struct pvr_fw_obj *obj)
{
	if (obj == NULL || obj->va == 0) {
		return;
	}
	lck_mtx_lock(&pvr_fw_lock);
	uint32_t start_pfn = obj->fw_off >> PVR_MIPS_PAGE_SHIFT;
	uint32_t npages = obj->map_size >> PVR_MIPS_PAGE_SHIFT;
	for (uint32_t i = 0; i < npages; i++) {
		g_mips_pt[start_pfn + i] = 0u;
		fw_bmp_clr(start_pfn + i);
	}
	__asm__ volatile("dsb sy" ::: "memory");
	vm_offset_t va = obj->va;
	uint32_t size = obj->size;
	bzero(obj, sizeof(*obj));
	lck_mtx_unlock(&pvr_fw_lock);
	if (g_pvr_fw_started) {
		os_atomic_store(&g_pvr_mmu_dirty, 1u, release);
	}
	pvr_free_wc_pages(va, size);
}

void
mtk_pvr_fw_flush(vm_offset_t va, size_t len)
{
	if (va != 0 && len != 0) {
		FlushPoC_DcacheRegion(va, len);
	}
}

uint32_t
mtk_pvr_fw_used_pages(void)
{
	uint32_t used = 0;
	for (uint32_t i = 0; i < sizeof(g_fw_heap_bmp); i++) {
		used += (uint32_t)__builtin_popcount((unsigned)g_fw_heap_bmp[i]);
	}
	return used;
}

uint32_t
mtk_pvr_fw_lookup_pte(uint32_t fw_addr)
{
	if (g_mips_pt == NULL || (fw_addr & 0xFF000000u) != PVR_MIPS_FW_HEAP_BASE) {
		return 0u;
	}
	uint32_t pfn = (fw_addr & PVR_MIPS_FW_HEAP_MASK) >> PVR_MIPS_PAGE_SHIFT;
	return g_mips_pt[pfn];
}

uint64_t
mtk_pvr_va_par(vm_offset_t va)
{
	uint64_t par = 0;
	__asm__ volatile(
	    "at s1e1r, %1\n\t"
	    "isb\n\t"
	    "mrs %0, par_el1\n\t"
	    : "=r"(par)
	    : "r"(va)
	    : "memory");
	return par;
}

static bool
pvr_fw_alloc(struct pvr_fw_obj *obj, uint32_t byte_size)
{
	return mtk_pvr_fw_alloc_obj(obj, byte_size);
}

static void
pvr_fw_flush_obj(const struct pvr_fw_obj *obj)
{
	if (obj->va != 0) {
		FlushPoC_DcacheRegion(obj->va, obj->size);
	}
}

/* ---- Stage 3A: GIC SPI 259 (INTID 291) + KCCB ring + FWCCB drain ---- */

static void
pvr_irq_handler(void *context, uint32_t intid)
{
	(void)context;
	uint32_t st = rd32(g_rgx_base, ROGUE_CR_MIPS_WRAPPER_IRQ_STAT);
	if ((st & 1u) == 0) {
		/* Spurious/wrong polarity safety valve: never allow an IRQ storm to freeze XNU. */
		g_pvr_irq_masked = 1;
		gic_v3_spi_mask(intid);
		return;
	}
	for (unsigned tries = 0; tries < 4u; tries++) {
		wr32(g_rgx_base, ROGUE_CR_MIPS_WRAPPER_IRQ_CLR, 1u);
		st = rd32(g_rgx_base, ROGUE_CR_MIPS_WRAPPER_IRQ_STAT);
		if ((st & 1u) == 0) {
			break;
		}
	}
	if ((st & 1u) != 0) {
		g_pvr_irq_masked = 2;
		gic_v3_spi_mask(intid);
		return;
	}
	os_atomic_inc(&g_pvr_irqs, release);
	thread_wakeup((event_t)&g_pvr_irq_event);
}

static bool
pvr_attach_irq(void)
{
	vm_offset_t sysirq_page = ml_io_map(MT6765_SYSIRQ_PA, PAGE_SIZE);
	if (sysirq_page == 0) {
		hakios_keep("mtk_gpu: cannot map sysirq @ %#llx", (unsigned long long)MT6765_SYSIRQ_PA);
		return false;
	}
	/*
	 * MT6765 RGX IRQ is <GIC_SPI 259 IRQ_TYPE_LEVEL_LOW> (mt6765.dtsi).
	 * sysirq INTPOL base is 0x10200a80; word = 259/32 = 8 (+0x20 -> 0xaa0), bit = 259&31 = 3.
	 * Setting bit 3 inverts active-low to active-high for GICv3.
	 */
	uint32_t pol_off = MT6765_SYSIRQ_BASE_OFF + (MT6765_RGX_SPI / 32u) * 4u;
	uint32_t pol_bit = 1u << (MT6765_RGX_SPI & 31u);
	uint32_t pol_before = rd32(sysirq_page, pol_off);
	wr32(sysirq_page, pol_off, pol_before | pol_bit);

	/* Clear any stale pending MIPS wrapper IRQ, then enable it and attach GICv3 INTID 291. */
	wr32(g_rgx_base, ROGUE_CR_MIPS_WRAPPER_IRQ_CLR, 1u);
	wr32(g_rgx_base, ROGUE_CR_MIPS_WRAPPER_IRQ_EN, 1u);
	kern_return_t kr = gic_v3_spi_attach(MT6765_RGX_INTID, false, pvr_irq_handler, NULL);
	if (kr != KERN_SUCCESS) {
		hakios_keep("mtk_gpu: gic_v3_spi_attach(%u) failed (%d)", MT6765_RGX_INTID, kr);
		return false;
	}
	return true;
}

static uint32_t g_fl_recon_ids[18];
static uint32_t g_fl_recon_cnt;

static void
pvr_fwccb_drain(void)
{
	if (g_fwccb_ctl.va == 0) {
		return;
	}
	__asm__ volatile("dmb ld" ::: "memory");
	uint32_t roff = r32_off(g_fwccb_ctl.va, 128u);
	uint32_t woff = r32_off(g_fwccb_ctl.va, 0u);
	uint32_t mask = r32_off(g_fwccb_ctl.va, 132u);
	if (roff != woff) {
		uint32_t cur = roff & mask;
		for (uint32_t n = 0; n < 8u && cur != (woff & mask); n++) {
			uint8_t *msg = (uint8_t *)g_fwccb.va + (size_t)cur * PVR_CCB_CMD_SIZE;
			__asm__ volatile("dmb ld" ::: "memory");
			uint32_t m0 = r32_off((vm_offset_t)msg, 0u);
			uint32_t m1 = r32_off((vm_offset_t)msg, 4u);
			uint32_t m2 = r32_off((vm_offset_t)msg, 8u);
			uint32_t m3 = r32_off((vm_offset_t)msg, 12u);
			if (m0 == PVR_FWCCB_CMD_CTX_RESET_NOTIFY) {
				uint32_t dm = r32_off((vm_offset_t)msg, 16u);
				uint32_t jref = r32_off((vm_offset_t)msg, 20u);
				uint32_t rflags = r32_off((vm_offset_t)msg, 24u);
				uint64_t pc = r64_off((vm_offset_t)msg, 32u);
				uint64_t fa = r64_off((vm_offset_t)msg, 40u);
				hakios_keep("mtk_gpu: FWCCB[%u] CTX_RESET ctx=%u rsn=%u dm=%u jref=%u fl=%#x pc=%#llx fa=%#llx",
				    cur, m2, m3, dm, jref, rflags, (unsigned long long)pc, (unsigned long long)fa);
			} else if (m0 == PVR_FWCCB_CMD_FREELIST_RECON) {
				uint32_t cnt = m2 > 18u ? 18u : m2;
				uint32_t id0 = r32_off((vm_offset_t)msg, 16u);
				uint32_t id1 = r32_off((vm_offset_t)msg, 20u);
				uint32_t id2 = r32_off((vm_offset_t)msg, 24u);
				for (uint32_t k = 0; k < cnt; k++) {
					g_fl_recon_ids[k] = r32_off((vm_offset_t)msg, 16u + k * 4u);
				}
				g_fl_recon_cnt = cnt;
				hakios_keep("mtk_gpu: FWCCB[%u] FL_RECON cnt=%u hwr=%u ids=%u/%u/%u",
				    cur, m2, m3, id0, id1, id2);
			} else if (m0 == (112u | PVR_CMD_MAGIC_SHIFTED)) {
				uint32_t pte = 0u;
				if (g_mips_pt != NULL && (m2 & 0xFF000000u) == PVR_MIPS_FW_HEAP_BASE) {
					uint32_t pfn = (m2 & PVR_MIPS_FW_HEAP_MASK) >> PVR_MIPS_PAGE_SHIFT;
					pte = g_mips_pt[pfn];
				}
				hakios_keep("mtk_gpu: FWCCB[%u] FW_PF fa=%#x:%#x pte=%#x cur=%#x",
				    cur, m3, m2, pte, g_fw_cursor << PVR_MIPS_PAGE_SHIFT);
			} else if (m0 == (109u | PVR_CMD_MAGIC_SHIFTED)) {
				static uint32_t g_restart_logged;
				hakios_keep("mtk_gpu: FWCCB[%u] REQUEST_GPU_RESTART flags=%#x d0=%#x d1=%#x", cur, m1, m2, m3);
				if (g_restart_logged++ == 0 && g_hwrinfo.va != 0) {
					FlushPoC_DcacheRegion(g_hwrinfo.va, 2336u);
					hakios_keep("mtk_gpu: HWR req=%#llx mmu=%#llx pc=%#llx fr=%u hwrt=%#x num=%u ev=%#x rf=%#x type=%u dm=%u",
					    (unsigned long long)r64_off(g_hwrinfo.va, 0u),
					    (unsigned long long)r64_off(g_hwrinfo.va, 8u),
					    (unsigned long long)r64_off(g_hwrinfo.va, 16u),
					    r32_off(g_hwrinfo.va, 48u), r32_off(g_hwrinfo.va, 56u),
					    r32_off(g_hwrinfo.va, 60u), r32_off(g_hwrinfo.va, 64u),
					    r32_off(g_hwrinfo.va, 68u), r32_off(g_hwrinfo.va, 72u),
					    r32_off(g_hwrinfo.va, 76u));
				}
			} else if (m0 == (107u | PVR_CMD_MAGIC_SHIFTED)) {
				/* ROGUE_FWIF_FWCCB_CMD_UPDATE_STATS: count silently instead of spamming IRQ logs */
				static uint32_t g_fw_stats_logged, g_fw_oom_cnt, g_fw_pr_cnt;
				if (m2 == 2u) g_fw_oom_cnt++;
				else if (m2 == 1u) g_fw_pr_cnt++;
				if (g_fw_stats_logged++ < 4u || (g_fw_oom_cnt && (g_fw_oom_cnt % 64u) == 0u)) {
					hakios_keep("mtk_gpu: FWCCB[%u] UPDATE_STATS elem=%u pid=%u oom=%u pr=%u",
					    cur, m2, m3, g_fw_oom_cnt, g_fw_pr_cnt);
				}
			} else if (m0 == (103u | PVR_CMD_MAGIC_SHIFTED)) {
				hakios_keep("mtk_gpu: FWCCB[%u] FL_GROW id=%u d1=%#x", cur, m2, m3);
			} else {
				hakios_keep("mtk_gpu: FWCCB[%u] cmd=%#x flags=%#x d0=%#x d1=%#x", cur, m0, m1, m2, m3);
			}
			cur = (cur + 1u) & mask;
		}
		w32_off(g_fwccb_ctl.va, 128u, woff & mask);
		__asm__ volatile("dsb st" ::: "memory");
	}
}

uint32_t
mtk_pvr_take_fl_recon(uint32_t *ids_out, uint32_t max_ids)
{
	pvr_fwccb_drain();
	uint32_t cnt = g_fl_recon_cnt;
	if (cnt == 0) {
		return 0;
	}
	if (cnt > max_ids) {
		cnt = max_ids;
	}
	for (uint32_t i = 0; i < cnt; i++) {
		ids_out[i] = g_fl_recon_ids[i];
	}
	g_fl_recon_cnt = 0;
	return cnt;
}

void
mtk_pvr_wait_irq(uint32_t timeout_ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline((event_t)&g_pvr_irq_event, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

void
mtk_pvr_wait_irq_since(uint32_t prev_irqs, uint32_t timeout_ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline((event_t)&g_pvr_irq_event, THREAD_UNINT, deadline);
	if (os_atomic_load(&g_pvr_irqs, acquire) != prev_irqs) {
		clear_wait(current_thread(), THREAD_AWAKENED);
		return;
	}
	thread_block(THREAD_CONTINUE_NULL);
}

void
mtk_pvr_dump_fault(const char *tag)
{
	if (!g_rgx_base) {
		return;
	}
	uint64_t b0_mmu = rd64(g_rgx_base, 0x12B0u); /* ROGUE_CR_BIF_FAULT_BANK0_MMU_STATUS */
	uint64_t b0_req = rd64(g_rgx_base, 0x12B8u); /* ROGUE_CR_BIF_FAULT_BANK0_REQ_STATUS */
	uint64_t b1_mmu = rd64(g_rgx_base, 0x12C0u); /* ROGUE_CR_BIF_FAULT_BANK1_MMU_STATUS */
	uint64_t b1_req = rd64(g_rgx_base, 0x12C8u); /* ROGUE_CR_BIF_FAULT_BANK1_REQ_STATUS */
	uint32_t kw = 0, kr = 0, fw = 0, fr = 0;
	if (g_kccb_ctl.va) {
		FlushPoC_DcacheRegion(g_kccb_ctl.va, 256);
		kw = r32_off(g_kccb_ctl.va, 0u);
		kr = r32_off(g_kccb_ctl.va, 128u);
	}
	if (g_fwccb_ctl.va) {
		FlushPoC_DcacheRegion(g_fwccb_ctl.va, 256);
		fw = r32_off(g_fwccb_ctl.va, 0u);
		fr = r32_off(g_fwccb_ctl.va, 128u);
	}
	uint32_t ev = rd32(g_rgx_base, 0x0130u); /* ROGUE_CR_EVENT_STATUS */
	uint32_t mips_int = rd32(g_rgx_base, 0x0F60u); /* ROGUE_CR_MIPS_WRAPPER_IRQ_STATUS */
	hakios_keep("mtk_gpu: FAULT[%s] b0_mmu=0x%llx b0_req=0x%llx b1_mmu=0x%llx b1_req=0x%llx",
	    tag ? tag : "?", (unsigned long long)b0_mmu, (unsigned long long)b0_req,
	    (unsigned long long)b1_mmu, (unsigned long long)b1_req);
	hakios_keep("mtk_gpu: FAULT[%s] cat=%#llx/%#llx/%#llx/%#llx idx=%#llx",
	    tag ? tag : "?",
	    (unsigned long long)rd64(g_rgx_base, 0x1200u),
	    (unsigned long long)rd64(g_rgx_base, 0x1208u),
	    (unsigned long long)rd64(g_rgx_base, 0x1210u),
	    (unsigned long long)rd64(g_rgx_base, 0x1218u),
	    (unsigned long long)rd64(g_rgx_base, 0x1240u));
	if (g_sysdata.va != 0) {
		uint32_t fwf = r32_off(g_sysdata.va, 3536u);
		if (fwf != 0) {
			hakios_keep("mtk_gpu: SYSDATA fw_faults=%u fi0=%#x/%#x/%#x/%#x",
			    fwf, r32_off(g_sysdata.va, 80u), r32_off(g_sysdata.va, 84u),
			    r32_off(g_sysdata.va, 88u), r32_off(g_sysdata.va, 92u));
		}
	}
	hakios_keep("mtk_gpu: FAULT[%s] kccb=%u/%u fwccb=%u/%u ev=0x%x mips_irq=0x%x irqs=%u",
	    tag ? tag : "?", kw, kr, fw, fr, ev, mips_int, g_pvr_irqs);
	pvr_fwccb_drain();
}

void
mtk_pvr_dump_slot(uint32_t slot)
{
	if (g_kccb_rtn.va == 0 || g_kccb.va == 0) {
		return;
	}
	uint32_t idx = slot & (PVR_KCCB_NUM_CMDS - 1u);
	FlushPoC_DcacheRegion(g_kccb_rtn.va, PVR_KCCB_NUM_CMDS * 4u);
	uint32_t rtn = r32_off(g_kccb_rtn.va, idx * 4u);
	uint32_t r_ok = 0, r_zero = 0, r_other = 0;
	for (uint32_t i = 0; i <= idx && i < PVR_KCCB_NUM_CMDS; i++) {
		uint32_t v = r32_off(g_kccb_rtn.va, i * 4u);
		if (v == 1u) r_ok++;
		else if (v == 0u) r_zero++;
		else r_other++;
	}
	vm_offset_t kva = g_kccb.va + (size_t)idx * PVR_CCB_CMD_SIZE;
	FlushPoC_DcacheRegion(kva, PVR_CCB_CMD_SIZE);
	hakios_keep("mtk_gpu: KCCB[%u] rtn=%#x (ok=%u zero=%u oth=%u) w0=%#x w1=%#x w2=%#x w3=%#x w4=%#x",
	    idx, rtn, r_ok, r_zero, r_other,
	    r32_off(kva, 0), r32_off(kva, 4), r32_off(kva, 8), r32_off(kva, 12), r32_off(kva, 16));
	if (g_osdata.va) {
		FlushPoC_DcacheRegion(g_osdata.va, 584);
		hakios_keep("mtk_gpu: OSDATA kccb_ok=%u pwr=%#x w560=%#x w564=%#x",
		    r32_off(g_osdata.va, 568u), r32_off(g_osdata.va, 572u),
		    r32_off(g_osdata.va, 560u), r32_off(g_osdata.va, 564u));
	}
	if (g_trace_ctl.va && g_trace_buf[0].va) {
		FlushPoC_DcacheRegion(g_trace_ctl.va, 864);
		FlushPoC_DcacheRegion(g_trace_buf[0].va, PVR_TRACE_DWORDS * 4u);
		uint32_t t_ptr = r32_off(g_trace_ctl.va, 8u + 0u);
		uint32_t t_type = r32_off(g_trace_ctl.va, 0u);
		uint32_t t_off = r32_off(g_trace_ctl.va, 8u + 12u);
		static uint32_t g_tr_dumped;
		uint32_t end = (t_ptr <= PVR_TRACE_DWORDS) ? t_ptr : 0u;
		uint32_t span = (g_tr_dumped == 0) ? 600u : (g_tr_dumped == 1u ? 120u : 24u);
		uint32_t start = (end >= span) ? (end - span) : 0u;
		g_tr_dumped++;
		hakios_keep("mtk_gpu: TRACE type=%#x ptr=%u off=%#x", t_type, t_ptr, t_off);
		for (uint32_t p = start; p < end; p += 6u) {
			hakios_keep("mtk_gpu: TR[%u] %#x %#x %#x %#x %#x %#x", p,
			    r32_off(g_trace_buf[0].va, (p + 0u) * 4u),
			    r32_off(g_trace_buf[0].va, (p + 1u) * 4u),
			    r32_off(g_trace_buf[0].va, (p + 2u) * 4u),
			    r32_off(g_trace_buf[0].va, (p + 3u) * 4u),
			    r32_off(g_trace_buf[0].va, (p + 4u) * 4u),
			    r32_off(g_trace_buf[0].va, (p + 5u) * 4u));
		}
	}
	if (g_hwrinfo.va) {
		FlushPoC_DcacheRegion(g_hwrinfo.va, 2336u);
		uint64_t req = r64_off(g_hwrinfo.va, 0u);
		uint64_t mmu = r64_off(g_hwrinfo.va, 8u);
		uint64_t pc = r64_off(g_hwrinfo.va, 16u);
		uint32_t hwr_frame = r32_off(g_hwrinfo.va, 48u);
		uint32_t hwr_hwrt = r32_off(g_hwrinfo.va, 56u);
		uint32_t hwr_num = r32_off(g_hwrinfo.va, 60u);
		uint32_t hwr_ev = r32_off(g_hwrinfo.va, 64u);
		uint32_t hwr_rf = r32_off(g_hwrinfo.va, 68u);
		uint32_t hwr_type = r32_off(g_hwrinfo.va, 72u);
		uint32_t hwr_dm = r32_off(g_hwrinfo.va, 76u);
		hakios_keep("mtk_gpu: HWR req=%#llx mmu=%#llx pc=%#llx fr=%u hwrt=%#x num=%u ev=%#x rf=%#x type=%u dm=%u",
		    (unsigned long long)req, (unsigned long long)mmu, (unsigned long long)pc,
		    hwr_frame, hwr_hwrt, hwr_num, hwr_ev, hwr_rf, hwr_type, hwr_dm);
	}
}

bool
mtk_pvr_kccb_send_async(const void *cmd88, uint32_t *slot_out)
{
	if (!g_pvr_fw_started || cmd88 == NULL) {
		return false;
	}
	lck_mtx_lock(&pvr_kccb_lock);
	__asm__ volatile("dmb ld" ::: "memory");
	uint32_t woff = r32_off(g_kccb_ctl.va, 0u);
	uint32_t roff = r32_off(g_kccb_ctl.va, 128u);
	uint32_t mask = PVR_KCCB_NUM_CMDS - 1u;
	uint32_t next_woff = (woff + 1u) & mask;

	/* Wait briefly if ring is full */
	for (uint32_t tries = 0; next_woff == roff && tries < 24u; tries++) {
		delay(100);
		__asm__ volatile("dmb ld" ::: "memory");
		roff = r32_off(g_kccb_ctl.va, 128u);
	}
	if (next_woff == roff) {
		lck_mtx_unlock(&pvr_kccb_lock);
		return false;
	}

	uint8_t *dst = (uint8_t *)g_kccb.va + (size_t)woff * PVR_CCB_CMD_SIZE;
	memcpy(dst, cmd88, PVR_CCB_CMD_SIZE);
	w32_off(g_kccb_rtn.va, woff * 4u, 0u);
	__asm__ volatile("dsb st" ::: "memory");

	w32_off(g_kccb_ctl.va, 0u, next_woff);
	__asm__ volatile("dsb sy" ::: "memory");

	/* Kick MTS DM_GP (0) */
	wr32(g_rgx_base, ROGUE_CR_MTS_SCHEDULE, 0u);

	if (slot_out != NULL) {
		*slot_out = woff;
	}
	lck_mtx_unlock(&pvr_kccb_lock);
	return true;
}

bool
mtk_pvr_kccb_wait_slot(uint32_t slot, uint32_t *rtn_out, uint32_t timeout_ms)
{
	uint64_t start_ns, now_ns;
	clock_get_uptime(&start_ns);
	uint64_t limit_abs;
	nanoseconds_to_absolutetime((uint64_t)timeout_ms * NSEC_PER_MSEC, &limit_abs);

	uint32_t spins = 0;
	for (;;) {
		uint32_t irqs = mtk_pvr_irq_count();
		__asm__ volatile("dmb ld" ::: "memory");
		uint32_t rtn = r32_off(g_kccb_rtn.va, slot * 4u);
		if ((rtn & 1u) != 0) {
			pvr_fwccb_drain();
			g_pvr_kccb_ok = r32_off(g_osdata.va, 568u);
			if (rtn_out != NULL) {
				*rtn_out = rtn;
			}
			return true;
		}
		if (spins < 24u) {
			spins++;
			delay(2);
			continue;
		}
		clock_get_uptime(&now_ns);
		if (now_ns - start_ns >= limit_abs) {
			if (rtn_out != NULL) {
				*rtn_out = rtn;
			}
			return false;
		}
		if (g_pvr_irq_masked == 0) {
			mtk_pvr_wait_irq_since(irqs, 1u);
		} else {
			delay(100);
		}
	}
}

bool
mtk_pvr_kccb_send_and_wait(const void *cmd88, uint32_t *rtn_out, uint32_t timeout_ms)
{
	uint32_t slot = 0;
	if (!mtk_pvr_kccb_send_async(cmd88, &slot)) {
		return false;
	}
	return mtk_pvr_kccb_wait_slot(slot, rtn_out, timeout_ms);
}

bool
mtk_pvr_mmu_flush(void)
{
	os_atomic_store(&g_pvr_mmu_dirty, 0u, release);
	uint32_t cmd[PVR_CCB_CMD_SIZE / 4u];
	bzero(cmd, sizeof(cmd));
	cmd[0] = PVR_KCCB_CMD_MMUCACHE;
	cmd[1] = 0u; /* kccb_flags */
	cmd[2] = PVR_MMU_SYNC_LEVEL_2_FLAGS;
	cmd[3] = g_mmucache_sync.fw_addr;
	cmd[4] = 0u; /* mmu_cache_sync_update_value */
	uint32_t rtn = 0;
	return mtk_pvr_kccb_send_and_wait(cmd, &rtn, 500u);
}

bool
mtk_pvr_mmu_flush_if_dirty(void)
{
	if (os_atomic_load(&g_pvr_mmu_dirty, acquire) == 0u) {
		return true;
	}
	return mtk_pvr_mmu_flush();
}

bool
mtk_pvr_slc_flush_inval(bool wait)
{
	if (!g_pvr_fw_started || g_pvr_slc_en == 0u) {
		return true;
	}
	if (!wait && (g_pvr_slc_en != 1u || !g_pvr_slc_flush_ok)) {
		return true;
	}
	uint32_t cmd[PVR_CCB_CMD_SIZE / 4u];
	bzero(cmd, sizeof(cmd));
	cmd[0] = PVR_KCCB_CMD_SLCFLUSHINVAL;
	cmd[1] = 0u; /* kccb_flags */
	/* struct rogue_fwif_slcflushinvaldata at +8:
	 * +0 context_fw_addr=0, +4 inval=1, +8 dm_context=0, +16 address=0, +24 size=0 */
	cmd[2] = 0u;
	cmd[3] = 1u; /* inval = true (flush + invalidate whole 64 KB SLC) */
	cmd[4] = 0u; /* dm_context = false */
	if (wait) {
		uint32_t rtn = 0;
		return mtk_pvr_kccb_send_and_wait(cmd, &rtn, 200u);
	}
	return mtk_pvr_kccb_send_async(cmd, NULL);
}

/* ---- Stage 3A: Rogue 40-bit 16 KB 3-Level GPU MMU ---- */

#define PVR_MMU_PC_ENTRIES              1024u
#define PVR_MMU_PD_ENTRIES              512u
#define PVR_MMU_PT16K_ENTRIES           128u
#define PVR_MMU_PC_VALID                0x00000001u
#define PVR_MMU_PD_VALID                0x0000000000000001ULL
#define PVR_MMU_PD_PS_16KB              0x0000000000000002ULL
#define PVR_MMU_PT_VALID                0x0000000000000001ULL
#define PVR_MMU_PT_RO                   0x0000000000000002ULL
#define PVR_MMU_PT_SLC_BYPASS           0x0000000000000008ULL /* MT6765 quirk */
#define PVR_MMU_PT_PM_FW_PROTECT        0x4000000000000000ULL

struct pvr_mmu_pd {
	vm_offset_t  pd_va;     /* 16 KB XNU page, first 4 KB = 512 x uint64_t HW PD */
	uint64_t     pd_pa;
	vm_offset_t *pt_va;     /* 512 pointers to 16 KB XNU pages (first 1 KB = 128 x uint64_t HW PT) */
	uint16_t    *pt_cnt;    /* valid PTE count per PT */
	uint32_t     active_pts;
};

struct pvr_vm_ctx {
	vm_offset_t        pc_va;       /* 16 KB XNU page, first 4 KB = 1024 x uint32_t HW PC */
	uint64_t           pc_pa;
	struct pvr_mmu_pd **pds;        /* 1024 pointers, allocated on demand */
	struct pvr_fw_obj  fw_mem_ctx;  /* struct rogue_fwif_fwmemcontext (32 B) in MIPS FW heap */
};

struct pvr_vm_ctx *
mtk_pvr_vm_create(void)
{
	struct pvr_vm_ctx *vm = NULL;
	vm_offset_t va = 0;

	if (kmem_alloc(kernel_map, &va, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return NULL;
	}
	vm = (struct pvr_vm_ctx *)va;
	vm->pds = (struct pvr_mmu_pd **)(va + 256u); /* 1024 * 8 = 8192 B, fits cleanly in same 16K page! */

	if (!pvr_alloc_wc_pages(&vm->pc_va, (uint32_t)PAGE_SIZE)) {
		kmem_free(kernel_map, va, PAGE_SIZE);
		return NULL;
	}
	vm->pc_pa = kvtophys(vm->pc_va);

	if (!mtk_pvr_fw_alloc_obj(&vm->fw_mem_ctx, 32u)) {
		pvr_free_wc_pages(vm->pc_va, (uint32_t)PAGE_SIZE);
		kmem_free(kernel_map, va, PAGE_SIZE);
		return NULL;
	}
	/* struct rogue_fwif_fwmemcontext: +0 pc_dev_paddr, +8 page_cat_base_reg_set = 0xFFFFFFFF */
	w64_off(vm->fw_mem_ctx.va, 0u, vm->pc_pa);
	w32_off(vm->fw_mem_ctx.va, 8u, 0xFFFFFFFFu);
	__asm__ volatile("dsb sy" ::: "memory");
	return vm;
}

void
mtk_pvr_vm_destroy(struct pvr_vm_ctx *vm)
{
	if (vm == NULL) {
		return;
	}
	/* Ask firmware to release any cached BIF PC register for this fw_mem_ctx */
	if (vm->fw_mem_ctx.fw_addr != 0 && g_pvr_fw_started) {
		(void)mtk_pvr_mmu_flush();
	}
	for (uint32_t pc_i = 0; pc_i < PVR_MMU_PC_ENTRIES; pc_i++) {
		struct pvr_mmu_pd *pd = vm->pds[pc_i];
		if (pd == NULL) {
			continue;
		}
		for (uint32_t pd_i = 0; pd_i < PVR_MMU_PD_ENTRIES; pd_i++) {
			if (pd->pt_va[pd_i] != 0) {
				pvr_free_wc_pages(pd->pt_va[pd_i], (uint32_t)PAGE_SIZE);
			}
		}
		pvr_free_wc_pages(pd->pd_va, (uint32_t)PAGE_SIZE);
		kmem_free(kernel_map, (vm_offset_t)pd, PAGE_SIZE);
	}
	mtk_pvr_fw_free_obj(&vm->fw_mem_ctx);
	pvr_free_wc_pages(vm->pc_va, (uint32_t)PAGE_SIZE);
	kmem_free(kernel_map, (vm_offset_t)vm, PAGE_SIZE);
}

uint32_t
mtk_pvr_vm_fw_mem_ctx_addr(struct pvr_vm_ctx *vm)
{
	return vm != NULL ? vm->fw_mem_ctx.fw_addr : 0u;
}

uint64_t
mtk_pvr_vm_pc_pa(struct pvr_vm_ctx *vm)
{
	return vm != NULL ? vm->pc_pa : 0ULL;
}

bool
mtk_pvr_vm_map_pages(struct pvr_vm_ctx *vm, uint64_t gpu_va, const uint64_t *phys_pages,
    uint32_t num_16k_pages, bool read_only, bool pm_fw_protect, bool slc_bypass)
{
	if (vm == NULL || phys_pages == NULL || num_16k_pages == 0 || (gpu_va & 0x3FFFULL) != 0) {
		return false;
	}
	uint32_t *pc = (uint32_t *)vm->pc_va;
	uint64_t pte_flags = PVR_MMU_PT_VALID;
	if (slc_bypass || g_pvr_slc_en == 0u) {
		pte_flags |= PVR_MMU_PT_SLC_BYPASS;
	}
	if (read_only) {
		pte_flags |= PVR_MMU_PT_RO;
	}
	if (pm_fw_protect) {
		pte_flags |= PVR_MMU_PT_PM_FW_PROTECT;
	}

	for (uint32_t i = 0; i < num_16k_pages; i++) {
		uint64_t va = gpu_va + (uint64_t)i * 16384ULL;
		uint32_t pc_i = (uint32_t)((va >> 30) & 0x3FFu);
		uint32_t pd_i = (uint32_t)((va >> 21) & 0x1FFu);
		uint32_t pt_i = (uint32_t)((va >> 14) & 0x7Fu);

		struct pvr_mmu_pd *pd = vm->pds[pc_i];
		if (pd == NULL) {
			vm_offset_t meta_va = 0, hw_pd_va = 0;
			if (kmem_alloc(kernel_map, &meta_va, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
			    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
				return false;
			}
			if (!pvr_alloc_wc_pages(&hw_pd_va, (uint32_t)PAGE_SIZE)) {
				kmem_free(kernel_map, meta_va, PAGE_SIZE);
				return false;
			}
			pd = (struct pvr_mmu_pd *)meta_va;
			pd->pd_va = hw_pd_va;
			pd->pd_pa = kvtophys(hw_pd_va);
			pd->pt_va = (vm_offset_t *)(meta_va + 256u);           /* 512 * 8 = 4096 B */
			pd->pt_cnt = (uint16_t *)(meta_va + 256u + 4096u);     /* 512 * 2 = 1024 B */

			vm->pds[pc_i] = pd;
			pc[pc_i] = ((uint32_t)(pd->pd_pa >> 12) << 4) | PVR_MMU_PC_VALID;
		}

		vm_offset_t pt_va = pd->pt_va[pd_i];
		if (pt_va == 0) {
			if (!pvr_alloc_wc_pages(&pt_va, (uint32_t)PAGE_SIZE)) {
				return false;
			}
			uint64_t pt_pa = kvtophys(pt_va);
			pd->pt_va[pd_i] = pt_va;
			pd->active_pts++;

			uint64_t *hw_pd = (uint64_t *)pd->pd_va;
			hw_pd[pd_i] = (pt_pa & 0x000000FFFFFFF000ULL) | PVR_MMU_PD_PS_16KB | PVR_MMU_PD_VALID;
		}

		uint64_t *hw_pt = (uint64_t *)pt_va;
		if ((hw_pt[pt_i] & PVR_MMU_PT_VALID) == 0) {
			pd->pt_cnt[pd_i]++;
		}
		hw_pt[pt_i] = (phys_pages[i] & 0x000000FFFFFFC000ULL) | pte_flags;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	os_atomic_store(&g_pvr_mmu_dirty, 1u, release);
	return true;
}

void
mtk_pvr_vm_unmap(struct pvr_vm_ctx *vm, uint64_t gpu_va, uint64_t size)
{
	if (vm == NULL || size == 0 || (gpu_va & 0x3FFFULL) != 0) {
		return;
	}
	uint64_t npages = (size + 16383ULL) >> 14;
	for (uint64_t i = 0; i < npages; i++) {
		uint64_t va = gpu_va + i * 16384ULL;
		uint32_t pc_i = (uint32_t)((va >> 30) & 0x3FFu);
		uint32_t pd_i = (uint32_t)((va >> 21) & 0x1FFu);
		uint32_t pt_i = (uint32_t)((va >> 14) & 0x7Fu);

		struct pvr_mmu_pd *pd = vm->pds[pc_i];
		if (pd == NULL || pd->pt_va[pd_i] == 0) {
			continue;
		}
		uint64_t *hw_pt = (uint64_t *)pd->pt_va[pd_i];
		if ((hw_pt[pt_i] & PVR_MMU_PT_VALID) != 0) {
			hw_pt[pt_i] = 0ULL;
			if (pd->pt_cnt[pd_i] > 0) {
				pd->pt_cnt[pd_i]--;
			}
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
	os_atomic_store(&g_pvr_mmu_dirty, 1u, release);
}

uint64_t
mtk_pvr_vm_lookup_pte(struct pvr_vm_ctx *vm, uint64_t gpu_va)
{
	if (vm == NULL) {
		return 0ULL;
	}
	uint32_t pc_i = (uint32_t)((gpu_va >> 30) & 0x3FFu);
	uint32_t pd_i = (uint32_t)((gpu_va >> 21) & 0x1FFu);
	uint32_t pt_i = (uint32_t)((gpu_va >> 14) & 0x7Fu);
	struct pvr_mmu_pd *pd = vm->pds[pc_i];
	if (pd == NULL || pd->pt_va[pd_i] == 0) {
		return 0ULL;
	}
	return ((uint64_t *)pd->pt_va[pd_i])[pt_i];
}

bool
mtk_pvr_ready(void)
{
	return g_pvr_ready;
}

uint64_t
mtk_pvr_bvnc_packed(void)
{
	return g_pvr_bvnc_packed;
}

uint32_t
mtk_pvr_irq_count(void)
{
	return os_atomic_load(&g_pvr_irqs, relaxed);
}

static const struct pvr_fw_layout_ent *
find_layout(const struct pvr_fw_layout_ent *tbl, uint32_t n, uint32_t id)
{
	for (uint32_t i = 0; i < n; i++) {
		if (tbl[i].id == id) {
			return &tbl[i];
		}
	}
	return NULL;
}

static bool
pvr_stage2_boot_mips(uint64_t rgx_phys, uint32_t clk_hz)
{
	const uint8_t *fw = pvr_fw_blob_start;
	size_t fw_len = (size_t)(pvr_fw_blob_end - pvr_fw_blob_start);
	if (fw_len < 8192u) {
		hakios_keep("mtk_gpu: embedded FW blob too small (%zu)", fw_len);
		return false;
	}

	const struct pvr_fw_info_hdr *hdr = (const struct pvr_fw_info_hdr *)(fw + fw_len - 4096u);
	if (hdr->info_version != 3u || hdr->layout_entry_num == 0 || hdr->layout_entry_num > 8u) {
		hakios_keep("mtk_gpu: bad FW info header (ver=%u entries=%u)", hdr->info_version, hdr->layout_entry_num);
		return false;
	}
	const struct pvr_fw_layout_ent *layout =
	    (const struct pvr_fw_layout_ent *)((const uint8_t *)hdr + hdr->header_len);

	uint32_t code_sz = 0, data_sz = 0;
	for (uint32_t i = 0; i < hdr->layout_entry_num; i++) {
		if (layout[i].type == 1u) {
			code_sz += layout[i].alloc_size;
		} else if (layout[i].type == 2u) {
			data_sz += layout[i].alloc_size;
		}
	}

	const struct pvr_fw_layout_ent *e_boot_code = find_layout(layout, hdr->layout_entry_num, 6u);  /* MIPS_BOOT_CODE */
	const struct pvr_fw_layout_ent *e_exc_code  = find_layout(layout, hdr->layout_entry_num, 5u);  /* MIPS_EXCEPTIONS_CODE */
	const struct pvr_fw_layout_ent *e_priv_data = find_layout(layout, hdr->layout_entry_num, 7u);  /* MIPS_PRIVATE_DATA */
	const struct pvr_fw_layout_ent *e_boot_data = find_layout(layout, hdr->layout_entry_num, 8u);  /* MIPS_BOOT_DATA */
	const struct pvr_fw_layout_ent *e_stack     = find_layout(layout, hdr->layout_entry_num, 9u);  /* MIPS_STACK */
	if (!e_boot_code || !e_exc_code || !e_priv_data || !e_boot_data || !e_stack) {
		hakios_keep("mtk_gpu: missing MIPS sections in FW layout");
		return false;
	}

	/* 1. Allocate MIPS 4K Page Table (16 KB = 1 single physically contiguous WC XNU page!). */
	vm_offset_t pt_va = 0;
	if (!pvr_alloc_wc_pages(&pt_va, (uint32_t)PAGE_SIZE)) {
		hakios_keep("mtk_gpu: cannot alloc MIPS PT page");
		return false;
	}
	g_mips_pt = (uint32_t *)pt_va;
	g_mips_pt_pa = kvtophys(pt_va);

	/* 2. Allocate FW_CODE at heap offset 0, FW_DATA at fixed private_data offset (0x32000). */
	uint32_t data_off = e_priv_data->base_addr & PVR_MIPS_FW_HEAP_MASK;
	if (!pvr_fw_alloc_at(&g_fw_code, 0u, code_sz) ||
	    !pvr_fw_alloc_at(&g_fw_data, data_off, data_sz)) {
		hakios_keep("mtk_gpu: cannot alloc FW code/data (%#x/%#x)", code_sz, data_sz);
		return false;
	}

	/* 3. Load ELF32 PT_LOAD segments into FW_CODE and FW_DATA. */
	const struct elf32_ehdr_pvr *eh = (const struct elf32_ehdr_pvr *)fw;
	if (eh->e_ident[0] != 0x7fu || eh->e_ident[1] != 'E' || eh->e_ident[2] != 'L' || eh->e_ident[3] != 'F') {
		hakios_keep("mtk_gpu: FW blob is not ELF");
		return false;
	}
	const struct elf32_phdr_pvr *ph = (const struct elf32_phdr_pvr *)(fw + eh->e_phoff);
	for (uint32_t i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type != 1u || ph[i].p_memsz == 0) {
			continue;
		}
		uint8_t *dst = NULL;
		for (uint32_t j = 0; j < hdr->layout_entry_num; j++) {
			uint32_t s = layout[j].base_addr;
			uint32_t e = s + layout[j].alloc_size;
			if (ph[i].p_vaddr >= s && ph[i].p_vaddr + ph[i].p_memsz <= e) {
				uint8_t *base = (layout[j].type == 1u) ? (uint8_t *)g_fw_code.va : (uint8_t *)g_fw_data.va;
				dst = base + layout[j].alloc_offset + (ph[i].p_vaddr - s);
				break;
			}
		}
		if (dst == NULL) {
			hakios_keep("mtk_gpu: ELF seg %u @ %#x+%#x unmatched", i, ph[i].p_vaddr, ph[i].p_memsz);
			return false;
		}
		memcpy(dst, fw + ph[i].p_offset, ph[i].p_filesz);
		if (ph[i].p_memsz > ph[i].p_filesz) {
			bzero(dst + ph[i].p_filesz, ph[i].p_memsz - ph[i].p_filesz);
		}
	}

	/* 4. Populate MIPS bootloader config in MIPS_BOOT_DATA (+0). */
	uint64_t boot_code_pa = kvtophys(g_fw_code.va + e_boot_code->alloc_offset);
	uint64_t exc_code_pa  = kvtophys(g_fw_code.va + e_exc_code->alloc_offset);
	uint64_t boot_data_pa = kvtophys(g_fw_data.va + e_boot_data->alloc_offset);
	uint64_t stack_pa     = kvtophys(g_fw_data.va + e_stack->alloc_offset);

	struct rogue_mipsfw_boot_data_xnu *bd =
	    (struct rogue_mipsfw_boot_data_xnu *)(g_fw_data.va + e_boot_data->alloc_offset);
	bd->stack_phys_addr = stack_pa;
	bd->reg_base = rgx_phys;
	for (uint32_t p = 0; p < 4u; p++) {
		bd->pt_phys_addr[p] = g_mips_pt_pa + (uint64_t)p * PVR_MIPS_PAGE_SIZE;
	}
	bd->pt_log2_page_size = PVR_MIPS_PAGE_SHIFT;
	bd->pt_num_pages = 4u;
	bd->reserved1 = 0;
	bd->reserved2 = 0;

	/* 5. Allocate all FWIF shared structures at their exact expected addresses. */
	if (!pvr_fw_alloc_at(&g_conn_ctl, PVR_CONN_CTL_OFF, 16u) ||
	    !pvr_fw_alloc_at(&g_osinit,   PVR_OSINIT_OFF,   104u) ||
	    !pvr_fw_alloc_at(&g_sysinit,  PVR_SYSINIT_OFF,  544u) ||
	    !pvr_fw_alloc(&g_kccb_ctl,    144u) ||
	    !pvr_fw_alloc(&g_kccb,        PVR_KCCB_NUM_CMDS * PVR_CCB_CMD_SIZE) ||
	    !pvr_fw_alloc(&g_kccb_rtn,    PVR_KCCB_NUM_CMDS * 4u) ||
	    !pvr_fw_alloc(&g_fwccb_ctl,   144u) ||
	    !pvr_fw_alloc(&g_fwccb,       PVR_FWCCB_NUM_CMDS * PVR_CCB_CMD_SIZE) ||
	    !pvr_fw_alloc(&g_power_sync,  4u) ||
	    !pvr_fw_alloc(&g_hwrinfo,     2336u) ||
	    !pvr_fw_alloc(&g_sysdata,     3624u) ||
	    !pvr_fw_alloc(&g_osdata,      584u) ||
	    !pvr_fw_alloc(&g_fault_page,  4096u) ||
	    !pvr_fw_alloc(&g_mmucache_sync, 64u) ||
	    !pvr_fw_alloc(&g_gpu_util,    10280u) ||
	    !pvr_fw_alloc(&g_runtime_cfg, 72u) ||
	    !pvr_fw_alloc(&g_trace_ctl,   864u) ||
	    !pvr_fw_alloc(&g_trace_buf[0], PVR_TRACE_DWORDS * 4u) ||
	    !pvr_fw_alloc(&g_trace_buf[1], PVR_TRACE_DWORDS * 4u)) {
		hakios_keep("mtk_gpu: cannot alloc FWIF structures");
		return false;
	}

	/* Fill fault page with 0xdeadbee0 */
	for (uint32_t i = 0; i < 4096u / 4u; i++) {
		w32_off(g_fault_page.va, i * 4u, 0xdeadbee0u);
	}

	/* KCCB / FWCCB control blocks (write_offset=0, read_offset=0, wrap_mask, cmd_size=88) */
	w32_off(g_kccb_ctl.va,  132u, PVR_KCCB_NUM_CMDS - 1u);
	w32_off(g_kccb_ctl.va,  136u, PVR_CCB_CMD_SIZE);
	w32_off(g_fwccb_ctl.va, 132u, PVR_FWCCB_NUM_CMDS - 1u);
	w32_off(g_fwccb_ctl.va, 136u, PVR_CCB_CMD_SIZE);

	/* Trace buffer control: disabled in normal operation for max MIPS throughput. */
	w32_off(g_trace_ctl.va, 0u, 0u);
	w32_off(g_trace_ctl.va, 8u + 4u, g_trace_buf[0].fw_addr);
	w32_off(g_trace_ctl.va, 8u + 424u + 4u, g_trace_buf[1].fw_addr);
	w32_off(g_trace_ctl.va, 856u, PVR_TRACE_DWORDS);

	/* Runtime cfg: disable APM (active_pm=0, persistent=0), clock=450MHz, dusts=1, wdg=0 */
	w32_off(g_runtime_cfg.va, 0u,  0u);
	w32_off(g_runtime_cfg.va, 8u,  0u);
	w32_off(g_runtime_cfg.va, 12u, clk_hz);
	w32_off(g_runtime_cfg.va, 16u, 1u);
	w32_off(g_runtime_cfg.va, 28u, 0u);

	/* OSData: power_sync_fw_addr at +572 */
	w32_off(g_osdata.va, 572u, g_power_sync.fw_addr);

	/* OSInit (at 0xC0FE0000) */
	w32_off(g_osinit.va, 0u,  g_kccb_ctl.fw_addr);
	w32_off(g_osinit.va, 4u,  g_kccb.fw_addr);
	w32_off(g_osinit.va, 8u,  g_kccb_rtn.fw_addr);
	w32_off(g_osinit.va, 12u, g_fwccb_ctl.fw_addr);
	w32_off(g_osinit.va, 16u, g_fwccb.fw_addr);
	w32_off(g_osinit.va, 28u, g_hwrinfo.fw_addr);
	w32_off(g_osinit.va, 36u, g_osdata.fw_addr);
	w32_off(g_osinit.va, 40u, 3u); /* hw_bvnc.layout_version = 3 */
	w32_off(g_osinit.va, 56u, 3u); /* fw_bvnc.layout_version = 3 */

	/* SysData: allow TA/3D DM overlap (bit 19 clear), keep clkgating disabled (bit 8). */
	w32_off(g_sysdata.va, 0u, 0x00000100u);

	/* SysInit (at 0xC0FF0000) */
	w64_off(g_sysinit.va, 0u,   kvtophys(g_fault_page.va));
	w64_off(g_sysinit.va, 8u,   0xDA00000000ULL); /* ROGUE_PDSCODEDATA_HEAP_BASE */
	w64_off(g_sysinit.va, 16u,  0xE000000000ULL); /* ROGUE_USCCODE_HEAP_BASE */
	w32_off(g_sysinit.va, 316u, g_runtime_cfg.fw_addr);
	w32_off(g_sysinit.va, 320u, g_trace_ctl.fw_addr);
	w32_off(g_sysinit.va, 324u, g_sysdata.fw_addr);
	w32_off(g_sysinit.va, 328u, g_gpu_util.fw_addr);
	w32_off(g_sysinit.va, 344u, clk_hz);
	w32_off(g_sysinit.va, 352u, 0u); /* firmware_started = false */
	w32_off(g_sysinit.va, 356u, 1u); /* marker_val = 1 */

	/* Flush all FW allocations and the MIPS page table to DRAM (PoC). */
	FlushPoC_DcacheRegion(pt_va, PAGE_SIZE);
	pvr_fw_flush_obj(&g_fw_code);
	pvr_fw_flush_obj(&g_fw_data);
	pvr_fw_flush_obj(&g_conn_ctl);
	pvr_fw_flush_obj(&g_osinit);
	pvr_fw_flush_obj(&g_sysinit);
	pvr_fw_flush_obj(&g_kccb_ctl);
	pvr_fw_flush_obj(&g_kccb);
	pvr_fw_flush_obj(&g_kccb_rtn);
	pvr_fw_flush_obj(&g_fwccb_ctl);
	pvr_fw_flush_obj(&g_fwccb);
	pvr_fw_flush_obj(&g_power_sync);
	pvr_fw_flush_obj(&g_hwrinfo);
	pvr_fw_flush_obj(&g_sysdata);
	pvr_fw_flush_obj(&g_osdata);
	pvr_fw_flush_obj(&g_fault_page);
	pvr_fw_flush_obj(&g_mmucache_sync);
	pvr_fw_flush_obj(&g_gpu_util);
	pvr_fw_flush_obj(&g_runtime_cfg);
	pvr_fw_flush_obj(&g_trace_ctl);
	pvr_fw_flush_obj(&g_trace_buf[0]);
	pvr_fw_flush_obj(&g_trace_buf[1]);

	/* 6. Exact pvr_fw_start() hardware bring-up sequence for GE8320 (22.87.104.18). */
	wr32(g_rgx_base, ROGUE_CR_SYS_BUS_SECURE, 0u);
	(void)rd32(g_rgx_base, ROGUE_CR_SYS_BUS_SECURE);

	/* Put Rogue in full soft-reset (PBE2_IN_XE mask). */
	wr64(g_rgx_base, ROGUE_CR_SOFT_RESET, ROGUE_SOFT_RESET_PBE2_XE_FULL);
	(void)rd64(g_rgx_base, ROGUE_CR_SOFT_RESET);

	/* Release Rascal and Dusts. */
	wr64(g_rgx_base, ROGUE_CR_SOFT_RESET, ROGUE_SOFT_RESET_PBE2_XE_FULL ^ ROGUE_SOFT_RESET_RASCALDUSTS);
	(void)rd64(g_rgx_base, ROGUE_CR_SOFT_RESET);

	/* Release everything except MIPS Garten. */
	wr64(g_rgx_base, ROGUE_CR_SOFT_RESET, ROGUE_SOFT_RESET_GARTEN);
	(void)rd64(g_rgx_base, ROGUE_CR_SOFT_RESET);

	/* SLC init (keep PSG hazard bit 1, add BRN71242 LAZYWB_OVERRIDE bit 24).
	 * GE8320 (22.87.104.18) has 64 KB SLC (512-bit line); keep graphics cached
	 * while bypassing MMU/Host/FW unless pvr_slc=0 forces BYPASS_ALL. */
	uint32_t slc_misc = (rd32(g_rgx_base, ROGUE_CR_SLC_CTRL_MISC) & (1u << 1)) | 0x01200001u;
	wr32(g_rgx_base, ROGUE_CR_SLC_CTRL_MISC, slc_misc);
	wr64(g_rgx_base, ROGUE_CR_SLC_CTRL_BYPASS,
	    g_pvr_slc_en != 0u ? PVR_SLC_BYPASS_MMU_FW_MASK : 1ULL);

	/* MIPS wrapper init (pvr_mips_wrapper_init): regbank=0xCF800000, microMIPS boot ISA. */
	wr32(g_rgx_base, ROGUE_CR_MIPS_WRAPPER_CONFIG, (0xCF800000u >> 16) | (1u << 16));

	/* REMAP1: boot code (0x1FC00000 -> boot_code_pa, 4 KB) */
	wr64(g_rgx_base, ROGUE_CR_MIPS_ADDR_REMAP1_CFG1, 0x1FC00000ULL | 1ULL);
	wr64(g_rgx_base, ROGUE_CR_MIPS_ADDR_REMAP1_CFG2, (boot_code_pa & 0x000000FFFFFFF000ULL) | 12ULL);

	/* REMAP5: BRN 63553 WA (36-bit core: map 0x0 -> boot_code_pa) */
	wr64(g_rgx_base, ROGUE_CR_MIPS_ADDR_REMAP5_CFG1, 1ULL);
	wr64(g_rgx_base, ROGUE_CR_MIPS_ADDR_REMAP5_CFG2, (boot_code_pa & 0x000000FFFFFFF000ULL) | 12ULL);

	/* REMAP2: boot data (0x1FC01000 -> boot_data_pa, 4 KB) */
	wr64(g_rgx_base, ROGUE_CR_MIPS_ADDR_REMAP2_CFG1, 0x1FC01000ULL | 1ULL);
	wr64(g_rgx_base, ROGUE_CR_MIPS_ADDR_REMAP2_CFG2, (boot_data_pa & 0x000000FFFFFFF000ULL) | 12ULL);

	/* REMAP3: exceptions code (0x1FC02000 -> exc_code_pa, 4 KB) */
	wr64(g_rgx_base, ROGUE_CR_MIPS_ADDR_REMAP3_CFG1, 0x1FC02000ULL | 1ULL);
	wr64(g_rgx_base, ROGUE_CR_MIPS_ADDR_REMAP3_CFG2, (exc_code_pa & 0x000000FFFFFFF000ULL) | 12ULL);

	/* Garten IDLE controlled by MIPS; EJTAG probe on. */
	wr64(g_rgx_base, ROGUE_CR_MTS_GARTEN_WRAPPER_CFG, 0ULL);
	wr32(g_rgx_base, ROGUE_CR_MIPS_DEBUG_CONFIG, 0u);

	/* AXI-ACE Lite config: MT6765 EMI/SMI bus is non-IO-coherent, so disable
	 * coherent Read/Write/WriteLineUnique (bits 34..36) and mark non-snooping
	 * (matches linux-mt6765-haretic axi_ace_mode=2) unless pvr_ace=0. */
	uint64_t ace;
	if (g_pvr_ace_noncoh != 0u) {
		ace = (1ULL << 36) | (1ULL << 35) | (1ULL << 34) | (3ULL << 8) | (3ULL << 10);
	} else {
		ace = (3ULL << 8) | (3ULL << 10) | (2ULL << 16) | (2ULL << 14) |
		    (2ULL << 12) | (2ULL << 22) | (2ULL << 26) | (2ULL << 30);
	}
	wr64(g_rgx_base, ROGUE_CR_AXI_ACE_LITE_CONFIG, ace);

	/* Release MIPS processor from reset! */
	delay(5);
	wr64(g_rgx_base, ROGUE_CR_SOFT_RESET, 0ULL);
	(void)rd64(g_rgx_base, ROGUE_CR_SOFT_RESET);
	delay(5);

	/* 7. Poll fwif_sysinit->firmware_started (up to 2000 ms). */
	uint32_t started = 0, boot_stage = 0, ts = 0;
	for (uint32_t ms = 0; ms < 2000u; ms++) {
		FlushPoC_DcacheRegion(g_sysinit.va, 512);
		started = r32_off(g_sysinit.va, 352u);
		if (started != 0) {
			ts = r32_off(g_sysinit.va, 360u);
			break;
		}
		delay(1000);
	}
	FlushPoC_DcacheRegion(g_fw_data.va + e_boot_data->alloc_offset, 4096);
	boot_stage = r32_off(g_fw_data.va + e_boot_data->alloc_offset, 0x400u);

	if (started == 0) {
		uint64_t slc_rb = rd64(g_rgx_base, ROGUE_CR_SLC_CTRL_BYPASS);
		uint32_t nmi_state = r32_off(g_fw_data.va + e_boot_data->alloc_offset, 0x104u);
		hakios_keep("mtk_gpu: MIPS FW boot TIMEOUT (stage=%#x nmi=%#x slc=%#llx pt_pa=%#llx bc_pa=%#llx bd_pa=%#llx)",
		    boot_stage, nmi_state, (unsigned long long)slc_rb,
		    (unsigned long long)g_mips_pt_pa, (unsigned long long)boot_code_pa, (unsigned long long)boot_data_pa);
		return false;
	}

	g_pvr_fw_started = 1;
	g_pvr_stage = 5;
	FlushPoC_DcacheRegion(g_osinit.va, 128);
	uint32_t ddk_ver = r32_off(g_osinit.va, 40u + 36u);
	uint32_t ddk_bld = r32_off(g_osinit.va, 40u + 40u);
	hakios_keep("mtk_gpu: MIPS FW BOOTED! started=%u stage=%#x ts=%u ddk=%u.%u slc=%u(ctrl=%#llx) (PT=%#llx wimg=%#x par=%#llx)",
	    started, boot_stage, ts, ddk_ver, ddk_bld, g_pvr_slc_en,
	    (unsigned long long)rd64(g_rgx_base, ROGUE_CR_SLC_CTRL_BYPASS),
	    (unsigned long long)g_mips_pt_pa,
	    pmap_cache_attributes((ppnum_t)(g_mips_pt_pa >> PAGE_SHIFT)),
	    (unsigned long long)mtk_pvr_va_par(pt_va));

	/* 8. Stage 3A: Attach GIC SPI 259 (INTID 291) + sysirq polarity, test 16K MMU + KCCB_CMD_MMUCACHE! */
	bool irq_attached = pvr_attach_irq();

	struct pvr_vm_ctx *test_vm = mtk_pvr_vm_create();
	vm_offset_t test_page_va = 0;
	bool mmu_ok = false;
	if (test_vm != NULL &&
	    kmem_alloc(kernel_map, &test_page_va, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
		uint64_t test_pa = kvtophys(test_page_va);
		mmu_ok = mtk_pvr_vm_map_pages(test_vm, 0x8000010000ULL, &test_pa, 1u, false, false, false) &&
		    mtk_pvr_mmu_flush();
		mtk_pvr_vm_unmap(test_vm, 0x8000010000ULL, PAGE_SIZE);
		(void)mtk_pvr_mmu_flush();
		kmem_free(kernel_map, test_page_va, PAGE_SIZE);
	}
	if (test_vm != NULL) {
		mtk_pvr_vm_destroy(test_vm);
	}

	bool slc_fi_ok = false;
	uint64_t slc_fi_us = 0;
	if (mmu_ok && g_pvr_slc_en != 0u) {
		uint64_t t0, t1, ns;
		clock_get_uptime(&t0);
		slc_fi_ok = mtk_pvr_slc_flush_inval(true);
		clock_get_uptime(&t1);
		absolutetime_to_nanoseconds(t1 - t0, &ns);
		slc_fi_us = ns / 1000ULL;
		g_pvr_slc_flush_ok = slc_fi_ok;
	}
	uint32_t irqs = mtk_pvr_irq_count();
	if (mmu_ok) {
		g_pvr_stage = 6;
		g_pvr_ready = true;
		hakios_keep("mtk_gpu: Stage 3A OK! 16K MMU + KCCB_CMD_MMUCACHE passed (cmds=%u irqs=%u masked=%u attached=%u slc_fi=%d/%lluus)",
		    g_pvr_kccb_ok, irqs, g_pvr_irq_masked, irq_attached ? 1u : 0u,
		    slc_fi_ok ? 1 : 0, (unsigned long long)slc_fi_us);
		HakiosPVRStart();
		g_pvr_stage = 7;
		return true;
	}
	hakios_keep("mtk_gpu: Stage 3A MMU/KCCB failed (cmds=%u irqs=%u masked=%u attached=%u)",
	    g_pvr_kccb_ok, irqs, g_pvr_irq_masked, irq_attached ? 1u : 0u);
	return false;
}

#endif /* MT6765 */

void
mtk_gpu_init(void)
{
	const struct hakios_board *board;
	uint32_t mode = 0, status, status2, mux, vcore_mv = 0, pll_con0, pll_con1;
	vm_offset_t spm, top, apmixed, infra, pwrap;

	if (!PE_parse_boot_argn("mtk_gpu", &mode, sizeof(mode)) || mode == 0u || mode > 3u) {
		return;
	}
	(void)PE_parse_boot_argn("pvr_slc", &g_pvr_slc_en, sizeof(g_pvr_slc_en));
	(void)PE_parse_boot_argn("pvr_ace", &g_pvr_ace_noncoh, sizeof(g_pvr_ace_noncoh));
	board = hakios_board();
	if (board == NULL || strcmp(board->name, "dandelion") != 0 ||
	    strcmp(board->soc, "mt6765") != 0 ||
	    board->blocks.spm != 0x10006000ULL || board->blocks.topckgen != 0x10000000ULL ||
	    board->blocks.apmixed != 0x1000c000ULL || board->blocks.infracfg_ao != 0x10001000ULL ||
	    board->blocks.pwrap != 0x1000d000ULL || board->blocks.rgx != 0x13000000ULL) {
		hakios_keep("mtk_gpu: unsupported board/blocks; skipped");
		return;
	}

	spm = ml_io_map(board->blocks.spm, 0x1000);
	top = ml_io_map(board->blocks.topckgen, 0x1000);
	apmixed = ml_io_map(board->blocks.apmixed, 0x1000);
	infra = ml_io_map(board->blocks.infracfg_ao, 0x1000);
	pwrap = ml_io_map(board->blocks.pwrap, 0x1000);
	if (spm == 0 || top == 0 || apmixed == 0 || infra == 0 || pwrap == 0) {
		hakios_keep("mtk_gpu: cannot map SoC control blocks");
		return;
	}

	status = rd32(spm, SPM_PWR_STATUS);
	status2 = rd32(spm, SPM_PWR_STATUS_2ND);
	mux = rd32(top, TOP_CLK_CFG_1);
	pll_con0 = rd32(apmixed, APMIXED_MFGPLL_CON0);
	pll_con1 = rd32(apmixed, APMIXED_MFGPLL_CON1);
	(void)mt6357_vcore_check_or_raise(pwrap, false, &vcore_mv);
	g_pvr_vcore_mv = vcore_mv;
	g_pvr_stage = 1;

	hakios_keep("mtk_gpu: pre SPM %#x/%#x, MFG mux=%u gate=%u, MFGPLL en=%u (%u MHz), VCORE=%u mV",
	    status, status2, mux & 3u, (mux >> 7) & 1u, pll_con0 & 1u, pll_con1_to_mhz(pll_con1), vcore_mv);

	if (mode == 1u) {
		hakios_keep("mtk_gpu: mode=1 read-only probe complete; RGX not touched");
		return;
	}

	/* 1. Ensure VCORE >= 750 mV (never lower, shared with DRAM). */
	if (!mt6357_vcore_check_or_raise(pwrap, true, &vcore_mv)) {
		hakios_keep("mtk_gpu: VCORE check failed; aborting");
		return;
	}
	g_pvr_vcore_mv = vcore_mv;

	/* 2. Enable MFGPLL at 650 MHz and switch CLK_TOP_MFG_SEL -> MFGPLL. */
	g_pvr_clk_mhz = mfgpll_enable_650mhz(apmixed);
	wr32(top, TOP_CLK_CFG_1_CLR, 0x3u | (1u << 7));
	wr32(top, TOP_CLK_CFG_1_SET, 1u);
	wr32(top, TOP_CLK_CFG_UPDATE, 1u << 4);
	delay(50);
	mux = rd32(top, TOP_CLK_CFG_1);
	if ((mux & 3u) != 1u || ((mux >> 7) & 1u) != 0u) {
		hakios_keep("mtk_gpu: MFG mux switch failed (CLK_CFG_1=%#x)", mux);
		return;
	}
	g_pvr_stage = 2;

	/* 3. Power on MFG_ASYNC -> MFG (+ release INFRA bus protect) -> MFG_CORE0. */
	for (unsigned i = 0; i < 3; i++) {
		if (!spm_domain_on(spm, &mt6765_mfg_domains[i])) {
			hakios_keep("mtk_gpu: domain %s timeout (SPM %#x/%#x)",
			    mt6765_mfg_domains[i].name, rd32(spm, SPM_PWR_STATUS), rd32(spm, SPM_PWR_STATUS_2ND));
			return;
		}
		if (i == 1) {
			wr32(infra, INFRA_TOPAXI_PROT_CLR, (1u << 21) | (1u << 22));
			wr32(infra, INFRA_TOPAXI_PROT_CLR, 1u << 25);
			delay(20);
		}
	}
	g_pvr_stage = 3;

	/* 4. Map RGX (0x13000000, 512 KiB) & MFG_CFG and read BVNC. */
	g_rgx_base = ml_io_map(board->blocks.rgx, 0x80000);
	if (board->blocks.mfgcfg != 0) {
		g_mfgcfg_base = ml_io_map(board->blocks.mfgcfg, 0x1000);
	}
	if (g_rgx_base == 0) {
		hakios_keep("mtk_gpu: cannot map RGX MMIO");
		return;
	}

	uint64_t pbvnc = rd64(g_rgx_base, ROGUE_CR_CORE_ID_PBVNC);
	uint32_t core_id = rd32(g_rgx_base, ROGUE_CR_CORE_ID);
	uint32_t b = (uint32_t)((pbvnc >> 48) & 0xffffu);
	uint32_t v = (uint32_t)((pbvnc >> 32) & 0xffffu);
	uint32_t n = (uint32_t)((pbvnc >> 16) & 0xffffu);
	uint32_t c = (uint32_t)(pbvnc & 0xffffu);

	g_pvr_core_id = core_id;
	if (pbvnc == 0 || pbvnc == ~0ULL || b == 0) {
		hakios_keep("mtk_gpu: RGX read invalid (PBVNC=%#llx CORE_ID=%#x)", (unsigned long long)pbvnc, core_id);
		return;
	}
	g_pvr_bvnc_packed = pbvnc;
	snprintf(g_pvr_bvnc, sizeof(g_pvr_bvnc), "%u.%u.%u.%u", b, v, n, c);
	g_pvr_stage = 4;
	hakios_keep("mtk_gpu: PowerVR Rogue ALIVE! BVNC %s (CORE_ID=%#x @ %u MHz, VCORE=%u mV)",
	    g_pvr_bvnc, core_id, g_pvr_clk_mhz, g_pvr_vcore_mv);

#if defined(MT6765)
	if (mode >= 3u) {
		(void)pvr_stage2_boot_mips(board->blocks.rgx, g_pvr_clk_mhz * 1000000u);
	}
#endif
}

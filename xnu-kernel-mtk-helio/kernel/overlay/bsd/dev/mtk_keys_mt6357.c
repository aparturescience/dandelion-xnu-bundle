#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/conf.h>
#include <miscfs/devfs/devfs.h>
#include <sys/uio.h>
#include <sys/hakios_input.h>
#include <sys/systm.h>
#include "hakios_board.h"
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void hakios_keep(const char *format, ...) __printflike(1, 2);
#define KEYPAD_PA_DEFAULT 0x10010000u
#define PWRAP_PA_DEFAULT 0x1000d000u
#define MMIO_SIZE 0x1000u
#define KPD_KP_MEM1 0x0004u
#define KPD_KP_DEBOUNCE 0x0018u
#define KPD_KP_EN 0x0024u
#define KPD_ENABLE (1u << 0)
#define KPD_DEBOUNCE_DFLT 0x0400u
#define PWRAP_WACS2_CMD 0x0c20u
#define PWRAP_WACS2_RDATA 0x0c24u
#define PWRAP_WACS2_VLDCLR 0x0c28u
#define PWRAP_FSM_IDLE 0u
#define PWRAP_FSM_WFVLDCLR 6u
#define PWRAP_POLL_LIMIT 200000u
#define MT6357_TOPSTATUS 0x24u
#define MT6357_PWRKEY_DEB (1u << 1)
#define MT6357_HOMEKEY_DEB (1u << 3)
#define ARMPLL_CON0 0x20cu
#define ARMPLL_CON1 0x210u
#define ARMPLL_PWR_CON0 0x218u
#define ARMPLL_L_CON0 0x21cu
#define ARMPLL_L_CON1 0x220u
#define ARMPLL_L_PWR_CON0 0x228u
#define AP_PLL_CON3 0x0cu
#define PLLON_CON0 0x44u
#define PLLON_CON1 0x48u
#define MCUCFG_PA_DEFAULT 0x10200000u
#define MCUCFG_MP0_CFG 0x7a0u  /* cpu0-3: [10:9] src (1=ARMPLL_L), [21:17] div (8=/1,10=/2,11=/4) */
#define MCUCFG_MP1_CFG 0x7a4u  /* cpu4-7: [10:9] src (1=ARMPLL),   [21:17] div */
#define MT6357_VPROC_ELR0 0x14aau
#define MT6357_VPROC_DBG0 0x14a2u
#define MT6357_VSRAM_CON0 0x19fau
#define MT6357_VSRAM_DBG0 0x19ccu
#define VOLT_STEP_STOCK 96u             /* ~1119 mV (stock 2000/1500 MHz) */
#define VOLT_STEP_OC    109u            /* 1200.0 mV exact (518.75 + 109*6.25, MT6357 Vproc HW max) */
struct key_state { bool stable; bool usable; unsigned agree; };
static vm_offset_t g_kpd;
static vm_offset_t g_pwrap;
static vm_offset_t g_apmixed;
static vm_offset_t g_mcucfg;
static int g_keys_wait_channel;
static bool g_pmic_fail_logged;
static inline uint32_t mmio_read(vm_offset_t base, uint32_t offset) { return *(volatile uint32_t *)(base + offset); }
static inline void mmio_write(vm_offset_t base, uint32_t offset, uint32_t value) { __asm__ volatile("dmb oshst" ::: "memory"); *(volatile uint32_t *)(base + offset) = value; __asm__ volatile("dsb osh" ::: "memory"); }
static void keys_wait_ms(unsigned ms) { uint64_t deadline; clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline); (void)assert_wait_deadline(&g_keys_wait_channel, THREAD_UNINT, deadline); thread_block(THREAD_CONTINUE_NULL); }
static bool pmic_read16(uint32_t address, uint16_t *value) {
	uint32_t spin;
	for (spin = 0; spin < PWRAP_POLL_LIMIT; spin++) {
		if (((mmio_read(g_pwrap, PWRAP_WACS2_RDATA) >> 16) & 7u) == PWRAP_FSM_IDLE) break;
	}
	if (spin == PWRAP_POLL_LIMIT) return false;
	mmio_write(g_pwrap, PWRAP_WACS2_CMD, (address >> 1) << 16);
	for (spin = 0; spin < PWRAP_POLL_LIMIT; spin++) {
		if (((mmio_read(g_pwrap, PWRAP_WACS2_RDATA) >> 16) & 7u) == PWRAP_FSM_WFVLDCLR) break;
	}
	if (spin == PWRAP_POLL_LIMIT) return false;
	*value = (uint16_t)(mmio_read(g_pwrap, PWRAP_WACS2_RDATA) & 0xffffu);
	mmio_write(g_pwrap, PWRAP_WACS2_VLDCLR, 1u);
	return true;
}
static bool pmic_write16(uint32_t address, uint16_t value) {
	uint32_t spin;
	bool ok = false;
	for (spin = 0; spin < PWRAP_POLL_LIMIT; spin++) {
		if (((mmio_read(g_pwrap, PWRAP_WACS2_RDATA) >> 16) & 7u) == PWRAP_FSM_IDLE) break;
	}
	if (spin < PWRAP_POLL_LIMIT) {
		mmio_write(g_pwrap, PWRAP_WACS2_CMD, (1u << 31) | ((address >> 1) << 16) | value);
		for (spin = 0; spin < PWRAP_POLL_LIMIT; spin++) {
			if (((mmio_read(g_pwrap, PWRAP_WACS2_RDATA) >> 16) & 7u) == PWRAP_FSM_IDLE) break;
		}
		ok = spin < PWRAP_POLL_LIMIT;
	}
	return ok;
}
static bool pmic_topstatus(uint16_t *status) {
	bool ok;
	mtk_pwrap_lock();
	ok = pmic_read16(MT6357_TOPSTATUS, status);
	mtk_pwrap_unlock();
	return ok;
}
static void key_update(struct key_state *key, bool raw, uint32_t button) {
	if (!key->usable) {
		if (!raw) { key->usable = true; key->stable = false; key->agree = 0; }
		return;
	}
	if (raw != key->stable) {
		if (++key->agree >= 2u) {
			key->agree = 0;
			key->stable = raw;
			printf("mtkkeys6357: button %u %s\n", button, raw ? "down" : "up");
			hakios_touch_post(raw ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, button, 0, 0);
		}
	} else {
		key->agree = 0;
	}
}
static uint32_t pll_mhz(uint32_t con1) {
	uint32_t posdiv = 1u << ((con1 >> 24) & 7);
	return (uint32_t)((uint64_t)(con1 & 0x3fffff) * 26 / (1u << 14) / posdiv);
}
static uint32_t pll_dds(uint32_t vco_mhz) {
	return ((vco_mhz << 14) / 26) & 0x3fffff;
}
static uint32_t vproc_mv(uint32_t step) {
	return (51875u + step * 625u) / 100u;
}
static uint32_t pll_set_posdiv(uint32_t reg, uint32_t target_mhz, uint32_t want_posdiv) {
	uint32_t orig = mmio_read(g_apmixed, reg);
	uint32_t base = orig & ~((7u << 24) | 0x3fffffu | (1u << 31));
	uint32_t vco = target_mhz << want_posdiv;
	uint32_t dds = pll_dds(vco);
	uint32_t val = base | (want_posdiv << 24) | dds;
	/* Two-step write matching Linux clk-pll.c: write PCW+POSDIV, then assert PCW_CHG (bit 31). */
	mmio_write(g_apmixed, reg, val);
	uint32_t mid = mmio_read(g_apmixed, reg);
	mmio_write(g_apmixed, reg, val | (1u << 31));
	uint32_t imm = mmio_read(g_apmixed, reg);
	keys_wait_ms(20);
	uint32_t fin = mmio_read(g_apmixed, reg);
	if (fin != (val & 0x7fffffffu) && fin != (val | (1u << 31))) {
		hakios_keep("cpufreq: reg %#x orig=%#x wr=%#x mid=%#x imm=%#x fin=%#x",
		    reg, orig, val, mid, imm, fin);
	}
	return fin;
}
static void cpufreq_set(uint32_t how) {
	uint32_t c0, c1, vproc = 0, vsram = 0;
	if (g_apmixed == 0) { hakios_keep("cpufreq: no APMIXED block; left as it is"); return; }
	c0 = mmio_read(g_apmixed, ARMPLL_L_CON1);
	c1 = mmio_read(g_apmixed, ARMPLL_CON1);
	uint32_t pll3_before = mmio_read(g_apmixed, AP_PLL_CON3);
	uint32_t pllon0_before = mmio_read(g_apmixed, PLLON_CON0);
	uint32_t pllon1_before = mmio_read(g_apmixed, PLLON_CON1);
	uint32_t mp0_before = g_mcucfg ? mmio_read(g_mcucfg, MCUCFG_MP0_CFG) : 0u;
	uint32_t mp1_before = g_mcucfg ? mmio_read(g_mcucfg, MCUCFG_MP1_CFG) : 0u;
	hakios_keep("cpufreq: AP_PLL_CON3=%#x PLLON_CON0=%#x PLLON_CON1=%#x MCU MP0=%#x(src=%u div=%u) MP1=%#x(src=%u div=%u)",
	    pll3_before, pllon0_before, pllon1_before,
	    mp0_before, (mp0_before >> 9) & 3u, (mp0_before >> 17) & 0x1fu,
	    mp1_before, (mp1_before >> 9) & 3u, (mp1_before >> 17) & 0x1fu);
	mtk_pwrap_lock();
	if (!pmic_read16(MT6357_VPROC_DBG0, (uint16_t *)&vproc)) {
		mtk_pwrap_unlock();
		hakios_keep("cpufreq: the PMIC does not answer; left as it is");
		return;
	}
	{
		uint16_t vs = 0;
		if (!pmic_read16(MT6357_VSRAM_DBG0, &vs)) {
			mtk_pwrap_unlock();
			hakios_keep("cpufreq: the PMIC does not answer; left as it is");
			return;
		}
		vsram = vs;
	}
	mtk_pwrap_unlock();
	vproc &= 0x7f;
	vsram = vsram >> 8 & 0x7f;
	hakios_keep("cpufreq: cluster 0 at %u MHz (CON0 %#x CON1 %#x PWR %#x), cluster 1 at %u MHz (CON0 %#x CON1 %#x PWR %#x), Vproc step %u (%u mV), VSRAM step %u (%u mV)",
	    pll_mhz(c0), mmio_read(g_apmixed, ARMPLL_L_CON0), c0, mmio_read(g_apmixed, ARMPLL_L_PWR_CON0),
	    pll_mhz(c1), mmio_read(g_apmixed, ARMPLL_CON0), c1, mmio_read(g_apmixed, ARMPLL_PWR_CON0),
	    vproc, vproc_mv(vproc), vsram, vproc_mv(vsram));
	if (how < 2) return;
	if ((c0 >> 24 & 7) != 1 || pll_mhz(c0) < 800 || pll_mhz(c0) > 1650 ||
	    (c1 >> 24 & 7) != 1 || pll_mhz(c1) < 800 || pll_mhz(c1) > 1650 ||
	    vproc < 40 || vproc > 64) {
		hakios_keep("cpufreq: not as the boot loader leaves it; left as it is");
		return;
	}
	/* MT6762G dandelion OPPs (from the working Android recovery kernel):
	 *   cluster 0 (cpu0-3): up to 2001 MHz at Vproc 993.75 mV
	 *   cluster 1 (cpu4-7): up to 1500 MHz at Vproc 993.75 mV
	 *   VSRAM 1093.75 mV when both clusters are at maximum.
	 * step 76 = 993.75 mV, step 92 = 1093.75 mV, step 96 = 1118.75 mV. */
	uint32_t vproc_step = (how >= 3u) ? 76u : 96u;
	uint32_t vsram_step = (how >= 3u) ? 92u : 96u;
	mtk_pwrap_lock();
	{
		uint16_t elr_was = 0, con = 0;
		if (!pmic_read16(MT6357_VSRAM_CON0, &con) ||
		    !pmic_write16(MT6357_VSRAM_CON0, (uint16_t)((con & ~0x7fu) | vsram_step))) {
			mtk_pwrap_unlock();
			hakios_keep("cpufreq: VSRAM could not be set; left as it is");
			return;
		}
		if (!pmic_read16(MT6357_VPROC_ELR0, &elr_was) ||
		    !pmic_write16(MT6357_VPROC_ELR0, (uint16_t)((elr_was & ~0x7fu) | vproc_step))) {
			mtk_pwrap_unlock();
			hakios_keep("cpufreq: Vproc could not be set; left as it is");
			return;
		}
	}
	mtk_pwrap_unlock();
	keys_wait_ms(2);
	mtk_pwrap_lock();
	{
		uint16_t vproc_now = 0;
		if (!pmic_read16(MT6357_VPROC_DBG0, &vproc_now) || (vproc_now & 0x7f) != vproc_step) {
			mtk_pwrap_unlock();
			hakios_keep("cpufreq: Vproc reads step %u, not %u; the clock left as it is",
			    vproc_now & 0x7f, vproc_step);
			return;
		}
	}
	mtk_pwrap_unlock();

	/*
	 * LK leaves the PLL hardware-control bits set for ARMPLL (cluster 1), which
	 * makes ARMPLL_CON1 (0x210) ignore writes.  The MTK Linux clock driver clears
	 * these PLLON_CON bits in its probe before touching PLLs; do the same before
	 * programming the PLLs (exactly the mask used by clk-mt6765.c).
	 */
	mmio_write(g_apmixed, AP_PLL_CON3, mmio_read(g_apmixed, AP_PLL_CON3) & 0xFFFFFFE1u);
	mmio_write(g_apmixed, PLLON_CON0, mmio_read(g_apmixed, PLLON_CON0) & 0x01041041u);
	mmio_write(g_apmixed, PLLON_CON1, mmio_read(g_apmixed, PLLON_CON1) & 0x01041041u);

	/*
	 * Keep POSDIV=/2 on both clusters (bits 26:24 = 1).  Writing POSDIV=0
	 * while the CPUs are running glitches the clock (the divider takes effect
	 * before PCW_CHG latches the new DDS -> a transient ~3 GHz -> panic), so
	 * cluster 0 stays at the proven 1900 MHz (VCO 3800) and cluster 1 goes to
	 * 1500 MHz (VCO 3000).  Both only change the DDS value with PCW_CHG.
	 */
	uint32_t c0_after = pll_set_posdiv(ARMPLL_L_CON1, (how >= 3u) ? 1900u : 1800u, 1u);
	uint32_t c1_after = pll_set_posdiv(ARMPLL_CON1, 1500u, 1u);

	/* Only touch MCUCFG if a cluster's clock source is not its ARM PLL; LK
	 * already leaves src=1 and the divider /1 (field value 0) on this phone. */
	if (g_mcucfg != 0) {
		uint32_t mp0 = mmio_read(g_mcucfg, MCUCFG_MP0_CFG);
		uint32_t mp1 = mmio_read(g_mcucfg, MCUCFG_MP1_CFG);
		if (((mp0 >> 9) & 3u) != 1u) {
			uint32_t want0 = (mp0 & ~(3u << 9)) | (1u << 9);
			mmio_write(g_mcucfg, MCUCFG_MP0_CFG, want0);
		}
		if (((mp1 >> 9) & 3u) != 1u) {
			uint32_t want1 = (mp1 & ~(3u << 9)) | (1u << 9);
			mmio_write(g_mcucfg, MCUCFG_MP1_CFG, want1);
		}
		keys_wait_ms(1);
		hakios_keep("cpufreq: MCUCFG MP0 %#x->%#x (src=%u div=%u), MP1 %#x->%#x (src=%u div=%u)",
		    mp0, mmio_read(g_mcucfg, MCUCFG_MP0_CFG), (mmio_read(g_mcucfg, MCUCFG_MP0_CFG) >> 9) & 3u, (mmio_read(g_mcucfg, MCUCFG_MP0_CFG) >> 17) & 0x1fu,
		    mp1, mmio_read(g_mcucfg, MCUCFG_MP1_CFG), (mmio_read(g_mcucfg, MCUCFG_MP1_CFG) >> 9) & 3u, (mmio_read(g_mcucfg, MCUCFG_MP1_CFG) >> 17) & 0x1fu);
	}

	{
		uint16_t vs = 0;
		mtk_pwrap_lock();
		(void)pmic_read16(MT6357_VSRAM_DBG0, &vs);
		mtk_pwrap_unlock();
		hakios_keep("cpufreq: cluster 0 at %u MHz (CON0 %#x CON1 %#x), cluster 1 at %u MHz (CON0 %#x CON1 %#x), Vproc step %u (%u mV), VSRAM step %u (%u mV)",
		    pll_mhz(c0_after), mmio_read(g_apmixed, ARMPLL_L_CON0), c0_after,
		    pll_mhz(c1_after), mmio_read(g_apmixed, ARMPLL_CON0), c1_after,
		    vproc_step, vproc_mv(vproc_step),
		    vs >> 8 & 0x7f, vproc_mv(vs >> 8 & 0x7f));
	}
}
static void keys_thread(void *argument, wait_result_t result) {
	struct key_state volume_down = { false, false, 0 };
	struct key_state volume_up = { false, false, 0 };
	struct key_state power = { false, false, 0 };
	const struct hakios_board *board = hakios_board();
	uint64_t keypad_pa = KEYPAD_PA_DEFAULT;
	uint64_t pwrap_pa = PWRAP_PA_DEFAULT;
	uint64_t apmixed_pa = 0x1000c000u;
	(void)argument;
	(void)result;
	if (board != NULL) {
		if (board->blocks.keypad != 0) keypad_pa = board->blocks.keypad;
		if (board->blocks.pwrap != 0) pwrap_pa = board->blocks.pwrap;
		if (board->blocks.apmixed != 0) apmixed_pa = board->blocks.apmixed;
	}
	g_kpd = ml_io_map(keypad_pa, MMIO_SIZE);
	g_pwrap = ml_io_map(pwrap_pa, MMIO_SIZE);
	g_apmixed = ml_io_map(apmixed_pa, MMIO_SIZE);
	g_mcucfg = ml_io_map(MCUCFG_PA_DEFAULT, MMIO_SIZE);
	if (g_kpd == 0 || g_pwrap == 0) {
		printf("mtkkeys6357: cannot map keypad or pwrap\n");
		thread_terminate(current_thread());
		return;
	}
	if ((mmio_read(g_kpd, KPD_KP_EN) & KPD_ENABLE) == 0) {
		mmio_write(g_kpd, KPD_KP_EN, mmio_read(g_kpd, KPD_KP_EN) | KPD_ENABLE);
	}
	if ((mmio_read(g_kpd, KPD_KP_DEBOUNCE) & 0x3fffu) == 0) {
		mmio_write(g_kpd, KPD_KP_DEBOUNCE, KPD_DEBOUNCE_DFLT);
	}
	printf("mtkkeys6357: started (keypad %#llx, pwrap %#llx)\n",
	    (unsigned long long)keypad_pa, (unsigned long long)pwrap_pa);
	{
		uint32_t how = 0;
		if (PE_parse_boot_argn("mtk_cpufreq", &how, sizeof(how)) && how != 0) {
			cpufreq_set(how);
		}
	}
	for (;;) {
		uint32_t mem1 = mmio_read(g_kpd, KPD_KP_MEM1);
		uint16_t top = 0;
		bool pmic_ok = pmic_topstatus(&top);
		key_update(&volume_down, (mem1 & 2u) == 0, HAKIOS_BUTTON_VOLUME_DOWN);
		key_update(&volume_up, ((mem1 & 1u) == 0) || (pmic_ok && (top & MT6357_HOMEKEY_DEB) == 0), HAKIOS_BUTTON_VOLUME_UP);
		if (pmic_ok) {
			key_update(&power, (top & MT6357_PWRKEY_DEB) == 0, HAKIOS_BUTTON_LOCK);
		} else if (!g_pmic_fail_logged) {
			g_pmic_fail_logged = true;
			printf("mtkkeys6357: PMIC TOPSTATUS read failed; retrying\n");
		}
		keys_wait_ms(20);
	}
}
#define GPIO_PA_TORCH   0x10005000u
#define TORCH_PIN_HWCE  150u
#define TORCH_PIN_HWEN  151u
static vm_offset_t g_torch_gpio;
static uint32_t g_torch_level;

static void torch_pin_out(uint32_t pin, int level) {
	uint32_t mode_off = 0x300u + 0x10u * (pin / 8u);
	uint32_t shift = 4u * (pin % 8u);
	uint32_t bank = pin / 32u, bit = 1u << (pin % 32u);
	mmio_write(g_torch_gpio, mode_off, mmio_read(g_torch_gpio, mode_off) & ~(0xfu << shift));
	mmio_write(g_torch_gpio, (level ? 0x104u : 0x108u) + 0x10u * bank, bit);
	mmio_write(g_torch_gpio, 0x004u + 0x10u * bank, bit);
}

static int torch_open(dev_t dev __unused, int flags __unused, int devtype __unused, struct proc *p __unused) { return 0; }
static int torch_close(dev_t dev __unused, int flags __unused, int devtype __unused, struct proc *p __unused) { return 0; }
static int torch_read(dev_t dev __unused, struct uio *uio, int ioflag __unused) {
	uint32_t v = g_torch_level;
	if (uio_resid(uio) < (user_ssize_t)sizeof(v)) return EINVAL;
	return uiomove((caddr_t)&v, sizeof(v), uio);
}
static int torch_write(dev_t dev __unused, struct uio *uio, int ioflag __unused) {
	uint32_t v = 0;
	int err;
	if (uio_resid(uio) < (user_ssize_t)sizeof(v)) return EINVAL;
	err = uiomove((caddr_t)&v, sizeof(v), uio);
	if (err) return err;
	if (v > 1000u) v = 1000u;
	g_torch_level = v;
	if (g_torch_gpio != 0) {
		torch_pin_out(TORCH_PIN_HWEN, 0);
		torch_pin_out(TORCH_PIN_HWCE, v > 0 ? 1 : 0);
	}
	return 0;
}

static const struct cdevsw torch_cdevsw = {
	.d_open = torch_open, .d_close = torch_close, .d_read = torch_read, .d_write = torch_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void mtk_torch_init(void) {
	uint32_t t = 0;
	int major;
	if (!PE_parse_boot_argn("torch", &t, sizeof(t)) || t == 0) return;
	g_torch_gpio = ml_io_map(GPIO_PA_TORCH, MMIO_SIZE);
	if (g_torch_gpio == 0) return;
	torch_pin_out(TORCH_PIN_HWCE, 0);
	torch_pin_out(TORCH_PIN_HWEN, 0);
	major = cdevsw_add(-1, &torch_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-torch") == NULL) {
		printf("mtk-torch: cannot create /dev/hakios-torch\n");
	} else {
		printf("mtk-torch: /dev/hakios-torch ready (SY7803 GPIO %u/%u)\n", TORCH_PIN_HWCE, TORCH_PIN_HWEN);
	}
}

void mtk_keys_mt6357_init(void) {
	const struct hakios_board *board = hakios_board();
	uint32_t which = 0;
	thread_t thread;
	if (board == NULL || (board->features & HAKIOS_HAS_KEYS_MT6357) == 0) return;
	mtk_torch_init();
	if (PE_parse_boot_argn("buttons", &which, sizeof(which)) && which == 0) return;
	if (kernel_thread_start(keys_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("mtkkeys6357: cannot start the thread that reads the buttons\n");
	}
}

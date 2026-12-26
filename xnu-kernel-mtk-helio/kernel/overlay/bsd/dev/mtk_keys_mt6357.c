#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <stdint.h>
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
	uint32_t volt_step = (how >= 3u) ? VOLT_STEP_OC : VOLT_STEP_STOCK;
	uint32_t c0_target = (how >= 3u) ? 2300u : 2000u;
	uint32_t c1_target = (how >= 3u) ? 1800u : 1500u;
	mtk_pwrap_lock();
	{
		uint16_t elr_was = 0, con = 0;
		if (!pmic_read16(MT6357_VSRAM_CON0, &con) ||
		    !pmic_write16(MT6357_VSRAM_CON0, (uint16_t)((con & ~0x7fu) | volt_step))) {
			mtk_pwrap_unlock();
			hakios_keep("cpufreq: VSRAM could not be raised; left as it is");
			return;
		}
		if (!pmic_read16(MT6357_VPROC_ELR0, &elr_was) ||
		    !pmic_write16(MT6357_VPROC_ELR0, (uint16_t)((elr_was & ~0x7fu) | volt_step))) {
			mtk_pwrap_unlock();
			hakios_keep("cpufreq: Vproc could not be raised; left as it is");
			return;
		}
	}
	mtk_pwrap_unlock();
	keys_wait_ms(2);
	mtk_pwrap_lock();
	{
		uint16_t vproc_now = 0;
		if (!pmic_read16(MT6357_VPROC_DBG0, &vproc_now) || (vproc_now & 0x7f) != volt_step) {
			mtk_pwrap_unlock();
			hakios_keep("cpufreq: Vproc reads step %u, not %u; the clock left as it is",
			    vproc_now & 0x7f, volt_step);
			return;
		}
	}
	mtk_pwrap_unlock();
	/*
	 * MT6762G (dandelion): CON1 POSDIV stays latched at /2 (1) on both clusters.
	 * Use posdiv=/2 with safe VCO <= 3800 MHz:
	 *   mtk_cpufreq=2: 1800/1500 MHz (VCO 3600/3000) @ ~1119 mV
	 *   mtk_cpufreq=3: 1900/1800 MHz (VCO 3800/3600) @ 1200 mV
	 */
	uint32_t c0_vco = (how >= 3u) ? 3800u : 3600u;
	uint32_t c1_vco = (how >= 3u) ? 3600u : 3000u;
	uint32_t c0_after = pll_set_posdiv(ARMPLL_L_CON1, c0_vco / 2u, 1u);
	uint32_t c1_after = pll_set_posdiv(ARMPLL_CON1, c1_vco / 2u, 1u);
	(void)c0_target;
	(void)c1_target;

	{
		uint16_t vs = 0;
		mtk_pwrap_lock();
		(void)pmic_read16(MT6357_VSRAM_DBG0, &vs);
		mtk_pwrap_unlock();
		hakios_keep("cpufreq: cluster 0 at %u MHz (CON0 %#x CON1 %#x), cluster 1 at %u MHz (CON0 %#x CON1 %#x), Vproc step %u (%u mV), VSRAM step %u (%u mV)",
		    pll_mhz(c0_after), mmio_read(g_apmixed, ARMPLL_L_CON0), c0_after,
		    pll_mhz(c1_after), mmio_read(g_apmixed, ARMPLL_CON0), c1_after,
		    volt_step, vproc_mv(volt_step),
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
		key_update(&volume_down, (mem1 & 1u) == 0, HAKIOS_BUTTON_VOLUME_DOWN);
		if (pmic_topstatus(&top)) {
			key_update(&power, (top & MT6357_PWRKEY_DEB) == 0, HAKIOS_BUTTON_LOCK);
			key_update(&volume_up, (top & MT6357_HOMEKEY_DEB) == 0, HAKIOS_BUTTON_VOLUME_UP);
		} else if (!g_pmic_fail_logged) {
			g_pmic_fail_logged = true;
			printf("mtkkeys6357: PMIC TOPSTATUS read failed; retrying\n");
		}
		keys_wait_ms(20);
	}
}
void mtk_keys_mt6357_init(void) {
	const struct hakios_board *board = hakios_board();
	uint32_t which = 0;
	thread_t thread;
	if (board == NULL || (board->features & HAKIOS_HAS_KEYS_MT6357) == 0) return;
	if (PE_parse_boot_argn("buttons", &which, sizeof(which)) && which == 0) return;
	if (kernel_thread_start(keys_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("mtkkeys6357: cannot start the thread that reads the buttons\n");
	}
}

/*
 * MT6765 AFE + MT6357 PMIC audio codec + GPIO153 speaker amp sink for /dev/hakios-audio.
 * Activated by boot-arg mtk_audio=1 on Xiaomi Redmi 9A (dandelion).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/hakios_audio.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t kmem_alloc_contig(vm_map_t map, vm_offset_t *addrp, vm_size_t size,
    vm_offset_t mask, ppnum_t max_pnum, ppnum_t pnum_mask, kma_flags_t flags, vm_tag_t tag);
extern uint64_t kvtophys(vm_offset_t va);
extern void hakios_keep(const char *format, ...) __printflike(1, 2);

#define TOPCK_PA        0x10000000ULL
#define INFRA_PA        0x10001000ULL
#define GPIO_PA         0x10005000ULL
#define PWRAP_PA        0x1000d000ULL
#define AFE_PA          0x11220000ULL
#define MMIO_SIZE       0x1000u

/* TOPCKGEN */
#define CLK_CFG_UPDATE  0x004u
#define CLK_CFG_3_SET   0x074u
#define CLK_CFG_3_CLR   0x078u
#define CLK_CFG_4_SET   0x084u
#define CLK_CFG_4_CLR   0x088u

/* INFRACFG */
#define IFR3_CG_CLR     0x08cu
#define IFR4_CG_CLR     0x0a8u

/* PWRAP */
#define PWRAP_WACS2_CMD     0x0c20u
#define PWRAP_WACS2_RDATA   0x0c24u
#define PWRAP_WACS2_VLDCLR  0x0c28u
#define PWRAP_FSM_IDLE      0u
#define PWRAP_FSM_WFVLDCLR  6u
#define PWRAP_POLL_LIMIT    200000u

/* MT6765 AFE */
#define AUDIO_TOP_CON0              0x0000u
#define AFE_DAC_CON0                0x0010u
#define AFE_DAC_CON1                0x0014u
#define AFE_CONN3                   0x002cu
#define AFE_CONN4                   0x0030u
#define AFE_DL1_BASE                0x0040u
#define AFE_DL1_CUR                 0x0044u
#define AFE_DL1_END                 0x0048u
#define AFE_CONN_24BIT              0x006cu
#define AFE_VUL_BASE                0x0080u
#define AFE_VUL_END                 0x0088u
#define AFE_VUL_CUR                 0x008cu
#define AFE_DL1_BASE_MSB            0x0b00u
#define AFE_DL1_END_MSB             0x0b08u
#define AFE_VUL_BASE_MSB            0x0b30u
#define AFE_VUL_END_MSB             0x0b38u
#define AFE_ADDA_DL_SRC2_CON0       0x0108u
#define AFE_ADDA_DL_SRC2_CON1       0x010cu
#define AFE_ADDA_UL_SRC_CON0        0x0114u
#define AFE_ADDA_TOP_CON0           0x0120u
#define AFE_ADDA_UL_DL_CON0         0x0124u
#define AFE_ADDA_UL_SRC_MON0        0x0148u
#define AFE_ADDA_UL_SRC_MON1        0x014cu
#define AFE_ADDA_PREDIS_CON0        0x0260u
#define AFE_ADDA_PREDIS_CON1        0x0264u
#define AFE_ADDA_UL_IIR_CON0        0x0290u
#define AFE_ADDA_UL_IIR_CON1        0x0294u
#define AFE_ADDA_UL_IIR_CON2        0x0298u
#define AFE_ADDA_UL_IIR_CON3        0x029cu
#define AFE_ADDA_UL_IIR_CON4        0x02a0u
#define AFE_CONN9                   0x0440u
#define AFE_CONN10                  0x0444u
#define AFE_ADDA_DL_SDM_DCCOMP_CON  0x0c50u
#define AFE_ADDA_MTKAIF_CFG0        0x0e00u
#define AFE_ADDA_MTKAIF_RX_CFG0     0x0e20u
#define AFE_ADDA_MTKAIF_RX_CFG2     0x0e28u
#define AFE_ADDA_MTKAIF_MON0        0x0e34u
#define AFE_AUD_PAD_TOP_CFG         0x0e40u

/* MT6357 PMIC registers */
#define PMIC_TOP_CKPDN_CON0     0x0088u
#define PMIC_GPIO_MISO_MODE     0x00bcu
#define PMIC_GPIO_MOSI_MODE     0x00beu
#define PMIC_PAD_AUD_DRV        0x00c0u
#define DCXO_CW14               0x07acu
#define AUD_PMIC_REG_BASE       0x2080u
#define AUD_TOP_CKPDN_CON0      (AUD_PMIC_REG_BASE + 0x000cu)
#define AUDNCP_CLKDIV_CON0      (AUD_PMIC_REG_BASE + 0x0034u)
#define AUDNCP_CLKDIV_CON1      (AUD_PMIC_REG_BASE + 0x0036u)
#define AUDNCP_CLKDIV_CON2      (AUD_PMIC_REG_BASE + 0x0038u)
#define AUDNCP_CLKDIV_CON3      (AUD_PMIC_REG_BASE + 0x003au)
#define AUDNCP_CLKDIV_CON4      (AUD_PMIC_REG_BASE + 0x003cu)
#define AFE_UL_DL_CON0          (AUD_PMIC_REG_BASE + 0x0088u)
#define AFE_DL_SRC2_CON0_L      (AUD_PMIC_REG_BASE + 0x008au)
#define AFE_UL_SRC_CON0_H       (AUD_PMIC_REG_BASE + 0x008cu)
#define AFE_UL_SRC_CON0_L       (AUD_PMIC_REG_BASE + 0x008eu)
#define PMIC_AFE_TOP_CON0       (AUD_PMIC_REG_BASE + 0x0090u)
#define PMIC_AUDIO_TOP_CON0     (AUD_PMIC_REG_BASE + 0x0092u)
#define AFUNC_AUD_CON0          (AUD_PMIC_REG_BASE + 0x0096u)
#define AFUNC_AUD_CON2          (AUD_PMIC_REG_BASE + 0x009au)
#define PMIC_MTKAIF_CFG0        (AUD_PMIC_REG_BASE + 0x00b4u)
#define PMIC_ADC_DCC_CON0       (AUD_PMIC_REG_BASE + 0x00c6u)
#define PMIC_ADC_DCC_CON1       (AUD_PMIC_REG_BASE + 0x00c8u)
#define PMIC_MTKAIF_TX_CFG      (AUD_PMIC_REG_BASE + 0x00ccu)
#define AUDENC_ANA_CON0         (AUD_PMIC_REG_BASE + 0x0108u)
#define AUDENC_ANA_CON1         (AUD_PMIC_REG_BASE + 0x010au)
#define AUDENC_ANA_CON3         (AUD_PMIC_REG_BASE + 0x010eu)
#define AUDENC_ANA_CON6         (AUD_PMIC_REG_BASE + 0x0114u)
#define AUDENC_ANA_CON7         (AUD_PMIC_REG_BASE + 0x0116u)
#define AUDENC_ANA_CON8         (AUD_PMIC_REG_BASE + 0x0118u)
#define AUDENC_ANA_CON9         (AUD_PMIC_REG_BASE + 0x011au)
#define AUDDEC_ANA_CON0         (AUD_PMIC_REG_BASE + 0x0188u)
#define AUDDEC_ANA_CON2         (AUD_PMIC_REG_BASE + 0x018cu)
#define AUDDEC_ANA_CON3         (AUD_PMIC_REG_BASE + 0x018eu)
#define AUDDEC_ANA_CON4         (AUD_PMIC_REG_BASE + 0x0190u)
#define AUDDEC_ANA_CON6         (AUD_PMIC_REG_BASE + 0x0194u)
#define AUDDEC_ANA_CON7         (AUD_PMIC_REG_BASE + 0x0196u)
#define AUDDEC_ANA_CON9         (AUD_PMIC_REG_BASE + 0x019au)
#define AUDDEC_ANA_CON10        (AUD_PMIC_REG_BASE + 0x019cu)
#define AUDDEC_ANA_CON11        (AUD_PMIC_REG_BASE + 0x019eu)
#define AUDDEC_ANA_CON12        (AUD_PMIC_REG_BASE + 0x01a0u)
#define AUDDEC_ANA_CON13        (AUD_PMIC_REG_BASE + 0x01a2u)
#define ZCD_CON0                (AUD_PMIC_REG_BASE + 0x0208u)
#define ZCD_CON1                (AUD_PMIC_REG_BASE + 0x020au)

#define DL_GAIN_0DB             8u
#define DL_GAIN_N_40DB          0x1fu
#define DL_GAIN_N_40DB_REG      ((DL_GAIN_N_40DB << 7) | DL_GAIN_N_40DB)
#define DL_GAIN_0DB_REG         ((DL_GAIN_0DB << 7) | DL_GAIN_0DB)

#define SPK_AMP_GPIO            153u
#define DMA_FRAMES              4096u
#define DMA_BYTES               (DMA_FRAMES * HAKIOS_AUDIO_FRAME)
#define SW_RING_FRAMES          16384u
#define DMA_AHEAD_FRAMES        1024u

static vm_offset_t g_topck, g_infra, g_gpio, g_pwrap, g_afe;
static vm_offset_t g_dma_va;
static uint64_t g_dma_pa;
static vm_offset_t g_vul_va;
static uint64_t g_vul_pa;
static uint32_t g_vul_rd;
static bool g_mic_active;
static int g_mic_mon0, g_mic_mon1, g_mic_kaif, g_mic_pmic, g_mic_ana, g_mic_ain;
static int g_mic_tx, g_mic_pad;

SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, mic_mon0, CTLFLAG_RD | CTLFLAG_LOCKED, &g_mic_mon0, 0, "");
SYSCTL_INT(_kern_hakios, OID_AUTO, mic_mon1, CTLFLAG_RD | CTLFLAG_LOCKED, &g_mic_mon1, 0, "");
SYSCTL_INT(_kern_hakios, OID_AUTO, mic_kaif, CTLFLAG_RD | CTLFLAG_LOCKED, &g_mic_kaif, 0, "");
SYSCTL_INT(_kern_hakios, OID_AUTO, mic_pmic, CTLFLAG_RD | CTLFLAG_LOCKED, &g_mic_pmic, 0, "");
SYSCTL_INT(_kern_hakios, OID_AUTO, mic_ana, CTLFLAG_RD | CTLFLAG_LOCKED, &g_mic_ana, 0, "");
SYSCTL_INT(_kern_hakios, OID_AUTO, mic_tx, CTLFLAG_RD | CTLFLAG_LOCKED, &g_mic_tx, 0, "");
SYSCTL_INT(_kern_hakios, OID_AUTO, mic_pad, CTLFLAG_RD | CTLFLAG_LOCKED, &g_mic_pad, 0, "");
SYSCTL_INT(_kern_hakios, OID_AUTO, mic_ain, CTLFLAG_RW | CTLFLAG_LOCKED, &g_mic_ain, 0, "");

static LCK_GRP_DECLARE(mtk_audio_lck_grp, "mtk-audio");
static LCK_MTX_DECLARE(mtk_audio_lock, &mtk_audio_lck_grp);
static int16_t g_sw_ring[SW_RING_FRAMES * 2];
static uint32_t g_sw_head, g_sw_tail;
static uint32_t g_dma_wr;
static uint32_t g_idle_ticks;
static uint32_t g_vol_q15 = 32768u;
static bool g_pump_armed;
static bool g_hw_ready;
static thread_call_t g_pump_call;
static int g_wait_chan;

static inline uint32_t
mmio_rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
mmio_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile("dsb osh" ::: "memory");
}

static inline void
mmio_set(vm_offset_t base, uint32_t off, uint32_t val, uint32_t mask)
{
	uint32_t v = mmio_rd(base, off);
	mmio_wr(base, off, (v & ~mask) | (val & mask));
}

static void
aud_delay_us(unsigned us)
{
	uint64_t deadline;
	clock_interval_to_deadline(us, NSEC_PER_USEC, &deadline);
	(void)assert_wait_deadline(&g_wait_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static bool
pmic_read16(uint32_t addr, uint16_t *val)
{
	uint32_t spin;
	for (spin = 0; spin < PWRAP_POLL_LIMIT; spin++) {
		if (((mmio_rd(g_pwrap, PWRAP_WACS2_RDATA) >> 16) & 7u) == PWRAP_FSM_IDLE)
			break;
	}
	if (spin == PWRAP_POLL_LIMIT)
		return false;
	mmio_wr(g_pwrap, PWRAP_WACS2_CMD, (addr >> 1) << 16);
	for (spin = 0; spin < PWRAP_POLL_LIMIT; spin++) {
		if (((mmio_rd(g_pwrap, PWRAP_WACS2_RDATA) >> 16) & 7u) == PWRAP_FSM_WFVLDCLR)
			break;
	}
	if (spin == PWRAP_POLL_LIMIT)
		return false;
	*val = (uint16_t)(mmio_rd(g_pwrap, PWRAP_WACS2_RDATA) & 0xffffu);
	mmio_wr(g_pwrap, PWRAP_WACS2_VLDCLR, 1u);
	return true;
}

static bool
pmic_write16(uint32_t addr, uint16_t val)
{
	uint32_t spin;
	for (spin = 0; spin < PWRAP_POLL_LIMIT; spin++) {
		if (((mmio_rd(g_pwrap, PWRAP_WACS2_RDATA) >> 16) & 7u) == PWRAP_FSM_IDLE)
			break;
	}
	if (spin == PWRAP_POLL_LIMIT)
		return false;
	mmio_wr(g_pwrap, PWRAP_WACS2_CMD, (1u << 31) | ((addr >> 1) << 16) | val);
	for (spin = 0; spin < PWRAP_POLL_LIMIT; spin++) {
		if (((mmio_rd(g_pwrap, PWRAP_WACS2_RDATA) >> 16) & 7u) == PWRAP_FSM_IDLE)
			return true;
	}
	return false;
}

static void
pmic_set16(uint32_t addr, uint16_t val, uint16_t mask)
{
	uint16_t cur = 0;
	if (mask == 0xffffu) {
		(void)pmic_write16(addr, val);
		return;
	}
	if (pmic_read16(addr, &cur))
		(void)pmic_write16(addr, (uint16_t)((cur & ~mask) | (val & mask)));
}

static void
gpio_mode(uint32_t pin, uint32_t mode)
{
	uint32_t off = 0x300u + 0x10u * (pin / 8u);
	uint32_t shift = 4u * (pin % 8u);
	mmio_set(g_gpio, off, mode << shift, 0xfu << shift);
}

static void
gpio_out(uint32_t pin, int level)
{
	uint32_t bank = pin / 32u, bit = 1u << (pin % 32u);
	mmio_wr(g_gpio, (level ? 0x104u : 0x108u) + 0x10u * bank, bit);
	mmio_wr(g_gpio, 0x004u + 0x10u * bank, bit);
}

static uint32_t
volume_scale_q15(void)
{
	uint32_t below = 0, gen = 0;
	bool muted = false;
	if (!hakios_audio_volume(&below, &muted, &gen))
		return 32768u;
	if (muted || below >= 480u)
		return 0u;
	/* -6 dB = 48 eighths of a dB -> halve amplitude */
	uint32_t halvings = below / 48u;
	uint32_t rem = below % 48u;
	/* linear interpolation within 6 dB step: 1.0 -> 0.5 */
	uint32_t q15 = 32768u - (rem * 16384u) / 48u;
	return q15 >> halvings;
}

static inline void
dcache_clean_range(const void *addr, size_t len)
{
	uintptr_t p = (uintptr_t)addr & ~63ULL;
	uintptr_t end = ((uintptr_t)addr + len + 63ULL) & ~63ULL;
	__asm__ volatile("dsb ishst" ::: "memory");
	for (; p < end; p += 64u)
		__asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
	__asm__ volatile("dsb osh" ::: "memory");
}

static inline void
dcache_inval_range(const void *addr, size_t len)
{
	uintptr_t p = (uintptr_t)addr & ~63ULL;
	uintptr_t end = ((uintptr_t)addr + len + 63ULL) & ~63ULL;
	__asm__ volatile("dsb ish" ::: "memory");
	for (; p < end; p += 64u)
		__asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
	__asm__ volatile("dsb ish" ::: "memory");
}

static uint32_t
dma_hw_frame(void)
{
	uint32_t cur = mmio_rd(g_afe, AFE_DL1_CUR);
	uint32_t base = (uint32_t)g_dma_pa;
	if (cur < base || cur >= base + DMA_BYTES)
		return 0;
	return (cur - base) / HAKIOS_AUDIO_FRAME;
}

static void
mtk_audio_pump_locked(void)
{
	if (!g_hw_ready)
		return;

	uint32_t hw = dma_hw_frame();
	uint32_t ahead = (g_dma_wr + DMA_FRAMES - hw) % DMA_FRAMES;
	uint32_t target = (g_sw_head != g_sw_tail) ? DMA_AHEAD_FRAMES : 384u;
	int16_t *dma = (int16_t *)g_dma_va;
	bool wrote_sound = false;

	if (ahead > DMA_AHEAD_FRAMES + 256u) {
		/* Hardware jumped or we are too far ahead: resync. */
		g_dma_wr = (hw + 256u) % DMA_FRAMES;
		ahead = 256u;
	}

	while (ahead < target) {
		uint32_t idx = g_dma_wr % DMA_FRAMES;
		if (g_sw_head != g_sw_tail) {
			uint32_t sidx = g_sw_head % SW_RING_FRAMES;
			dma[2 * idx] = g_sw_ring[2 * sidx];
			dma[2 * idx + 1] = g_sw_ring[2 * sidx + 1];
			g_sw_head++;
			wrote_sound = true;
		} else {
			dma[2 * idx] = 0;
			dma[2 * idx + 1] = 0;
		}
		g_dma_wr = (g_dma_wr + 1u) % DMA_FRAMES;
		ahead++;
	}
	dcache_clean_range((const void *)g_dma_va, DMA_BYTES);

	if (wrote_sound || g_sw_head != g_sw_tail) {
		static bool cur_logged;
		static uint32_t first_cur, ticks;
		uint32_t cur_now = mmio_rd(g_afe, AFE_DL1_CUR);
		if (!cur_logged) {
			if (ticks == 0)
				first_cur = cur_now;
			if (++ticks == 50u) {
				cur_logged = true;
				hakios_keep("mtk_audio: play cur0=0x%x cur50=0x%x dac0=0x%x src2=0x%x\n",
				    first_cur, cur_now, mmio_rd(g_afe, AFE_DAC_CON0),
				    mmio_rd(g_afe, AFE_ADDA_DL_SRC2_CON0));
			}
		}
		g_idle_ticks = 0;
	} else
		g_idle_ticks++;
}

static void
mtk_audio_pump_cb(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t deadline;
	uint32_t q15 = volume_scale_q15();

	lck_mtx_lock(&mtk_audio_lock);
	__atomic_store_n(&g_vol_q15, q15, __ATOMIC_RELAXED);
	mtk_audio_pump_locked();
	if (g_sw_head != g_sw_tail || g_idle_ticks < 40u) {
		clock_interval_to_deadline(5, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(g_pump_call, deadline);
	} else {
		/* Fill whole DMA ring with silence before pausing timer. */
		int16_t *dma = (int16_t *)g_dma_va;
		bzero(dma, DMA_BYTES);
		dcache_clean_range((const void *)g_dma_va, DMA_BYTES);
		g_pump_armed = false;
	}
	lck_mtx_unlock(&mtk_audio_lock);
}

static uint32_t
mtk_audio_sink(const int16_t *frames, uint32_t count)
{
	uint32_t q15 = __atomic_load_n(&g_vol_q15, __ATOMIC_RELAXED);
	uint32_t room, taken;
	uint64_t deadline;

	lck_mtx_lock(&mtk_audio_lock);
	room = SW_RING_FRAMES - (g_sw_tail - g_sw_head);
	taken = count < room ? count : room;
	for (uint32_t i = 0; i < taken; i++, g_sw_tail++) {
		uint32_t idx = g_sw_tail % SW_RING_FRAMES;
		int32_t l = ((int32_t)frames[2 * i] * (int32_t)q15) >> 15;
		int32_t r = ((int32_t)frames[2 * i + 1] * (int32_t)q15) >> 15;
		g_sw_ring[2 * idx] = (int16_t)l;
		g_sw_ring[2 * idx + 1] = (int16_t)r;
	}
	mtk_audio_pump_locked();
	if (!g_pump_armed) {
		g_pump_armed = true;
		clock_interval_to_deadline(5, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(g_pump_call, deadline);
	}
	lck_mtx_unlock(&mtk_audio_lock);
	return taken;
}

static bool
mtk_audio_hw_init(void)
{
	if (kmem_alloc_contig(kernel_map, &g_dma_va, DMA_BYTES, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("mtk_audio: DMA alloc failed\n");
		return false;
	}
	g_dma_pa = kvtophys(g_dma_va);

	if (kmem_alloc_contig(kernel_map, &g_vul_va, DMA_BYTES, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("mtk_audio: VUL DMA alloc failed\n");
		return false;
	}
	g_vul_pa = kvtophys(g_vul_va);

	/* 1. Clocks: infracfg + topckgen */
	mmio_wr(g_infra, IFR3_CG_CLR, 1u << 25);   /* CLK_IFR_AUDIO */
	mmio_wr(g_infra, IFR4_CG_CLR, 1u << 4);    /* CLK_IFR_AUDIO_26M_BCLK */

	mmio_wr(g_topck, CLK_CFG_3_CLR, (3u << 24) | (1u << 31)); /* AUDIO_SEL = clk26m, ungate */
	mmio_wr(g_topck, CLK_CFG_UPDATE, 1u << 15);

	mmio_wr(g_topck, CLK_CFG_4_CLR, (3u << 0) | (1u << 7));
	mmio_wr(g_topck, CLK_CFG_4_SET, 1u << 0);  /* AUD_INTBUS_SEL = syspll1_d4 */
	mmio_wr(g_topck, CLK_CFG_UPDATE, 1u << 16);

	/* 2. AFE top clock gates */
	mmio_set(g_afe, AUDIO_TOP_CON0, 1u << 29, (1u << 2) | (1u << 25) | (1u << 26) | (1u << 29));

	/* 3. GPIOs: MTKAIF MOSI (136..139) + MISO (140..143) mode 1 */
	for (uint32_t p = 136u; p <= 143u; p++)
		gpio_mode(p, 1u);

	/* 4. MT6765 AFE DL1 -> ADDA -> MTKAIF (48 kHz stereo) */
	mmio_wr(g_afe, AFE_ADDA_MTKAIF_CFG0, 0u);
	mmio_wr(g_afe, AFE_ADDA_TOP_CON0, 0u);
	mmio_wr(g_afe, AFE_ADDA_PREDIS_CON0, 0u);
	mmio_wr(g_afe, AFE_ADDA_PREDIS_CON1, 0u);

	/* 48 kHz (8) << 28 | (3 << 24) | (3 << 11) | (1 << 1) | bit 0 (DL_SRC_ON) */
	mmio_wr(g_afe, AFE_ADDA_DL_SRC2_CON0, (8u << 28) | (3u << 24) | (3u << 11) | (1u << 1) | 1u);
	mmio_wr(g_afe, AFE_ADDA_DL_SRC2_CON1, 0xf74f0000u);
	mmio_set(g_afe, AFE_ADDA_DL_SDM_DCCOMP_CON, 0x1du, 0x3fu);
	mmio_set(g_afe, AFE_ADDA_UL_DL_CON0, 1u, 1u);

	/* Interconnect: DL1 (I05/I06) -> ADDA DL (O03/O04) */
	mmio_set(g_afe, AFE_CONN3, 1u << 5, 1u << 5);
	mmio_set(g_afe, AFE_CONN4, 1u << 6, 1u << 6);

	/* DL1 DMA ring (48 kHz = 10, stereo = bit 21 clear) */
	mmio_wr(g_afe, AFE_DL1_BASE_MSB, 0u);
	mmio_wr(g_afe, AFE_DL1_END_MSB, 0u);
	mmio_wr(g_afe, AFE_DL1_BASE, (uint32_t)g_dma_pa);
	mmio_wr(g_afe, AFE_DL1_END, (uint32_t)(g_dma_pa + DMA_BYTES - 1u));
	mmio_set(g_afe, AFE_DAC_CON1, 10u, 0xfu | (1u << 21));
	mmio_set(g_afe, AFE_DAC_CON0, (1u << 1) | (1u << 0), (1u << 1) | (1u << 0));

	/* 5. MT6357 PMIC Codec: TurnOnDacPower(SPEAKERL) + Speaker_Amp_Change(true) */
	pmic_set16(DCXO_CW14, 1u << 13, 1u << 13);              /* XO_AUDIO_EN_M */
	pmic_set16(AUDDEC_ANA_CON6, 0x0280u, 0x0fffu);          /* HP main CMFB switch */
	pmic_set16(AUDDEC_ANA_CON7, 0x0028u, 0xffffu);          /* Release LO CMFB pull down */
	pmic_set16(AUDDEC_ANA_CON11, 0x0000u, 1u << 4);         /* Enable AUDGLB */
	pmic_set16(AUDENC_ANA_CON6, 0x0001u, 0x0001u);          /* CLKSQ 26MHz */
	pmic_set16(AUD_TOP_CKPDN_CON0, 0x0000u, 0x0066u);       /* AUDNCP_CLKDIV & AUD 26M */
	aud_delay_us(250);
	pmic_set16(PMIC_AUDIO_TOP_CON0, 0x0000u, 0x00c4u);
	aud_delay_us(250);
	pmic_set16(AFUNC_AUD_CON2, 0x0006u, 0xffffu);
	pmic_set16(AFUNC_AUD_CON0, 0xcba1u, 0xffffu);
	pmic_set16(AFUNC_AUD_CON2, 0x0003u, 0xffffu);
	pmic_set16(AFUNC_AUD_CON2, 0x000bu, 0xffffu);
	pmic_set16(AFE_UL_DL_CON0, 0x0001u, 0x0001u);
	pmic_set16(AFE_DL_SRC2_CON0_L, 0x0001u, 0xffffu);
	pmic_set16(PMIC_AFE_TOP_CON0, 0x0000u, 0xffffu);

	/* Speaker_Amp_Change(true) -> LOL (Line-Out) */
	pmic_set16(AUDDEC_ANA_CON0, 0x3000u, 0xffffu);
	pmic_set16(AUDDEC_ANA_CON3, 0x0010u, 0xffffu);
	pmic_set16(AUDDEC_ANA_CON4, 0x0010u, 0xffffu);
	pmic_set16(AUDDEC_ANA_CON2, 0x0200u, 0x0200u);
	pmic_set16(ZCD_CON1, (uint16_t)DL_GAIN_N_40DB_REG, 0xffffu);
	pmic_set16(AUDNCP_CLKDIV_CON1, 0x0001u, 0xffffu);
	pmic_set16(AUDNCP_CLKDIV_CON2, 0x002cu, 0xffffu);
	pmic_set16(AUDNCP_CLKDIV_CON0, 0x0001u, 0xffffu);
	pmic_set16(AUDNCP_CLKDIV_CON4, 0x0002u, 0xffffu);
	pmic_set16(AUDNCP_CLKDIV_CON3, 0x0000u, 0xffffu);
	aud_delay_us(250);
	pmic_set16(AUDDEC_ANA_CON12, 0x1055u, 0x1055u);
	pmic_set16(AUDDEC_ANA_CON13, 0x0001u, 0xffffu);
	aud_delay_us(100);
	pmic_set16(ZCD_CON0, 0x0000u, 0x0001u);                 /* Disable AUD_ZCD */
	pmic_set16(AUDDEC_ANA_CON10, 0x0055u, 0xffffu);
	pmic_set16(AUDDEC_ANA_CON9, 0x0092u, 0xffffu);
	pmic_set16(AUDDEC_ANA_CON10, 0x0055u, 0xffffu);
	pmic_set16(AUDDEC_ANA_CON4, 0x0110u, 0xffffu);
	pmic_set16(AUDDEC_ANA_CON4, 0x0112u, 0xffffu);
	pmic_set16(AUDDEC_ANA_CON4, 0x0113u, 0xffffu);
	pmic_set16(ZCD_CON1, (uint16_t)DL_GAIN_0DB_REG, 0x0ffbu);
	pmic_set16(AUDDEC_ANA_CON11, 0x0001u, 0x0001u);
	pmic_set16(AUDDEC_ANA_CON0, 0x3009u, 0xffffu);
	pmic_set16(AUDDEC_ANA_CON6, 0x0201u, 0xffffu);
	pmic_set16(AUDDEC_ANA_CON4, 0x011bu, 0xffffu);          /* Switch LOL MUX to audio DAC */

	/* 6. External mono speaker amplifier (GPIO 153 = 0x99) */
	gpio_mode(SPK_AMP_GPIO, 0u);
	gpio_out(SPK_AMP_GPIO, 0);
	aud_delay_us(1000);
	gpio_out(SPK_AMP_GPIO, 1);
	aud_delay_us(5000);

	g_dma_wr = (dma_hw_frame() + 256u) % DMA_FRAMES;
	g_hw_ready = true;

	hakios_keep("mtk_audio: MT6765 AFE + MT6357 LOL + GPIO%u amp ready (DL1 pa=0x%llx)\n",
	    SPK_AMP_GPIO, (unsigned long long)g_dma_pa);
	return true;
}

static uint32_t
vul_hw_frame(void)
{
	uint32_t cur = mmio_rd(g_afe, AFE_VUL_CUR);
	uint32_t base = (uint32_t)g_vul_pa;
	if (cur < base || cur >= base + DMA_BYTES)
		return 0;
	return (cur - base) / HAKIOS_AUDIO_FRAME;
}

static void
mtk_mic_start_locked(void)
{
	if (!g_hw_ready || g_mic_active)
		return;

	bzero((void *)g_vul_va, DMA_BYTES);
	dcache_inval_range((const void *)g_vul_va, DMA_BYTES);

	/* 1. MT6765 AFE ADDA UL + MTKAIF RX (48 kHz) */
	mmio_wr(g_afe, AFE_AUD_PAD_TOP_CFG, 0x31u);
	mmio_set(g_afe, AFE_ADDA_MTKAIF_RX_CFG0,
	    ((g_mic_ain & 8) ? 1u : 0u) | (((uint32_t)(g_mic_ain >> 8) & 0xfu) << 20),
	    1u | 0x00f00000u);
	mmio_set(g_afe, AFE_ADDA_TOP_CON0, 0u, 1u);
	mmio_wr(g_afe, AFE_ADDA_UL_IIR_CON0, 0u);
	mmio_wr(g_afe, AFE_ADDA_UL_IIR_CON1, 0x3fb8u);
	mmio_wr(g_afe, AFE_ADDA_UL_IIR_CON2, 0x3fb80000u);
	mmio_wr(g_afe, AFE_ADDA_UL_IIR_CON3, 0x3fb80000u);
	mmio_wr(g_afe, AFE_ADDA_UL_IIR_CON4, 0xc048u);
	mmio_wr(g_afe, AFE_ADDA_UL_SRC_CON0, (3u << 17) | (1u << 10) | ((g_mic_ain & 16) ? 3u : 1u));
	mmio_set(g_afe, AFE_ADDA_UL_DL_CON0, 1u, 1u);

	/* 2. Interconnect: ADDA UL (I03/I04) -> VUL (O09/O10), 16-bit */
	mmio_set(g_afe, AFE_CONN9, 1u << 3, 1u << 3);
	mmio_set(g_afe, AFE_CONN10, 1u << 4, 1u << 4);
	mmio_set(g_afe, AFE_CONN_24BIT, 0u, (1u << 9) | (1u << 10));

	/* 3. VUL DMA ring (48 kHz = 10 << 16, stereo) */
	mmio_wr(g_afe, AFE_VUL_BASE_MSB, 0u);
	mmio_wr(g_afe, AFE_VUL_END_MSB, 0u);
	mmio_wr(g_afe, AFE_VUL_BASE, (uint32_t)g_vul_pa);
	mmio_wr(g_afe, AFE_VUL_END, (uint32_t)(g_vul_pa + DMA_BYTES - 1u));
	mmio_set(g_afe, AFE_DAC_CON1, 10u << 16, 0xfu << 16);
	mmio_set(g_afe, AFE_DAC_CON0, (1u << 3) | 1u, (1u << 3) | 1u);

	/* 4. MT6357 PMIC Codec: MICBIAS0 + AIN0 + PGA_L + ADC_L + UL_SRC 48 kHz */
	pmic_set16(PMIC_PAD_AUD_DRV, 0xffffu, 0xffffu);      /* MTKAIF pad driving */
	pmic_set16(PMIC_GPIO_MOSI_MODE, 0x0249u, 0xffffu);   /* AUD_CLK/DAT MOSI */
	pmic_set16(PMIC_GPIO_MISO_MODE, 0x0249u, 0xffffu);   /* AUD_DAT MISO0/1 */
	pmic_set16(PMIC_TOP_CKPDN_CON0, 0x0000u, 0xf000u);   /* Ungate PMIC AUD pads */
	pmic_set16(DCXO_CW14, 1u << 13, 1u << 13);
	pmic_set16(AUDDEC_ANA_CON11, 0x0020u, 0x0030u);     /* AUDGLB + ADC LDO */
	pmic_set16(AUDENC_ANA_CON3, 0x0000u, 0xffffu);
	pmic_set16(AUDDEC_ANA_CON12, 0x0100u, 0x2500u);     /* ADC VCM precharge */
	pmic_set16(AUDDEC_ANA_CON12, 0x2500u, 0x2500u);     /* ADC VCM/bias on */
	pmic_set16(AUDENC_ANA_CON6, 0x0001u, 0x0001u);
	pmic_set16(AUD_TOP_CKPDN_CON0, 0x0000u, 0x0066u);
	pmic_set16(PMIC_ADC_DCC_CON0, 0x2062u, 0xffffu);
	pmic_set16(PMIC_ADC_DCC_CON0, 0x2060u, 0xffffu);
	pmic_set16(PMIC_ADC_DCC_CON0, 0x2061u, 0xffffu);
	pmic_set16(PMIC_ADC_DCC_CON1, 0x0100u, 0xffffu);
	pmic_set16(AUDENC_ANA_CON8, 0x0021u, 0xffffu);       /* MICBIAS0 on */
	pmic_set16(AUDENC_ANA_CON9, 0x0001u, 0x0001u);       /* Precharge on */
	aud_delay_us(1000);
	pmic_set16(AUDENC_ANA_CON7, 0x0005u, 0xffffu);
	uint16_t ain = (g_mic_ain & 3) == 1 ? 0x0081u : ((g_mic_ain & 3) == 2 ? 0x00c1u : 0x0041u);
	pmic_set16(AUDENC_ANA_CON0, 0x0004u, 0xffffu);
	pmic_set16(AUDENC_ANA_CON0, ain, 0xf0ffu);             /* AIN0/1/2 + PGA_L */
	pmic_set16(AUDENC_ANA_CON0, 0x0400u, 0x0700u);         /* PGA_L gain */
	pmic_set16(AUDENC_ANA_CON0, 0x0002u, 0x0002u);         /* ADC_L on */
	pmic_set16(AUDENC_ANA_CON0, 0x5000u, 0xf000u);
	pmic_set16(AUDENC_ANA_CON1, 0x0004u, 0xffffu);
	pmic_set16(AUDENC_ANA_CON1, 0x00c1u, 0xf0ffu);
	pmic_set16(AUDENC_ANA_CON1, 0x0400u, 0x0700u);
	pmic_set16(AUDENC_ANA_CON1, 0x0002u, 0x0002u);         /* ADC_R on */
	pmic_set16(AUDENC_ANA_CON1, 0x5000u, 0xf000u);
	pmic_set16(AUDENC_ANA_CON1, 0x0000u, 0x0004u);
	pmic_set16(AUDENC_ANA_CON0, 0x0000u, 0x0004u);
	pmic_set16(PMIC_AUDIO_TOP_CON0, (g_mic_ain & 4) ? 0x0000u : 0x8000u, 0xdfbfu);
	pmic_set16(PMIC_AFE_TOP_CON0, 0x0000u, 0xffffu);
	pmic_set16(AFE_UL_DL_CON0, 0x0001u, 0x0001u);
	pmic_set16(PMIC_MTKAIF_CFG0, 0x0000u, 0xffffu);
	pmic_set16(PMIC_MTKAIF_TX_CFG, 0x3131u, 0xffffu);
	pmic_set16(AUDENC_ANA_CON9, 0x0000u, 0x1001u);       /* Precharge off */
	pmic_set16(AUDENC_ANA_CON3, 0x0000u, 0xffffu);
	pmic_set16(AFE_UL_SRC_CON0_H, 0x0080u, 0xffffu);     /* 48 kHz */
	pmic_set16(AFE_UL_SRC_CON0_L, 0x0003u, 0xffffu);     /* UL_SRC_ON */

	g_vul_rd = vul_hw_frame();
	g_mic_active = true;
	g_mic_mon0 = (int)mmio_rd(g_afe, AFE_ADDA_UL_SRC_MON0);
	g_mic_mon1 = (int)mmio_rd(g_afe, AFE_ADDA_UL_SRC_MON1);
	g_mic_kaif = (int)mmio_rd(g_afe, AFE_ADDA_MTKAIF_MON0);
	{
		uint16_t p0 = 0, p1 = 0, a0 = 0, a8 = 0, t0 = 0, t1 = 0, m0 = 0, m1 = 0;
		(void)pmic_read16(PMIC_AUDIO_TOP_CON0, &p0);
		(void)pmic_read16(AFE_UL_SRC_CON0_L, &p1);
		(void)pmic_read16(AUDENC_ANA_CON0, &a0);
		(void)pmic_read16(AUDENC_ANA_CON8, &a8);
		(void)pmic_read16(PMIC_MTKAIF_TX_CFG, &t0);
		(void)pmic_read16(PMIC_MTKAIF_CFG0, &t1);
		(void)pmic_read16(PMIC_GPIO_MISO_MODE, &m0);
		(void)pmic_read16(PMIC_GPIO_MOSI_MODE, &m1);
		g_mic_pmic = (int)((uint32_t)p0 | ((uint32_t)p1 << 16));
		g_mic_ana = (int)((uint32_t)a0 | ((uint32_t)a8 << 16));
		g_mic_tx = (int)((uint32_t)t0 | ((uint32_t)t1 << 16));
		g_mic_pad = (int)((uint32_t)m0 | ((uint32_t)m1 << 16));
	}
	hakios_keep("mtk_audio: mic started (VUL pa=0x%llx cur=0x%x dac0=0x%x ul_src=0x%x)\n",
	    (unsigned long long)g_vul_pa, mmio_rd(g_afe, AFE_VUL_CUR),
	    mmio_rd(g_afe, AFE_DAC_CON0), mmio_rd(g_afe, AFE_ADDA_UL_SRC_CON0));
}

static void
mtk_mic_stop_locked(void)
{
	if (!g_mic_active)
		return;
	g_mic_active = false;

	mmio_set(g_afe, AFE_DAC_CON0, 0u, 1u << 3);          /* VUL_ON = 0 */
	mmio_set(g_afe, AFE_ADDA_UL_SRC_CON0, 0u, 1u);       /* UL_SRC_ON = 0 */
	mmio_set(g_afe, AFE_CONN9, 0u, 1u << 3);
	mmio_set(g_afe, AFE_CONN10, 0u, 1u << 4);

	pmic_set16(AFE_UL_SRC_CON0_L, 0x0000u, 0x0003u);
	pmic_set16(AUDENC_ANA_CON0, 0x0000u, 0xffffu);
	pmic_set16(AUDENC_ANA_CON1, 0x0000u, 0xffffu);
	pmic_set16(AUDENC_ANA_CON8, 0x0000u, 0xffffu);
	pmic_set16(AUDDEC_ANA_CON12, 0x0000u, 0x2500u);
	pmic_set16(AUDDEC_ANA_CON11, 0x0000u, 0x0020u);
}

static int
mic_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	lck_mtx_lock(&mtk_audio_lock);
	mtk_mic_start_locked();
	lck_mtx_unlock(&mtk_audio_lock);
	return g_mic_active ? 0 : ENXIO;
}

static int
mic_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	lck_mtx_lock(&mtk_audio_lock);
	mtk_mic_stop_locked();
	lck_mtx_unlock(&mtk_audio_lock);
	return 0;
}

static int
mic_read(__unused dev_t dev, struct uio *uio, int ioflag)
{
	int16_t mono[256];
	int error = 0;
	bool moved = false;

	while (uio_resid(uio) >= (user_ssize_t)sizeof(int16_t)) {
		uint32_t hw, avail, n;
		int16_t *dma;

		lck_mtx_lock(&mtk_audio_lock);
		if (!g_mic_active) {
			lck_mtx_unlock(&mtk_audio_lock);
			return EIO;
		}
		hw = vul_hw_frame();
		avail = (hw + DMA_FRAMES - g_vul_rd) % DMA_FRAMES;
		if (avail == 0u) {
			lck_mtx_unlock(&mtk_audio_lock);
			if (moved || (ioflag & IO_NDELAY))
				return moved ? 0 : EAGAIN;
			aud_delay_us(2000);
			continue;
		}
		if (avail > DMA_FRAMES - 256u) {
			/* Ring wrapped past reader; resync close to hw pointer. */
			g_vul_rd = (hw + DMA_FRAMES - 256u) % DMA_FRAMES;
			avail = 256u;
		}
		n = (uint32_t)(uio_resid(uio) / (user_ssize_t)sizeof(int16_t));
		if (n > avail)
			n = avail;
		if (n > 256u)
			n = 256u;

		dcache_inval_range((const void *)g_vul_va, DMA_BYTES);
		dma = (int16_t *)g_vul_va;
		for (uint32_t i = 0; i < n; i++) {
			uint32_t idx = (g_vul_rd + i) % DMA_FRAMES;
			mono[i] = dma[2u * idx]; /* Left channel (AIN0) */
		}
		g_vul_rd = (g_vul_rd + n) % DMA_FRAMES;
		g_mic_mon0 = (int)mmio_rd(g_afe, AFE_ADDA_UL_SRC_MON0);
		g_mic_mon1 = (int)mmio_rd(g_afe, AFE_ADDA_UL_SRC_MON1);
		g_mic_kaif = (int)mmio_rd(g_afe, AFE_ADDA_MTKAIF_MON0);
		lck_mtx_unlock(&mtk_audio_lock);

		error = uiomove((caddr_t)mono, (int)(n * sizeof(int16_t)), uio);
		if (error)
			break;
		moved = true;
	}
	return moved ? 0 : error;
}

static const struct cdevsw mic_cdevsw = {
	.d_open = mic_open, .d_close = mic_close, .d_read = mic_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

void
mtk_audio_init(void)
{
	int en = 0;
	if (!PE_parse_boot_argn("mtk_audio", &en, sizeof(en)) || en == 0)
		return;

	g_topck = ml_io_map(TOPCK_PA, MMIO_SIZE);
	g_infra = ml_io_map(INFRA_PA, MMIO_SIZE);
	g_gpio = ml_io_map(GPIO_PA, MMIO_SIZE);
	g_pwrap = ml_io_map(PWRAP_PA, MMIO_SIZE);
	g_afe = ml_io_map(AFE_PA, MMIO_SIZE);
	if (!g_topck || !g_infra || !g_gpio || !g_pwrap || !g_afe) {
		printf("mtk_audio: ml_io_map failed\n");
		return;
	}

	g_pump_call = thread_call_allocate(mtk_audio_pump_cb, NULL);
	if (!g_pump_call)
		return;

	if (mtk_audio_hw_init()) {
		hakios_audio_set_sink("MT6765 AFE + MT6357 speaker", mtk_audio_sink);
		int major = cdevsw_add(-1, &mic_cdevsw);
		if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR,
		    UID_ROOT, GID_WHEEL, 0666, "hakios-mic") == NULL) {
			printf("mtk_audio: cannot create /dev/hakios-mic\n");
		}
	}
}

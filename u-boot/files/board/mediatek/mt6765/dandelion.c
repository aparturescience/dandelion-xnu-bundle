// SPDX-License-Identifier: GPL-2.0
/*
 * Board support for Xiaomi Redmi 9A (dandelion, MT6762G/MT6765)
 */

#include <init.h>
#include <dm.h>
#include <env.h>
#include <mmc.h>
#include <asm/io.h>
#include <linux/delay.h>

/* MT6765 clock controller bases */
#define TOPCKGEN_BASE		0x10000000UL
#define CLK_CFG_UPDATE		0x004UL
#define CLK_CFG_3_CLR		0x078UL

#define INFRACFG_BASE		0x10001000UL
#define IFR3_CG_CLR		0x08cUL
#define IFR5_CG_CLR		0x0c4UL

/* MT6765 GPIO/PIO base */
#define PIO_BASE		0x10005000UL
#define PIO_MODE_BASE		0x300UL

/* MT6765 PWRAP base */
#define PWRAP_BASE		0x1000d000UL
#define PWRAP_WACS2_CMD		0xc20UL
#define PWRAP_WACS2_RDATA	0xc24UL
#define PWRAP_WACS2_VLDCLR	0xc28UL

/* MT6357 PMIC LDO registers for microSD (VMCH + VMC) */
#define MT6357_LDO_VMC_CON0	0x1ab0
#define MT6357_LDO_VMCH_CON0	0x1ac4
#define MT6357_VMCH_ANA_CON0	0x1c38
#define MT6357_VMC_ANA_CON0	0x1c3c

static int pwrap_wait_fsm(u32 expected)
{
	int timeout = 1000;

	while (timeout--) {
		u32 val = readl((void *)(PWRAP_BASE + PWRAP_WACS2_RDATA));
		if (((val >> 16) & 0x7) == expected)
			return 0;
		udelay(5);
	}
	return -ETIMEDOUT;
}

static int mt6357_read16(u32 adr, u32 *rdata)
{
	if (pwrap_wait_fsm(0x0)) {
		writel(1, (void *)(PWRAP_BASE + PWRAP_WACS2_VLDCLR));
		if (pwrap_wait_fsm(0x0))
			return -ETIMEDOUT;
	}
	writel((adr >> 1) << 16, (void *)(PWRAP_BASE + PWRAP_WACS2_CMD));
	if (pwrap_wait_fsm(0x6))
		return -ETIMEDOUT;
	*rdata = readl((void *)(PWRAP_BASE + PWRAP_WACS2_RDATA)) & 0xffff;
	writel(1, (void *)(PWRAP_BASE + PWRAP_WACS2_VLDCLR));
	return 0;
}

static int mt6357_write16(u32 adr, u32 wdata)
{
	if (pwrap_wait_fsm(0x0)) {
		writel(1, (void *)(PWRAP_BASE + PWRAP_WACS2_VLDCLR));
		if (pwrap_wait_fsm(0x0))
			return -ETIMEDOUT;
	}
	writel((1U << 31) | ((adr >> 1) << 16) | (wdata & 0xffff),
	       (void *)(PWRAP_BASE + PWRAP_WACS2_CMD));
	return 0;
}

static void mt6765_gpio_set_mode(u32 pin, u32 mode)
{
	u32 reg = PIO_MODE_BASE + (pin / 8) * 0x10;
	u32 shift = (pin % 8) * 4;
	u32 val = readl((void *)(PIO_BASE + reg));

	val &= ~(0xfU << shift);
	val |= (mode & 0xfU) << shift;
	writel(val, (void *)(PIO_BASE + reg));
}

static void mt6765_msdc_prepare(void)
{
	u32 val;
	int pin;

	/*
	 * Unmask MSDC0 & MSDC1 clocks in TOPCKGEN (CLK_CFG_3):
	 *   bit 7  = msdc50_0_hclk PDN
	 *   bit 15 = msdc50_0 PDN
	 *   bit 23 = msdc30_1 PDN
	 */
	writel(BIT(7) | BIT(15) | BIT(23), (void *)(TOPCKGEN_BASE + CLK_CFG_3_CLR));
	writel(BIT(12) | BIT(13) | BIT(14), (void *)(TOPCKGEN_BASE + CLK_CFG_UPDATE));

	/*
	 * Unmask MSDC0 & MSDC1 clock gates in INFRACFG:
	 *   IFR3: bit 2 = IFR_MSDC0, bit 4 = IFR_MSDC1
	 *   IFR5: bit 0 = MSDC0_SELF, bit 1 = MSDC1_SELF,
	 *         bit 7 = AP_MSDC0, bit 9 = MSDC0_SRC, bit 10 = MSDC1_SRC
	 */
	writel(BIT(2) | BIT(4), (void *)(INFRACFG_BASE + IFR3_CG_CLR));
	writel(BIT(0) | BIT(1) | BIT(7) | BIT(9) | BIT(10),
	       (void *)(INFRACFG_BASE + IFR5_CG_CLR));

	/*
	 * Pinmux GPIOs 29..34 to mode 1 (MSDC1_CLK, CMD, DAT3, DAT0, DAT2, DAT1)
	 * so microSD works even if MediaTek LK did not initialize MSDC1.
	 */
	for (pin = 29; pin <= 34; pin++)
		mt6765_gpio_set_mode(pin, 1);

	/*
	 * Power on microSD rails on MT6357 PMIC:
	 *   VMCH = 3.0V (index 3 in bits [10:8] of MT6357_VMCH_ANA_CON0)
	 *   VMC  = 3.0V (index 11 in bits [11:8] of MT6357_VMC_ANA_CON0)
	 */
	if (!mt6357_read16(MT6357_VMCH_ANA_CON0, &val)) {
		val = (val & ~0x0700U) | (3U << 8);
		mt6357_write16(MT6357_VMCH_ANA_CON0, val);
	}
	if (!mt6357_read16(MT6357_LDO_VMCH_CON0, &val))
		mt6357_write16(MT6357_LDO_VMCH_CON0, val | BIT(0));

	if (!mt6357_read16(MT6357_VMC_ANA_CON0, &val)) {
		val = (val & ~0x0f00U) | (11U << 8);
		mt6357_write16(MT6357_VMC_ANA_CON0, val);
	}
	if (!mt6357_read16(MT6357_LDO_VMC_CON0, &val))
		mt6357_write16(MT6357_LDO_VMC_CON0, val | BIT(0));

	mdelay(10);
}

int board_init(void)
{
	mt6765_msdc_prepare();
	return 0;
}

int board_late_init(void)
{
	u32 top = 0xffff;
	int wait = 0;

	/* Wait briefly if Power key is still held from turning the phone on */
	while (wait++ < 40 && !mt6357_read16(0x24, &top) && !(top & 0x2))
		mdelay(50);

	printf("\n");
	printf("============================================\n");
	printf("  Xiaomi Redmi 9A (dandelion) U-Boot + UEFI \n");
	printf("  [Vol+] Up   [Vol-] Down   [Power] Select  \n");
	printf("============================================\n");
	return 0;
}

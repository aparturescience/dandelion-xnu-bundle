// SPDX-License-Identifier: GPL-2.0+
/*
 * Hardware button driver for MediaTek MT6765 + MT6357 PMIC
 * (Xiaomi Redmi 9A / dandelion)
 *
 * Supports:
 *   - MediaTek Keypad controller KP_MEM1 (0x10010004):
 *       bit 0 (0x1) = Volume Up, bit 1 (0x2) = Volume Down (active-low)
 *   - MT6357 PMIC TOPSTATUS (0x24 via PWRAP):
 *       bit 1 (0x2) = Power (active-low)
 *   - SoC GPIO input pins (optional fallback via PIO DI register)
 */

#include <button.h>
#include <dm.h>
#include <dm/lists.h>
#include <log.h>
#include <asm/io.h>
#include <linux/delay.h>

#define MT6765_PIO_BASE		0x10005000UL
#define MT6765_PIO_DI_BASE	0x200UL

#define MT6765_KPD_BASE		0x10010000UL
#define MT6765_KPD_MEM1		0x0004UL

#define MT6765_PWRAP_BASE	0x1000d000UL
#define PWRAP_WACS2_CMD		0xc20UL
#define PWRAP_WACS2_RDATA	0xc24UL
#define PWRAP_WACS2_VLDCLR	0xc28UL
#define PWRAP_FSM_MASK		0x7
#define PWRAP_FSM_SHIFT		16
#define PWRAP_FSM_IDLE		0x0
#define PWRAP_FSM_WFVLDCLR	0x6

#define MT6357_TOPSTATUS	0x24

enum mt6765_btn_type {
	MT6765_BTN_GPIO = 0,
	MT6765_BTN_KEYPAD,
	MT6765_BTN_PMIC_TOPSTATUS,
};

struct button_mt6765_priv {
	enum mt6765_btn_type type;
	u32 gpio_num;
	u32 mask;
	u32 linux_code;
	bool active_low;
};

static int pwrap_wait_fsm(u32 expected)
{
	int timeout = 1000;

	while (timeout--) {
		u32 val = readl((void *)(MT6765_PWRAP_BASE + PWRAP_WACS2_RDATA));
		if (((val >> PWRAP_FSM_SHIFT) & PWRAP_FSM_MASK) == expected)
			return 0;
		udelay(5);
	}
	return -ETIMEDOUT;
}

static int pwrap_read16(u32 adr, u32 *rdata)
{
	u32 val;

	if (pwrap_wait_fsm(PWRAP_FSM_IDLE)) {
		writel(1, (void *)(MT6765_PWRAP_BASE + PWRAP_WACS2_VLDCLR));
		if (pwrap_wait_fsm(PWRAP_FSM_IDLE))
			return -ETIMEDOUT;
	}

	writel((adr >> 1) << 16, (void *)(MT6765_PWRAP_BASE + PWRAP_WACS2_CMD));

	if (pwrap_wait_fsm(PWRAP_FSM_WFVLDCLR))
		return -ETIMEDOUT;

	val = readl((void *)(MT6765_PWRAP_BASE + PWRAP_WACS2_RDATA));
	*rdata = val & 0xffff;
	writel(1, (void *)(MT6765_PWRAP_BASE + PWRAP_WACS2_VLDCLR));

	return 0;
}

static enum button_state_t button_mt6765_get_state(struct udevice *dev)
{
	struct button_mt6765_priv *priv = dev_get_priv(dev);
	bool level;

	if (!priv)
		return -ENODATA;

	if (priv->type == MT6765_BTN_KEYPAD) {
		u32 val = readl((void *)(MT6765_KPD_BASE + MT6765_KPD_MEM1));

		level = !!(val & priv->mask);
	} else if (priv->type == MT6765_BTN_PMIC_TOPSTATUS) {
		u32 rdata = 0xffff;

		if (pwrap_read16(MT6357_TOPSTATUS, &rdata))
			return BUTTON_OFF;
		level = !!(rdata & priv->mask);
	} else {
		u32 bank = priv->gpio_num / 32;
		u32 bit = priv->gpio_num % 32;
		u32 val = readl((void *)(MT6765_PIO_BASE + MT6765_PIO_DI_BASE + bank * 0x10));

		level = !!(val & BIT(bit));
	}

	if (priv->active_low)
		return level ? BUTTON_OFF : BUTTON_ON;
	return level ? BUTTON_ON : BUTTON_OFF;
}

static int button_mt6765_get_code(struct udevice *dev)
{
	struct button_mt6765_priv *priv = dev_get_priv(dev);

	if (!priv || !priv->linux_code)
		return -ENODATA;

	return priv->linux_code;
}

static int button_mt6765_probe(struct udevice *dev)
{
	struct button_uc_plat *uc_plat = dev_get_uclass_plat(dev);
	struct button_mt6765_priv *priv = dev_get_priv(dev);
	const char *src;

	/* Ignore top-level container node */
	if (!uc_plat->label)
		return 0;

	src = dev_read_string(dev, "button-source");
	if (src && !strcmp(src, "keypad")) {
		priv->type = MT6765_BTN_KEYPAD;
		if (dev_read_u32(dev, "kpd-mask", &priv->mask))
			return -EINVAL;
	} else if (src && !strcmp(src, "pmic-topstatus")) {
		priv->type = MT6765_BTN_PMIC_TOPSTATUS;
		if (dev_read_u32(dev, "pmic-mask", &priv->mask))
			return -EINVAL;
	} else {
		priv->type = MT6765_BTN_GPIO;
		if (dev_read_u32(dev, "gpio-num", &priv->gpio_num))
			return -EINVAL;
	}

	priv->active_low = !dev_read_bool(dev, "active-high");

	return dev_read_u32(dev, "linux,code", &priv->linux_code);
}

static int button_mt6765_bind(struct udevice *parent)
{
	struct udevice *dev;
	ofnode node;
	int ret;

	dev_for_each_subnode(node, parent) {
		struct button_uc_plat *uc_plat;
		const char *label;

		label = ofnode_read_string(node, "label");
		if (!label)
			continue;

		ret = device_bind_driver_to_node(parent, "button_mt6765",
						 ofnode_get_name(node),
						 node, &dev);
		if (ret)
			return ret;

		uc_plat = dev_get_uclass_plat(dev);
		uc_plat->label = label;
	}

	return 0;
}

static const struct button_ops button_mt6765_ops = {
	.get_state	= button_mt6765_get_state,
	.get_code	= button_mt6765_get_code,
};

static const struct udevice_id button_mt6765_ids[] = {
	{ .compatible = "mediatek,mt6765-buttons" },
	{ }
};

U_BOOT_DRIVER(button_mt6765) = {
	.name		= "button_mt6765",
	.id		= UCLASS_BUTTON,
	.of_match	= button_mt6765_ids,
	.ops		= &button_mt6765_ops,
	.priv_auto	= sizeof(struct button_mt6765_priv),
	.bind		= button_mt6765_bind,
	.probe		= button_mt6765_probe,
};

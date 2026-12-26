/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/linkage.h>

/*
 * Safely disable MediaTek TOPRGU watchdog (0x10007000) via read-modify-write
 * right at U-Boot entry so bootmenu / UEFI never get interrupted by WDT.
 */
ENTRY(save_boot_params)
	ldr	x9, =0x10007000
	ldr	w10, [x9]
	bic	w10, w10, #1
	mov	w11, #0x22000000
	orr	w10, w10, w11
	str	w10, [x9]
	dsb	sy
	b	save_boot_params_ret
ENDPROC(save_boot_params)

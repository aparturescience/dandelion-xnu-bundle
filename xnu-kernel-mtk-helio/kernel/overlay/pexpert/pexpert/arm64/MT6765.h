/*
 * MediaTek Helio G25 / MT6762G board configuration for Redmi 9A dandelion.
 * GIC and UART addresses are from the dandelion handoff/device-tree references.
 */
#ifndef _PEXPERT_ARM_MT6765_H
#define _PEXPERT_ARM_MT6765_H

#define NO_MONITOR 1
#define NO_ECORE 1
#define MT6765 1
#define ARM_ARCH_TIMER 1
#define GENERIC_GIC_V3_IRQ 1
#define GENERIC_PSCI_SMP 1

/* Cortex-A53 implements ARMv8.0-A: PAN and ARMv8.1+ extensions are absent. */
#define __ARM_PAN_AVAILABLE__ 0
#define __ARM_ARCH__              8
#define __ARM_VMSA__              8
#define __ARM_VFP__               4
#define __ARM_COHERENT_CACHE__    1
#define __ARM_DEBUG__             7
/* Do not define __ARM64_PMAP_SUBPAGE_L1__ (matches Redmi 9C ANGELICA.h). */

#define MT6765_GICD_PADDR         0x0C000000ULL
#define MT6765_GICR_PADDR         0x0C100000ULL
#define MT6765_UART0_PADDR        0x11002000ULL
#define MT6765_DRAM_PADDR         0x40000000ULL
#define MT6765_DRAM_SIZE          0x80000000ULL

#endif /* _PEXPERT_ARM_MT6765_H */

/*
 * MT6765 MSDC0/eMMC driver and shared MSDC command engine.
 *
 * Hardware reference: Redmi 9C/MT6765 vendor kernel
 *   drivers/mmc/host/mediatek/ComboA/sd.c
 *   drivers/mmc/host/mediatek/ComboA/msdc_reg.h
 *   drivers/mmc/host/mediatek/ComboA/mt6765/msdc_cust.c
 *
 * This is a polling-only, PIO-only shim driver. It intentionally starts in
 * 1-bit legacy mode (400 kHz for identification, then 25 MHz) and issues
 * single-sector CMD17/CMD24 transactions. It does not use DMA or interrupts.
 *
 * eMMC VEMC is left alone: the MT6357 device-tree description marks it
 * regulator-always-on. SD socket power is handled separately in this file
 * through the already-initialized PWRAP WACS2 interface.
 */

#include "emm.h"
#include "watchdog.h"

#include <stdbool.h>
#include <stddef.h>

/* ------------------------------------------------------------------------- */
/* MT6765 / MT6357 addresses                                                  */
/* ------------------------------------------------------------------------- */

#define MSDC0_BASE             0x11230000UL
#define MSDC1_BASE             0x11240000UL
#define INFRA_AO_BASE          0x10001000UL
#define GPIO_BASE              0x10005000UL

/* MSDC register offsets (MediaTek ComboA driver). */
#define MSDC_CFG               0x000
#define MSDC_IOCON             0x004
#define MSDC_PS                0x008
#define MSDC_INT               0x00c
#define MSDC_INTEN             0x010
#define MSDC_FIFOCS            0x014
#define MSDC_TXDATA            0x018
#define MSDC_RXDATA            0x01c
#define SDC_CFG                0x030
#define SDC_CMD                0x034
#define SDC_ARG                0x038
#define SDC_STS                0x03c
#define SDC_RESP0              0x040
#define SDC_RESP1              0x044
#define SDC_RESP2              0x048
#define SDC_RESP3              0x04c
#define SDC_BLK_NUM            0x050
#define MSDC_PATCH_BIT0        0x0b0

/* MSDC_CFG */
#define MSDC_CFG_MODE          (1u << 0)
#define MSDC_CFG_CKPDN         (1u << 1)
#define MSDC_CFG_RST           (1u << 2)
#define MSDC_CFG_PIO           (1u << 3)
#define MSDC_CFG_CKSTB         (1u << 7)
#define MSDC_CFG_CKDIV_MASK    (0xfffu << 8)
#define MSDC_CFG_CKMOD_MASK    (3u << 20)

/* MSDC_PS */
#define MSDC_PS_CDSTS          (1u << 1)
#define MSDC_PS_DAT0           (1u << 16)

/* MSDC_INT (write-one-to-clear). */
#define MSDC_INT_CMDRDY        (1u << 8)
#define MSDC_INT_CMDTMO        (1u << 9)
#define MSDC_INT_RSPCRCERR     (1u << 10)
#define MSDC_INT_XFER_COMPL    (1u << 12)
#define MSDC_INT_DATTMO        (1u << 14)
#define MSDC_INT_DATCRCERR     (1u << 15)
#define MSDC_INT_CMD_FLAGS     (MSDC_INT_CMDRDY | MSDC_INT_CMDTMO | MSDC_INT_RSPCRCERR)
#define MSDC_INT_DATA_FLAGS    (MSDC_INT_XFER_COMPL | MSDC_INT_DATTMO | MSDC_INT_DATCRCERR)

/* MSDC_FIFOCS */
#define MSDC_FIFOCS_RXCNT_MASK 0xffu
#define MSDC_FIFOCS_TXCNT_MASK (0xffu << 16)
#define MSDC_FIFOCS_CLR        (1u << 31)
#define MSDC_FIFO_SIZE         128u

/* SDC_CFG */
#define SDC_CFG_BUSWIDTH_MASK  (3u << 16)
#define SDC_CFG_BUSWIDTH_1     (0u << 16)
#define SDC_CFG_BUSWIDTH_4     (1u << 16)
#define SDC_CFG_BUSWIDTH_8     (2u << 16)
#define SDC_CFG_SDIO           (1u << 19)
#define SDC_CFG_DTOC_MASK      (0xffu << 24)

/* SDC_STS */
#define SDC_STS_SDCBUSY        (1u << 0)
#define SDC_STS_CMDBUSY        (1u << 1)

/* SDC_CMD fields. The response type values match the vendor msdc_rsp[]. */
#define SDC_CMD_OPCODE_MASK    0x3fu
#define SDC_CMD_RSP_NONE       (0u << 7)
#define SDC_CMD_RSP_R1         (1u << 7)
#define SDC_CMD_RSP_R2         (2u << 7)
#define SDC_CMD_RSP_R3         (3u << 7)
#define SDC_CMD_RSP_R1B        (7u << 7)
#define SDC_CMD_DTYP_SINGLE    (1u << 11)
#define SDC_CMD_RW_WRITE       (1u << 13)
#define SDC_CMD_BLKLEN_SHIFT   16

/* PWRAP WACS2 and MT6357 LDO registers (16-bit PMIC register addresses). */
#define PWRAP_BASE             0x1000d000UL
#define PWRAP_WACS2_CMD        0xc20
#define PWRAP_WACS2_RDATA      0xc24
#define PWRAP_WACS2_VLDCLR     0xc28
#define PWRAP_FSM_MASK         7u
#define PWRAP_FSM_SHIFT        16
#define PWRAP_FSM_IDLE         0u
#define PWRAP_FSM_WFVLDCLR     6u

#define MT6357_LDO_VMC_CON0    0x1ab0
#define MT6357_LDO_VMCH_CON0   0x1ac4
#define MT6357_VMC_ANA_CON0    0x1c3c
#define MT6357_VMCH_ANA_CON0   0x1c38
#define MT6357_LDO_ENABLE      (1u << 0)
#define MT6357_VMC_VSEL_MASK   (0xfu << 8)
#define MT6357_VMCH_VSEL_MASK  (0x7u << 8)
#define MT6357_VSEL_3000MV_VMC 11u
#define MT6357_VSEL_3000MV_VMCH 3u

/* eMMC/SD command response and data direction values. */
#define MSDC_RSP_NONE          0u
#define MSDC_RSP_R1            1u
#define MSDC_RSP_R2            2u
#define MSDC_RSP_R3            3u
#define MSDC_RSP_R1B           8u
#define MSDC_DATA_NONE         0u
#define MSDC_DATA_READ         1u
#define MSDC_DATA_WRITE        2u

#define MMC_CMD_GO_IDLE        0u
#define MMC_CMD_SEND_OP_COND   1u
#define MMC_CMD_ALL_SEND_CID   2u
#define MMC_CMD_SET_RCA        3u
#define MMC_CMD_SWITCH         6u
#define MMC_CMD_SELECT_CARD    7u
#define MMC_CMD_SEND_EXT_CSD   8u
#define MMC_CMD_SEND_CSD       9u
#define MMC_CMD_SEND_STATUS    13u
#define MMC_CMD_SET_BLOCKLEN   16u
#define MMC_CMD_READ_SINGLE    17u
#define MMC_CMD_WRITE_SINGLE   24u

#define SD_CMD_SEND_IF_COND    8u
#define SD_CMD_APP             55u
#define SD_ACMD_SEND_OP_COND   41u
#define SD_ACMD_SET_BUS_WIDTH  6u

#define MMC_OCR_BUSY           (1u << 31)
#define MMC_OCR_SECTOR_MODE    (1u << 30)
#define MMC_OCR_VOLTAGE        0x00ff8000u
#define MMC_R1_READY_FOR_DATA  (1u << 8)
#define MMC_R1_STATE_SHIFT     9
#define MMC_R1_STATE_MASK      0xfu
#define MMC_STATE_TRAN         4u

#define MSDC_INIT_CLOCK_HZ     400000u
#define MSDC_TRANSFER_CLOCK_HZ 25000000u
#define MSDC_COMMAND_TIMEOUT_US 1000000u
#define MSDC_DATA_TIMEOUT_US   3000000u
#define MSDC_BUSY_TIMEOUT_US   3000000u

struct msdc_host {
    uintptr_t base;
    uint32_t hclk;
    uint32_t id;
    uint32_t rca;
    bool initialized;
    bool card_ready;
    bool high_capacity;
    bool is_sd;
    struct mmc_info info;
};

static struct msdc_host g_emmc = {
    .base = MSDC0_BASE,
    .hclk = 400000000u, /* vendor dtsi: MSDC0 source is 400 MHz */
    .id = 0,
    .is_sd = false,
};

static struct msdc_host g_sd = {
    .base = MSDC1_BASE,
    .hclk = 200000000u, /* vendor dtsi: MSDC1 source is 200 MHz */
    .id = 1,
    .is_sd = true,
};

/* ------------------------------------------------------------------------- */
/* Bare-metal timing and MMIO helpers                                         */
/* ------------------------------------------------------------------------- */

static inline uint32_t mmio_read32(uintptr_t address)
{
    uint32_t value = *(volatile uint32_t *)address;
    __asm__ volatile("dsb sy" ::: "memory");
    return value;
}

static inline void mmio_write32(uintptr_t address, uint32_t value)
{
    *(volatile uint32_t *)address = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline uint32_t msdc_read(struct msdc_host *host, uint32_t offset)
{
    return mmio_read32(host->base + offset);
}

static inline void msdc_write(struct msdc_host *host, uint32_t offset, uint32_t value)
{
    mmio_write32(host->base + offset, value);
}

static inline void msdc_set_bits(struct msdc_host *host, uint32_t offset, uint32_t bits)
{
    msdc_write(host, offset, msdc_read(host, offset) | bits);
}

static uint64_t ticks_from_us(uint64_t usec)
{
    uint64_t frequency = watchdog_read_frequency();
    if (frequency == 0)
        return 0;
    return (frequency * usec) / 1000000ull;
}

static void msdc_delay_us(uint32_t usec)
{
    uint64_t ticks = ticks_from_us(usec);
    if (ticks != 0) {
        uint64_t start = watchdog_read_counter();
        while ((watchdog_read_counter() - start) < ticks)
            watchdog_service();
    } else {
        volatile uint32_t loops = usec * 32u;
        while (loops--)
            __asm__ volatile("yield");
    }
}

static int msdc_wait_reg(struct msdc_host *host, uint32_t offset,
                         uint32_t mask, uint32_t wanted,
                         uint32_t timeout_us)
{
    uint64_t ticks = ticks_from_us(timeout_us);
    uint64_t start = watchdog_read_counter();
    uint32_t fallback = timeout_us * 64u;

    for (;;) {
        if ((msdc_read(host, offset) & mask) == wanted)
            return MMC_OK;

        watchdog_service();
        if (ticks != 0) {
            if ((watchdog_read_counter() - start) >= ticks)
                return MMC_ERR_TIMEOUT;
        } else if (fallback-- == 0) {
            return MMC_ERR_TIMEOUT;
        }
    }
}

static int mmc_wait_pmic_state(uint32_t wanted, uint32_t timeout_us)
{
    uint64_t ticks = ticks_from_us(timeout_us);
    uint64_t start = watchdog_read_counter();
    uint32_t fallback = timeout_us * 64u;

    for (;;) {
        uint32_t value = mmio_read32(PWRAP_BASE + PWRAP_WACS2_RDATA);
        uint32_t state = (value >> PWRAP_FSM_SHIFT) & PWRAP_FSM_MASK;
        if (state == wanted)
            return MMC_OK;
        watchdog_service();
        if (ticks != 0) {
            if ((watchdog_read_counter() - start) >= ticks)
                return MMC_ERR_TIMEOUT;
        } else if (fallback-- == 0) {
            return MMC_ERR_TIMEOUT;
        }
    }
}

static int pmic_read(uint16_t address, uint16_t *value)
{
    uint32_t data;
    if (value == NULL)
        return MMC_ERR_INVALID;

    if (mmc_wait_pmic_state(PWRAP_FSM_IDLE, 100000u) != MMC_OK)
        return MMC_ERR_POWER;

    mmio_write32(PWRAP_BASE + PWRAP_WACS2_CMD,
                 ((uint32_t)(address >> 1) << 16));

    if (mmc_wait_pmic_state(PWRAP_FSM_WFVLDCLR, 100000u) != MMC_OK)
        return MMC_ERR_POWER;

    data = mmio_read32(PWRAP_BASE + PWRAP_WACS2_RDATA);
    *value = (uint16_t)(data & 0xffffu);
    mmio_write32(PWRAP_BASE + PWRAP_WACS2_VLDCLR, 1u);

    if (mmc_wait_pmic_state(PWRAP_FSM_IDLE, 100000u) != MMC_OK)
        return MMC_ERR_POWER;
    return MMC_OK;
}

static int pmic_write(uint16_t address, uint16_t value)
{
    if (mmc_wait_pmic_state(PWRAP_FSM_IDLE, 100000u) != MMC_OK)
        return MMC_ERR_POWER;

    mmio_write32(PWRAP_BASE + PWRAP_WACS2_CMD,
                 (1u << 31) | ((uint32_t)(address >> 1) << 16) | value);

    if (mmc_wait_pmic_state(PWRAP_FSM_IDLE, 100000u) != MMC_OK)
        return MMC_ERR_POWER;
    return MMC_OK;
}

static int pmic_update_bits(uint16_t address, uint16_t mask, uint16_t value)
{
    uint16_t old_value;
    int error = pmic_read(address, &old_value);
    if (error != MMC_OK)
        return error;
    return pmic_write(address, (uint16_t)((old_value & ~mask) | (value & mask)));
}

/* Power the removable slot at 3.0 V, as the MT6765 vendor driver does. */
static int sdcard_power_on(void)
{
    int error;

    /* VMCH (card VDD): 3.0 V selector 3, then enable bit 0. */
    error = pmic_update_bits(MT6357_VMCH_ANA_CON0,
                             MT6357_VMCH_VSEL_MASK,
                             (uint16_t)(MT6357_VSEL_3000MV_VMCH << 8));
    if (error != MMC_OK)
        return error;
    error = pmic_update_bits(MT6357_LDO_VMCH_CON0,
                             MT6357_LDO_ENABLE, MT6357_LDO_ENABLE);
    if (error != MMC_OK)
        return error;
    msdc_delay_us(3000u);

    /* VMC (card I/O): 3.0 V selector 11, then enable bit 0. */
    error = pmic_update_bits(MT6357_VMC_ANA_CON0,
                             MT6357_VMC_VSEL_MASK,
                             (uint16_t)(MT6357_VSEL_3000MV_VMC << 8));
    if (error != MMC_OK)
        return error;
    error = pmic_update_bits(MT6357_LDO_VMC_CON0,
                             MT6357_LDO_ENABLE, MT6357_LDO_ENABLE);
    if (error != MMC_OK)
        return error;
    msdc_delay_us(3000u);
    return MMC_OK;
}

/* ------------------------------------------------------------------------- */
/* MT6765 GPIO/pad setup                                                      */
/* ------------------------------------------------------------------------- */

static void gpio_set_mode4(uint32_t pin, uint32_t mode)
{
    uintptr_t reg = GPIO_BASE + 0x300u + (uintptr_t)(pin / 8u) * 0x10u;
    uint32_t shift = (pin % 8u) * 4u;
    uint32_t mask = 0xfu << shift;
    uint32_t value = mmio_read32(reg);
    value = (value & ~mask) | ((mode & 0xfu) << shift);
    mmio_write32(reg, value);
}

static void gpio_set_input(uint32_t pin)
{
    uintptr_t reg = GPIO_BASE + (uintptr_t)(pin / 32u) * 0x10u;
    uint32_t bit = 1u << (pin % 32u);
    mmio_write32(reg, mmio_read32(reg) & ~bit);
}

static int gpio_read_input(uint32_t pin)
{
    uintptr_t reg = GPIO_BASE + 0x200u + (uintptr_t)(pin / 32u) * 0x10u;
    uint32_t bit = 1u << (pin % 32u);
    return (mmio_read32(reg) & bit) ? 1 : 0;
}

static void emmc_configure_pins(void)
{
    uintptr_t mode0 = GPIO_BASE + 0x3f0u; /* GPIO122..127 */
    uintptr_t mode1 = GPIO_BASE + 0x400u; /* GPIO128..133 */
    uintptr_t trap = GPIO_BASE + 0x6f0u;
    uint32_t function = (mmio_read32(trap) & (3u << 13)) ? 1u : 2u;
    uint32_t fields = 0x777777u << 8;
    uint32_t value = function ? 0x111111u : 0x222222u;
    uint32_t reg;

    reg = mmio_read32(mode0);
    mmio_write32(mode0, (reg & ~fields) | (value << 8));
    reg = mmio_read32(mode1);
    mmio_write32(mode1, (reg & ~0x777777u) | value);

    /* Vendor dtsi default drive-strength is 3 for CMD/DAT/CLK/RST/DS. */
    reg = mmio_read32(0x10002000u);
    reg &= ~((7u << 6) | (7u << 9) | (7u << 12) |
             (7u << 15) | (7u << 18));
    reg |= (3u << 6) | (3u << 9) | (3u << 12) |
           (3u << 15) | (3u << 18);
    mmio_write32(0x10002000u, reg);
}

static void sdcard_configure_pins(void)
{
    uint32_t value;

    /* GPIO29..34: MSDC1 CLK/CMD/DAT3/DAT0/DAT2/DAT1, function 1. */
    value = mmio_read32(GPIO_BASE + 0x330u);
    value = (value & ~0xfff00000u) | 0x11100000u;
    mmio_write32(GPIO_BASE + 0x330u, value);
    value = mmio_read32(GPIO_BASE + 0x340u);
    value = (value & ~0x00000fffu) | 0x00000111u;
    mmio_write32(GPIO_BASE + 0x340u, value);

    /* Socket CD is GPIO1, mode 0, input; dtsi cd_level is active high. */
    gpio_set_mode4(1u, 0u);
    gpio_set_input(1u);

    /* Vendor dtsi: CLK drive 7, CMD/DAT drive 4. */
    value = mmio_read32(0x10002400u);
    value &= ~0x1ffu;
    value |= (7u << 0) | (4u << 3) | (4u << 6);
    mmio_write32(0x10002400u, value);

    /* Vendor MT6765 pinctrl default: pull down CLK, pull up CMD/DAT. */
    value = mmio_read32(0x10002450u);
    mmio_write32(0x10002450u, (value & ~0x3fu) | 0x01u);
    value = mmio_read32(0x10002470u);
    mmio_write32(0x10002470u, (value & ~0x3fu) | 0x3eu);
    value = mmio_read32(0x10002480u);
    mmio_write32(0x10002480u, (value & ~0x3fu) | 0x01u);

    /* Enable input Schmitt trigger / input enable on the six SD pins. */
    value = mmio_read32(0x10002420u);
    mmio_write32(0x10002420u, value | 0x3fu);
    value = mmio_read32(0x100024b0u);
    mmio_write32(0x100024b0u, value | 0x3fu);
}

static int sdcard_detect_raw(void)
{
    /* active high per MSDC_CD_HIGH and cd-gpios = <&pio 1 0>. */
    return gpio_read_input(1u) == 1;
}

/* ------------------------------------------------------------------------- */
/* Clock and controller setup                                                 */
/* ------------------------------------------------------------------------- */

static void msdc_enable_clocks(struct msdc_host *host)
{
    /*
     * MT6765 clk-mt6765: IFR3 clear register enables MSDC HCLK;
     * IFR5 clear register enables its functional/source clock.
     * Parent muxes are deliberately not changed: the boot firmware selected
     * the vendor DTS source (400 MHz for MSDC0, 200 MHz for MSDC1).
     */
    uint32_t hclk_bit = host->id == 0 ? (1u << 2) : (1u << 4);
    uint32_t src_bit  = host->id == 0 ? (1u << 9) : (1u << 10);
    mmio_write32(INFRA_AO_BASE + 0x8cu, hclk_bit); /* IFR3 CG clear */
    mmio_write32(INFRA_AO_BASE + 0xc4u, src_bit);  /* IFR5 CG clear */
}

static int msdc_reset_controller(struct msdc_host *host)
{
    msdc_set_bits(host, MSDC_CFG, MSDC_CFG_RST);
    if (msdc_wait_reg(host, MSDC_CFG, MSDC_CFG_RST, 0,
                      MSDC_COMMAND_TIMEOUT_US) != MMC_OK)
        return MMC_ERR_TIMEOUT;

    msdc_set_bits(host, MSDC_FIFOCS, MSDC_FIFOCS_CLR);
    if (msdc_wait_reg(host, MSDC_FIFOCS, MSDC_FIFOCS_CLR, 0,
                      MSDC_COMMAND_TIMEOUT_US) != MMC_OK)
        return MMC_ERR_TIMEOUT;

    msdc_write(host, MSDC_INT, 0xffffffffu);
    return MMC_OK;
}

static int msdc_set_clock(struct msdc_host *host, uint32_t hz)
{
    uint32_t div;
    uint32_t cfg;

    if (hz == 0)
        return MMC_ERR_INVALID;

    if (hz >= (host->hclk / 2u)) {
        div = 0;
    } else {
        uint64_t denominator = (uint64_t)hz * 4u;
        /* Matches the MT6765 ComboA clock-divider calculation. */
        div = (uint32_t)(((uint64_t)host->hclk + denominator - 1u) / denominator);
    }

    if (div > 0xfffu)
        return MMC_ERR_RANGE;

    cfg = msdc_read(host, MSDC_CFG);
    cfg &= ~(MSDC_CFG_CKDIV_MASK | MSDC_CFG_CKMOD_MASK | MSDC_CFG_CKPDN);
    cfg |= (div << 8); /* legacy mode 0; CKPDN=0 enables the clock */
    msdc_write(host, MSDC_CFG, cfg);

    if (msdc_wait_reg(host, MSDC_CFG, MSDC_CFG_CKSTB,
                      MSDC_CFG_CKSTB, MSDC_COMMAND_TIMEOUT_US) != MMC_OK)
        return MMC_ERR_TIMEOUT;
    return MMC_OK;
}

static int msdc_hw_init(struct msdc_host *host)
{
    uint32_t cfg;
    int error;

    msdc_enable_clocks(host);
    if (host->id == 0)
        emmc_configure_pins();
    else
        sdcard_configure_pins();

    /* Configure to SD/MMC mode, reset, and select FIFO PIO. */
    cfg = msdc_read(host, MSDC_CFG);
    cfg |= MSDC_CFG_MODE | MSDC_CFG_PIO;
    msdc_write(host, MSDC_CFG, cfg);

    error = msdc_reset_controller(host);
    if (error != MMC_OK)
        return error;

    /* Reset may clear configuration bits; reassert SD/MMC and FIFO PIO. */
    cfg = msdc_read(host, MSDC_CFG);
    cfg |= MSDC_CFG_MODE | MSDC_CFG_PIO;
    msdc_write(host, MSDC_CFG, cfg);

    msdc_write(host, MSDC_INTEN, 0);
    msdc_write(host, MSDC_INT, 0xffffffffu);
    msdc_write(host, SDC_BLK_NUM, 1u);

    cfg = msdc_read(host, SDC_CFG);
    cfg &= ~(SDC_CFG_BUSWIDTH_MASK | SDC_CFG_DTOC_MASK);
    cfg |= SDC_CFG_BUSWIDTH_1 | SDC_CFG_SDIO | (0xffu << 24);
    msdc_write(host, SDC_CFG, cfg);

    /* Vendor driver enables write CRC timeout detection. */
    msdc_set_bits(host, MSDC_PATCH_BIT0, (1u << 30));

    error = msdc_set_clock(host, MSDC_INIT_CLOCK_HZ);
    if (error != MMC_OK)
        return error;

    /* At 400 kHz, 1 ms supplies far more than the required 74 idle clocks. */
    msdc_delay_us(1000u);
    host->initialized = true;
    return MMC_OK;
}

static void msdc_set_bus_width(struct msdc_host *host, uint32_t width)
{
    uint32_t cfg = msdc_read(host, SDC_CFG);
    cfg &= ~SDC_CFG_BUSWIDTH_MASK;
    if (width == 8u)
        cfg |= SDC_CFG_BUSWIDTH_8;
    else if (width == 4u)
        cfg |= SDC_CFG_BUSWIDTH_4;
    else
        cfg |= SDC_CFG_BUSWIDTH_1;
    msdc_write(host, SDC_CFG, cfg);
}

/* ------------------------------------------------------------------------- */
/* Command and FIFO engine                                                     */
/* ------------------------------------------------------------------------- */

static int msdc_command(struct msdc_host *host, uint32_t opcode, uint32_t arg,
                        uint32_t response_type, uint32_t data_direction,
                        uint32_t block_size, uint32_t response[4])
{
    uint32_t raw_cmd;
    uint32_t int_status;
    uint32_t response_bits;
    int error;

    error = msdc_wait_reg(host, SDC_STS,
                          SDC_STS_SDCBUSY | SDC_STS_CMDBUSY, 0,
                          MSDC_COMMAND_TIMEOUT_US);
    if (error != MMC_OK)
        return error;

    if (response_type == MSDC_RSP_NONE)
        response_bits = SDC_CMD_RSP_NONE;
    else if (response_type == MSDC_RSP_R1)
        response_bits = SDC_CMD_RSP_R1;
    else if (response_type == MSDC_RSP_R2)
        response_bits = SDC_CMD_RSP_R2;
    else if (response_type == MSDC_RSP_R3)
        response_bits = SDC_CMD_RSP_R3;
    else if (response_type == MSDC_RSP_R1B)
        response_bits = SDC_CMD_RSP_R1B;
    else
        return MMC_ERR_INVALID;

    raw_cmd = (opcode & SDC_CMD_OPCODE_MASK) | response_bits;
    if (data_direction != MSDC_DATA_NONE) {
        if (block_size == 0 || block_size > 0xfffu)
            return MMC_ERR_INVALID;
        raw_cmd |= SDC_CMD_DTYP_SINGLE | (block_size << SDC_CMD_BLKLEN_SHIFT);
        msdc_write(host, SDC_BLK_NUM, 1u);
        if (data_direction == MSDC_DATA_WRITE)
            raw_cmd |= SDC_CMD_RW_WRITE;
    }

    msdc_write(host, MSDC_INT, 0xffffffffu);
    msdc_write(host, SDC_ARG, arg);
    msdc_write(host, SDC_CMD, raw_cmd);

    error = msdc_wait_reg(host, MSDC_INT, MSDC_INT_CMD_FLAGS,
                          MSDC_INT_CMDRDY, MSDC_COMMAND_TIMEOUT_US);
    if (error != MMC_OK) {
        int_status = msdc_read(host, MSDC_INT);
        msdc_write(host, MSDC_INT, int_status & MSDC_INT_CMD_FLAGS);
        if (int_status & MSDC_INT_CMDTMO)
            return MMC_ERR_TIMEOUT;
        if (int_status & MSDC_INT_RSPCRCERR)
            return MMC_ERR_CRC;
        return error;
    }

    int_status = msdc_read(host, MSDC_INT);
    msdc_write(host, MSDC_INT, int_status & MSDC_INT_CMD_FLAGS);
    if (!(int_status & MSDC_INT_CMDRDY))
        return MMC_ERR_IO;

    if (response != NULL) {
        if (response_type == MSDC_RSP_R2) {
            response[0] = msdc_read(host, SDC_RESP3);
            response[1] = msdc_read(host, SDC_RESP2);
            response[2] = msdc_read(host, SDC_RESP1);
            response[3] = msdc_read(host, SDC_RESP0);
        } else if (response_type != MSDC_RSP_NONE) {
            response[0] = msdc_read(host, SDC_RESP0);
            response[1] = 0;
            response[2] = 0;
            response[3] = 0;
        }
    }

    if (response_type == MSDC_RSP_R1B) {
        error = msdc_wait_reg(host, MSDC_PS, MSDC_PS_DAT0,
                              MSDC_PS_DAT0, MSDC_BUSY_TIMEOUT_US);
        if (error != MMC_OK)
            return error;
    }
    return MMC_OK;
}

static int msdc_pio_read(struct msdc_host *host, uint8_t *buffer, uint32_t length)
{
    uint32_t done = 0;
    bool transfer_done = false;
    uint64_t ticks = ticks_from_us(MSDC_DATA_TIMEOUT_US);
    uint64_t start = watchdog_read_counter();
    uint32_t fallback = MSDC_DATA_TIMEOUT_US * 64u;

    while (!transfer_done || done < length) {
        uint32_t status = msdc_read(host, MSDC_INT);
        uint32_t available;

        if (status & (MSDC_INT_DATTMO | MSDC_INT_DATCRCERR)) {
            msdc_write(host, MSDC_INT, status & MSDC_INT_DATA_FLAGS);
            return (status & MSDC_INT_DATCRCERR) ? MMC_ERR_CRC : MMC_ERR_TIMEOUT;
        }
        if (status & MSDC_INT_XFER_COMPL) {
            msdc_write(host, MSDC_INT, MSDC_INT_XFER_COMPL);
            transfer_done = true;
        }

        available = msdc_read(host, MSDC_FIFOCS) & MSDC_FIFOCS_RXCNT_MASK;
        while (available != 0 && done < length) {
            if (available >= 4u && (length - done) >= 4u) {
                uint32_t word = msdc_read(host, MSDC_RXDATA);
                buffer[done++] = (uint8_t)word;
                buffer[done++] = (uint8_t)(word >> 8);
                buffer[done++] = (uint8_t)(word >> 16);
                buffer[done++] = (uint8_t)(word >> 24);
                available -= 4u;
            } else {
                uint8_t byte = *(volatile uint8_t *)(host->base + MSDC_RXDATA);
                buffer[done++] = byte;
                available--;
            }
        }

        if (ticks != 0) {
            if ((watchdog_read_counter() - start) >= ticks)
                return MMC_ERR_TIMEOUT;
        } else if (fallback-- == 0) {
            return MMC_ERR_TIMEOUT;
        }
        watchdog_service();
    }

    msdc_write(host, MSDC_INT, MSDC_INT_DATA_FLAGS);
    return (done == length) ? MMC_OK : MMC_ERR_IO;
}

static int msdc_pio_write(struct msdc_host *host, const uint8_t *buffer, uint32_t length)
{
    uint32_t sent = 0;
    bool transfer_done = false;
    uint64_t ticks = ticks_from_us(MSDC_DATA_TIMEOUT_US);
    uint64_t start = watchdog_read_counter();
    uint32_t fallback = MSDC_DATA_TIMEOUT_US * 64u;

    while (!transfer_done || sent < length) {
        uint32_t status = msdc_read(host, MSDC_INT);
        uint32_t queued;

        if (status & (MSDC_INT_DATTMO | MSDC_INT_DATCRCERR)) {
            msdc_write(host, MSDC_INT, status & MSDC_INT_DATA_FLAGS);
            return (status & MSDC_INT_DATCRCERR) ? MMC_ERR_CRC : MMC_ERR_TIMEOUT;
        }
        if (status & MSDC_INT_XFER_COMPL) {
            msdc_write(host, MSDC_INT, MSDC_INT_XFER_COMPL);
            transfer_done = true;
        }

        queued = (msdc_read(host, MSDC_FIFOCS) & MSDC_FIFOCS_TXCNT_MASK) >> 16;
        if (queued == 0 && sent < length) {
            uint32_t chunk = length - sent;
            if (chunk > MSDC_FIFO_SIZE)
                chunk = MSDC_FIFO_SIZE;
            while (chunk >= 4u) {
                uint32_t word = (uint32_t)buffer[sent] |
                                ((uint32_t)buffer[sent + 1u] << 8) |
                                ((uint32_t)buffer[sent + 2u] << 16) |
                                ((uint32_t)buffer[sent + 3u] << 24);
                msdc_write(host, MSDC_TXDATA, word);
                sent += 4u;
                chunk -= 4u;
            }
            while (chunk != 0) {
                *(volatile uint8_t *)(host->base + MSDC_TXDATA) = buffer[sent++];
                chunk--;
            }
        }

        if (ticks != 0) {
            if ((watchdog_read_counter() - start) >= ticks)
                return MMC_ERR_TIMEOUT;
        } else if (fallback-- == 0) {
            return MMC_ERR_TIMEOUT;
        }
        watchdog_service();
    }

    msdc_write(host, MSDC_INT, MSDC_INT_DATA_FLAGS);
    return (sent == length) ? MMC_OK : MMC_ERR_IO;
}

static int msdc_send_app_command(struct msdc_host *host, uint32_t rca,
                                 uint32_t opcode, uint32_t arg,
                                 uint32_t response_type, uint32_t response[4])
{
    int error;
    error = msdc_command(host, SD_CMD_APP, rca << 16,
                         MSDC_RSP_R1, MSDC_DATA_NONE, 0, NULL);
    if (error != MMC_OK)
        return error;
    return msdc_command(host, opcode, arg, response_type,
                        MSDC_DATA_NONE, 0, response);
}

/* ------------------------------------------------------------------------- */
/* MMC/SD response parsing                                                     */
/* ------------------------------------------------------------------------- */

static uint32_t csd_bits(const uint32_t csd[4], uint32_t msb, uint32_t lsb)
{
    uint32_t value = 0;
    int bit;
    if (msb > 127u || lsb > msb)
        return 0;
    for (bit = (int)msb; bit >= (int)lsb; bit--) {
        uint32_t word = csd[3u - ((uint32_t)bit >> 5)];
        value = (value << 1) | ((word >> ((uint32_t)bit & 31u)) & 1u);
    }
    return value;
}

static uint64_t sd_capacity_sectors(const uint32_t csd[4])
{
    uint32_t structure = csd_bits(csd, 127u, 126u);
    if (structure == 1u) {
        uint32_t c_size = csd_bits(csd, 69u, 48u);
        return ((uint64_t)c_size + 1u) * 1024u;
    }
    if (structure == 0u) {
        uint32_t read_bl_len = csd_bits(csd, 83u, 80u);
        uint32_t c_size = csd_bits(csd, 73u, 62u);
        uint32_t c_size_mult = csd_bits(csd, 49u, 47u);
        uint64_t bytes = ((uint64_t)c_size + 1u) *
                         (1ull << (c_size_mult + 2u)) *
                         (1ull << read_bl_len);
        return bytes / MMC_SECTOR_SIZE;
    }
    return 0;
}

static void mmc_info_init(struct msdc_host *host, uint8_t type)
{
    uint32_t i;
    host->info.sectors = 0;
    host->info.capacity_bytes = 0;
    host->info.sector_size = MMC_SECTOR_SIZE;
    host->info.ocr = 0;
    host->info.ext_csd_sector_count = 0;
    host->info.rca = 0;
    host->info.card_type = type;
    host->info.high_capacity = 0;
    host->info.bus_width = 1;
    host->info.ready = 0;
    for (i = 0; i < 4u; i++) {
        host->info.cid[i] = 0;
        host->info.csd[i] = 0;
    }
}

static int mmc_wait_ready(struct msdc_host *host)
{
    uint32_t response[4];
    uint32_t tries;
    int error;

    for (tries = 0; tries < 200u; tries++) {
        error = msdc_command(host, MMC_CMD_SEND_STATUS,
                             host->rca << 16, MSDC_RSP_R1,
                             MSDC_DATA_NONE, 0, response);
        if (error == MMC_OK &&
            (response[0] & MMC_R1_READY_FOR_DATA) &&
            (((response[0] >> MMC_R1_STATE_SHIFT) & MMC_R1_STATE_MASK) == MMC_STATE_TRAN))
            return MMC_OK;
        msdc_delay_us(10000u);
    }
    return MMC_ERR_TIMEOUT;
}

/* Copy without libc: the shim is linked freestanding with -fno-builtin. */
static void mmc_copy_info(struct mmc_info *dst, const struct mmc_info *src)
{
    uint32_t i;
    dst->sectors = src->sectors;
    dst->capacity_bytes = src->capacity_bytes;
    dst->sector_size = src->sector_size;
    dst->ocr = src->ocr;
    dst->ext_csd_sector_count = src->ext_csd_sector_count;
    dst->rca = src->rca;
    dst->card_type = src->card_type;
    dst->high_capacity = src->high_capacity;
    dst->bus_width = src->bus_width;
    dst->ready = src->ready;
    for (i = 0; i < 4u; i++) {
        dst->cid[i] = src->cid[i];
        dst->csd[i] = src->csd[i];
    }
}

/* ------------------------------------------------------------------------- */
/* eMMC identification                                                        */
/* ------------------------------------------------------------------------- */

int emmc_init(void)
{
    uint32_t response[4];
    uint32_t ocr = MMC_OCR_VOLTAGE | MMC_OCR_SECTOR_MODE;
    uint32_t tries;
    uint8_t ext_csd[MMC_SECTOR_SIZE];
    uint32_t i;
    int error;

    if (g_emmc.card_ready)
        return MMC_OK;

    mmc_info_init(&g_emmc, MMC_CARD_EMMC);
    g_emmc.card_ready = false;
    g_emmc.rca = 1u;

    error = msdc_hw_init(&g_emmc);
    if (error != MMC_OK)
        return error;

    error = msdc_command(&g_emmc, MMC_CMD_GO_IDLE, 0,
                         MSDC_RSP_NONE, MSDC_DATA_NONE, 0, NULL);
    if (error != MMC_OK)
        return error;
    msdc_delay_us(2000u);

    /* CMD1: request sector mode and poll until the card leaves busy. */
    for (tries = 0; tries < 200u; tries++) {
        error = msdc_command(&g_emmc, MMC_CMD_SEND_OP_COND, ocr,
                             MSDC_RSP_R3, MSDC_DATA_NONE, 0, response);
        if (error == MMC_OK && (response[0] & MMC_OCR_BUSY))
            break;
        msdc_delay_us(10000u);
    }
    if (tries == 200u)
        return MMC_ERR_TIMEOUT;

    g_emmc.info.ocr = response[0];
    g_emmc.high_capacity = (response[0] & MMC_OCR_SECTOR_MODE) != 0;
    g_emmc.info.high_capacity = g_emmc.high_capacity ? 1u : 0u;

    error = msdc_command(&g_emmc, MMC_CMD_ALL_SEND_CID, 0,
                         MSDC_RSP_R2, MSDC_DATA_NONE, 0, g_emmc.info.cid);
    if (error != MMC_OK)
        return error;

    error = msdc_command(&g_emmc, MMC_CMD_SET_RCA, 1u << 16,
                         MSDC_RSP_R1, MSDC_DATA_NONE, 0, response);
    if (error != MMC_OK)
        return error;
    g_emmc.rca = 1u;
    g_emmc.info.rca = 1u;

    error = msdc_command(&g_emmc, MMC_CMD_SEND_CSD, g_emmc.rca << 16,
                         MSDC_RSP_R2, MSDC_DATA_NONE, 0, g_emmc.info.csd);
    if (error != MMC_OK)
        return error;

    error = msdc_command(&g_emmc, MMC_CMD_SELECT_CARD, g_emmc.rca << 16,
                         MSDC_RSP_R1B, MSDC_DATA_NONE, 0, response);
    if (error != MMC_OK)
        return error;

    /* CMD8 in the MMC protocol reads the 512-byte EXT_CSD register. */
    error = msdc_command(&g_emmc, MMC_CMD_SEND_EXT_CSD, 0,
                         MSDC_RSP_R1, MSDC_DATA_READ,
                         MMC_SECTOR_SIZE, NULL);
    if (error != MMC_OK)
        return error;
    error = msdc_pio_read(&g_emmc, ext_csd, MMC_SECTOR_SIZE);
    if (error != MMC_OK)
        return error;

    g_emmc.info.ext_csd_sector_count =
        (uint32_t)ext_csd[212] |
        ((uint32_t)ext_csd[213] << 8) |
        ((uint32_t)ext_csd[214] << 16) |
        ((uint32_t)ext_csd[215] << 24);

    if (g_emmc.info.ext_csd_sector_count != 0u) {
        g_emmc.info.sectors = g_emmc.info.ext_csd_sector_count;
        g_emmc.high_capacity = true;
        g_emmc.info.high_capacity = 1u;
    } else {
        /* Legacy byte-addressed eMMC fallback: parse CSD and set 512B blocks. */
        g_emmc.info.sectors = sd_capacity_sectors(g_emmc.info.csd);
        if (!g_emmc.high_capacity) {
            error = msdc_command(&g_emmc, MMC_CMD_SET_BLOCKLEN,
                                 MMC_SECTOR_SIZE, MSDC_RSP_R1,
                                 MSDC_DATA_NONE, 0, response);
            if (error != MMC_OK)
                return error;
        }
    }

    if (g_emmc.info.sectors == 0)
        return MMC_ERR_UNSUPPORTED;

    g_emmc.info.capacity_bytes = g_emmc.info.sectors * MMC_SECTOR_SIZE;
    g_emmc.info.bus_width = 1u;

    /* Keep the safe 1-bit legacy protocol, but raise the clock to 25 MHz. */
    error = msdc_set_clock(&g_emmc, MSDC_TRANSFER_CLOCK_HZ);
    if (error != MMC_OK)
        return error;
    msdc_set_bus_width(&g_emmc, 1u);

    /* Quietly clear any stale interrupt bits left by the EXT_CSD transfer. */
    for (i = 0; i < 4u; i++)
        response[i] = 0;
    msdc_write(&g_emmc, MSDC_INT, 0xffffffffu);

    g_emmc.card_ready = true;
    g_emmc.info.ready = 1u;
    return MMC_OK;
}

int emmc_is_ready(void)
{
    return g_emmc.card_ready ? 1 : 0;
}

int emmc_get_info(struct mmc_info *info)
{
    if (info == NULL)
        return MMC_ERR_INVALID;
    if (!g_emmc.card_ready)
        return MMC_ERR_NOT_READY;
    mmc_copy_info(info, &g_emmc.info);
    return MMC_OK;
}

/* ------------------------------------------------------------------------- */
/* SD socket identification                                                   */
/* ------------------------------------------------------------------------- */

int msdc_sd_is_inserted_internal(void)
{
    int a, b, c;
    gpio_set_mode4(1u, 0u);
    gpio_set_input(1u);
    a = sdcard_detect_raw();
    msdc_delay_us(2000u);
    b = sdcard_detect_raw();
    msdc_delay_us(2000u);
    c = sdcard_detect_raw();
    return (a == 1 && b == 1 && c == 1) ? 1 : 0;
}

int msdc_sd_init_internal(void)
{
    uint32_t response[4];
    uint32_t ocr = MMC_OCR_VOLTAGE;
    uint32_t tries;
    uint32_t cmd8_ok = 0;
    uint32_t rca;
    int error;

    if (g_sd.card_ready)
        return MMC_OK;
    if (!msdc_sd_is_inserted_internal())
        return MMC_ERR_NO_DEVICE;

    mmc_info_init(&g_sd, MMC_CARD_SD);
    g_sd.card_ready = false;
    g_sd.rca = 0u;

    error = sdcard_power_on();
    if (error != MMC_OK)
        return error;

    error = msdc_hw_init(&g_sd);
    if (error != MMC_OK)
        return error;

    error = msdc_command(&g_sd, MMC_CMD_GO_IDLE, 0,
                         MSDC_RSP_NONE, MSDC_DATA_NONE, 0, NULL);
    if (error != MMC_OK)
        return error;
    msdc_delay_us(2000u);

    /* CMD8 is optional for SDSC v1.x; a timeout means legacy card. */
    error = msdc_command(&g_sd, SD_CMD_SEND_IF_COND, 0x1aau,
                         MSDC_RSP_R1, MSDC_DATA_NONE, 0, response);
    if (error == MMC_OK && (response[0] & 0xfffu) == 0x1aau) {
        cmd8_ok = 1u;
        ocr |= (1u << 30); /* HCS */
    }

    /* ACMD41: voltage window plus HCS for SDHC/SDXC. */
    for (tries = 0; tries < 200u; tries++) {
        error = msdc_send_app_command(&g_sd, 0u, SD_ACMD_SEND_OP_COND,
                                      ocr, MSDC_RSP_R3, response);
        if (error == MMC_OK && (response[0] & MMC_OCR_BUSY))
            break;
        msdc_delay_us(10000u);
    }
    if (tries == 200u)
        return MMC_ERR_TIMEOUT;

    g_sd.info.ocr = response[0];
    g_sd.high_capacity = (response[0] & MMC_OCR_SECTOR_MODE) != 0;
    g_sd.info.high_capacity = g_sd.high_capacity ? 1u : 0u;
    (void)cmd8_ok;

    error = msdc_command(&g_sd, MMC_CMD_ALL_SEND_CID, 0,
                         MSDC_RSP_R2, MSDC_DATA_NONE, 0, g_sd.info.cid);
    if (error != MMC_OK)
        return error;

    error = msdc_command(&g_sd, MMC_CMD_SET_RCA, 0,
                         MSDC_RSP_R1, MSDC_DATA_NONE, 0, response);
    if (error != MMC_OK)
        return error;
    rca = response[0] >> 16;
    if (rca == 0u)
        return MMC_ERR_IO;
    g_sd.rca = rca;
    g_sd.info.rca = (uint16_t)rca;

    error = msdc_command(&g_sd, MMC_CMD_SEND_CSD, rca << 16,
                         MSDC_RSP_R2, MSDC_DATA_NONE, 0, g_sd.info.csd);
    if (error != MMC_OK)
        return error;

    error = msdc_command(&g_sd, MMC_CMD_SELECT_CARD, rca << 16,
                         MSDC_RSP_R1B, MSDC_DATA_NONE, 0, response);
    if (error != MMC_OK)
        return error;

    if (!g_sd.high_capacity) {
        error = msdc_command(&g_sd, MMC_CMD_SET_BLOCKLEN, MMC_SECTOR_SIZE,
                             MSDC_RSP_R1, MSDC_DATA_NONE, 0, response);
        if (error != MMC_OK)
            return error;
    }

    g_sd.info.sectors = sd_capacity_sectors(g_sd.info.csd);
    if (g_sd.info.sectors == 0u)
        return MMC_ERR_UNSUPPORTED;
    g_sd.info.capacity_bytes = g_sd.info.sectors * MMC_SECTOR_SIZE;
    g_sd.info.bus_width = 1u;

    /* Remain in the safe 1-bit legacy mode; 25 MHz is within default SD speed. */
    error = msdc_set_clock(&g_sd, MSDC_TRANSFER_CLOCK_HZ);
    if (error != MMC_OK)
        return error;
    msdc_set_bus_width(&g_sd, 1u);

    g_sd.card_ready = true;
    g_sd.info.ready = 1u;
    return MMC_OK;
}

int msdc_sd_get_info_internal(struct mmc_info *info)
{
    if (info == NULL)
        return MMC_ERR_INVALID;
    if (!g_sd.card_ready)
        return MMC_ERR_NOT_READY;
    mmc_copy_info(info, &g_sd.info);
    return MMC_OK;
}

/* ------------------------------------------------------------------------- */
/* Single-sector read/write                                                   */
/* ------------------------------------------------------------------------- */

static int msdc_sector_argument(struct msdc_host *host, uint64_t lba,
                                uint32_t *argument)
{
    uint64_t value;
    if (lba >= host->info.sectors)
        return MMC_ERR_RANGE;
    value = host->high_capacity ? lba : (lba * MMC_SECTOR_SIZE);
    if (value > 0xffffffffull)
        return MMC_ERR_RANGE;
    *argument = (uint32_t)value;
    return MMC_OK;
}

static int msdc_read_one(struct msdc_host *host, uint64_t lba, void *buffer)
{
    uint32_t response[4];
    uint32_t argument;
    int error;

    if (buffer == NULL)
        return MMC_ERR_INVALID;
    error = msdc_sector_argument(host, lba, &argument);
    if (error != MMC_OK)
        return error;

    error = msdc_command(host, MMC_CMD_READ_SINGLE, argument,
                         MSDC_RSP_R1, MSDC_DATA_READ,
                         MMC_SECTOR_SIZE, response);
    if (error != MMC_OK)
        return error;

    return msdc_pio_read(host, (uint8_t *)buffer, MMC_SECTOR_SIZE);
}

static int msdc_write_one(struct msdc_host *host, uint64_t lba, const void *buffer)
{
    uint32_t response[4];
    uint32_t argument;
    int error;

    if (buffer == NULL)
        return MMC_ERR_INVALID;
    error = msdc_sector_argument(host, lba, &argument);
    if (error != MMC_OK)
        return error;

    error = msdc_command(host, MMC_CMD_WRITE_SINGLE, argument,
                         MSDC_RSP_R1, MSDC_DATA_WRITE,
                         MMC_SECTOR_SIZE, response);
    if (error != MMC_OK)
        return error;

    error = msdc_pio_write(host, (const uint8_t *)buffer, MMC_SECTOR_SIZE);
    if (error != MMC_OK)
        return error;

    return mmc_wait_ready(host);
}

static int msdc_read_blocks(struct msdc_host *host, uint64_t lba,
                            uint32_t count, void *buffer)
{
    uint8_t *out = (uint8_t *)buffer;
    uint32_t i;
    int error;

    if (buffer == NULL || count == 0u)
        return MMC_ERR_INVALID;
    if (!host->card_ready)
        return MMC_ERR_NOT_READY;
    if (lba >= host->info.sectors || (uint64_t)count > host->info.sectors - lba)
        return MMC_ERR_RANGE;

    for (i = 0; i < count; i++) {
        error = msdc_read_one(host, lba + i, out + (size_t)i * MMC_SECTOR_SIZE);
        if (error != MMC_OK)
            return error;
        watchdog_service();
    }
    return MMC_OK;
}

static int msdc_write_blocks(struct msdc_host *host, uint64_t lba,
                             uint32_t count, const void *buffer)
{
    const uint8_t *in = (const uint8_t *)buffer;
    uint32_t i;
    int error;

    if (buffer == NULL || count == 0u)
        return MMC_ERR_INVALID;
    if (!host->card_ready)
        return MMC_ERR_NOT_READY;
    if (lba >= host->info.sectors || (uint64_t)count > host->info.sectors - lba)
        return MMC_ERR_RANGE;

    for (i = 0; i < count; i++) {
        error = msdc_write_one(host, lba + i,
                               in + (size_t)i * MMC_SECTOR_SIZE);
        if (error != MMC_OK)
            return error;
        watchdog_service();
    }
    return MMC_OK;
}

int emmc_read(uint64_t lba, uint32_t count, void *buffer)
{
    if (!g_emmc.card_ready)
        return MMC_ERR_NOT_READY;
    return msdc_read_blocks(&g_emmc, lba, count, buffer);
}

int emmc_write(uint64_t lba, uint32_t count, const void *buffer)
{
    if (!g_emmc.card_ready)
        return MMC_ERR_NOT_READY;
    return msdc_write_blocks(&g_emmc, lba, count, buffer);
}

int msdc_sd_read_internal(uint64_t lba, uint32_t count, void *buffer)
{
    if (!g_sd.card_ready)
        return MMC_ERR_NOT_READY;
    return msdc_read_blocks(&g_sd, lba, count, buffer);
}

int msdc_sd_write_internal(uint64_t lba, uint32_t count, const void *buffer)
{
    if (!g_sd.card_ready)
        return MMC_ERR_NOT_READY;
    return msdc_write_blocks(&g_sd, lba, count, buffer);
}

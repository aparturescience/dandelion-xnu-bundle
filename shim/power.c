#include "power.h"
#include "watchdog.h"
#include "console.h"

#include <stdint.h>

/* MediaTek PWRAP */
#define PWRAP_BASE              0x1000D000UL

#define PWRAP_WACS2_EN          0x09C
#define PWRAP_INIT_DONE2        0x0A0

#define PWRAP_WACS2_CMD         0xC20
#define PWRAP_WACS2_RDATA       0xC24
#define PWRAP_WACS2_VLDCLR      0xC28

/* WACS2 FSM states */
#define WACS_FSM_IDLE           0
#define WACS_FSM_WFVLDCLR       6

#define WACS_FSM_MASK           0x7
#define WACS_FSM_SHIFT          16

#define PWRAP_TIMEOUT           1000000U

/* MT6357 PMIC */
#define MT6357_TOPSTATUS        0x0024
#define PMIC_POWER_KEY_MASK     0x0002

/* MediaTek TOPRGU */
#define WDT_BASE                0x10007000UL
#define WDT_SWRST_OFFSET        0x014
#define WDT_SWRST_KEY           0x1209

#define RTC_PDN1_FASTBOOT     (1U << 13)


/* RTC */
#define MT6357_RTC_PROT   0x05BC
#define MT6357_RTC_PDN1   0x05B4
#define MT6357_RTC_WRTGR  0x05C2
#define MT6357_RTC_BBPU       0x0588
#define MT6357_RTC_AL_MASK    0x0590
#define MT6357_RTC_AL_SEC     0x05A0

#define MT6357_PPCCTL0        0x0A08

#define RTC_BBPU_PWREN        (1U << 0)
#define RTC_BBPU_CLR          (1U << 1)
#define RTC_BBPU_RELOAD       (1U << 5)
#define RTC_BBPU_CBUSY        (1U << 6)
#define RTC_BBPU_KEY          0x4300

#define RTC_AL_MASK_DOW       (1U << 4)

#define RTC_AL_SEC_2SEC_EN    (1U << 8)
#define RTC_AL_SEC_AUTO_PDN   (1U << 6)

#define PMIC_RG_PWRHOLD       (1U << 0)


static inline volatile uint32_t *pwrap_register(uintptr_t offset)
{
    return (volatile uint32_t *)(PWRAP_BASE + offset);
}

static inline volatile uint32_t *wdt_register(uintptr_t offset)
{
    return (volatile uint32_t *)(WDT_BASE + offset);
}

static int pwrap_wait_for_state(uint32_t expected_state)
{
    for (uint32_t i = 0; i < PWRAP_TIMEOUT; ++i) {
        uint32_t value = *pwrap_register(PWRAP_WACS2_RDATA);

        uint32_t state =
            (value >> WACS_FSM_SHIFT) & WACS_FSM_MASK;

        if (state == expected_state) {
            return POWER_SUCCESS;
        }

        watchdog_service();
    }

    return POWER_ERROR_POLL;
}

static int pwrap_read(uint16_t address, uint16_t *result)
{
    if (result == 0) {
        return POWER_ERROR_PMIC;
    }

    if (pwrap_wait_for_state(WACS_FSM_IDLE) != POWER_SUCCESS) {
        return POWER_ERROR_POLL;
    }

    /*
     * Linux MT6765 PWRAP WACS2 read command format:
     * address is expressed in 16-bit register units.
     */
    *pwrap_register(PWRAP_WACS2_CMD) =
        ((uint32_t)(address >> 1) << 16);

    if (pwrap_wait_for_state(WACS_FSM_WFVLDCLR) != POWER_SUCCESS) {
        return POWER_ERROR_POLL;
    }

    uint32_t value = *pwrap_register(PWRAP_WACS2_RDATA);

    *result = (uint16_t)(value & 0xFFFF);

    *pwrap_register(PWRAP_WACS2_VLDCLR) = 1;

    return POWER_SUCCESS;
}

static int pwrap_write(uint16_t address, uint16_t value)
{
    if (pwrap_wait_for_state(WACS_FSM_IDLE) != POWER_SUCCESS)
        return POWER_ERROR_POLL;

    *pwrap_register(PWRAP_WACS2_CMD) =
        (1U << 31) |
        ((uint32_t)(address >> 1) << 16) |
        value;

    return pwrap_wait_for_state(WACS_FSM_IDLE);
}

static int rtc_wait_clear(uint16_t address,
                          uint16_t mask,
                          uint64_t timeout_ticks)
{
    uint64_t start = watchdog_read_counter();

    for (;;) {
        uint16_t value;

        if (pwrap_read(address, &value) != POWER_SUCCESS)
            return POWER_ERROR_PMIC;

        if (!(value & mask))
            return POWER_SUCCESS;

        if (watchdog_read_counter() - start >= timeout_ticks)
            return POWER_ERROR_POLL;

        watchdog_service();
        __asm__ volatile("yield");
    }
}

static int rtc_write(uint16_t address, uint16_t value)
{
    if (pwrap_write(address, value) != POWER_SUCCESS)
        return POWER_ERROR_PMIC;

    if (pwrap_write(MT6357_RTC_WRTGR, 1) != POWER_SUCCESS)
        return POWER_ERROR_PMIC;

    __asm__ volatile("dsb sy" ::: "memory");

    uint64_t timeout = watchdog_read_frequency();

    if (!timeout)
        timeout = 13000000ULL;

    return rtc_wait_clear(
        MT6357_RTC_BBPU,
        RTC_BBPU_CBUSY,
        timeout
    );
}

#define KPD_BASE             0x10010000UL
#define KPD_KP_MEM1          0x004

#define VOLUME_UP_MASK       0x0001
#define VOLUME_DOWN_MASK     0x0002

static inline uint32_t kpd_read(void)
{
    return *(volatile uint32_t *)(KPD_BASE + KPD_KP_MEM1);
}

int volume_up_button_pressed(void)
{
    return (kpd_read() & VOLUME_UP_MASK) != VOLUME_UP_MASK;
}

int volume_down_button_pressed(void)
{
    return (kpd_read() & VOLUME_DOWN_MASK) != VOLUME_DOWN_MASK;
}


int power_button_pressed(void)
{
    uint16_t status = 0;

    if (pwrap_read(MT6357_TOPSTATUS, &status) != POWER_SUCCESS) {
        return POWER_ERROR_PMIC;
    }

    /*
     * MT6357 TOPSTATUS bit 1 is active-low:
     *   0 = pressed
     *   1 = released
     */
    return (status & PMIC_POWER_KEY_MASK) == 0;
}

#define WDT_BASE       0x10007000UL
#define WDT_SWRST      (*(volatile uint32_t *)(WDT_BASE + 0x14))

void power_reset(void)
{
    volatile uint32_t *wdt_mode =
        (volatile uint32_t *)0x10007000UL;

    volatile uint32_t *wdt_swrst =
        (volatile uint32_t *)0x10007014UL;

    /* Disable watchdog IRQ mode. */
    uint32_t mode = *wdt_mode;
    mode &= ~(1U << 3);

    /* MediaTek watchdog mode unlock key. */
    *wdt_mode = mode | 0x22000000U;

    __asm__ volatile("dsb sy" ::: "memory");

    /* Repeatedly request software reset, like Linux does. */
    uint64_t frequency = watchdog_read_frequency();

    if (frequency == 0)
        frequency = 13000000ULL;

    const uint64_t delay_ticks = frequency / 200ULL;

    for (;;) {
        *wdt_swrst = 0x1209;

        __asm__ volatile("dsb sy" ::: "memory");

        uint64_t start = watchdog_read_counter();

        while ((watchdog_read_counter() - start) < delay_ticks) {
            __asm__ volatile("yield");
        }
    }
}

void power_reboot_fastboot(void)
{
    uint16_t pdn1;

    con_str("FASTBOOT", "Unlocking RTC...");

    /* RTC write-protection unlock sequence. */
    if (rtc_write(MT6357_RTC_PROT, 0x586A) != POWER_SUCCESS)
        goto error;

    if (rtc_write(MT6357_RTC_PROT, 0x9136) != POWER_SUCCESS)
        goto error;

    con_str("FASTBOOT", "Setting boot flag...");

    if (pwrap_read(MT6357_RTC_PDN1, &pdn1) != POWER_SUCCESS)
        goto error;

    pdn1 |= RTC_PDN1_FASTBOOT;

    if (rtc_write(MT6357_RTC_PDN1, pdn1) != POWER_SUCCESS)
        goto error;

    /* Verify the committed value. */
    if (pwrap_read(MT6357_RTC_PDN1, &pdn1) != POWER_SUCCESS)
        goto error;

    con_hex("PDN1", pdn1);
    
    con_str("FASTBOOT", "Rebooting...");
    power_reset();

error:
    con_str("FASTBOOT", "PWRAP/RTC error");
    return;
}

void power_off(void)
{
    uint16_t value;
    uint64_t frequency = watchdog_read_frequency();

    if (!frequency)
        frequency = 13000000ULL;

    con_str("POWER", "Preparing shutdown...");

    /* Unlock RTC write protection. */
    if (rtc_write(MT6357_RTC_PROT, 0x586A) != POWER_SUCCESS)
        goto error;

    if (rtc_write(MT6357_RTC_PROT, 0x9136) != POWER_SUCCESS)
        goto error;

    /* Disable automatic two-second reboot. */
    if (pwrap_read(MT6357_RTC_AL_SEC, &value) != POWER_SUCCESS)
        goto error;

    value &= ~(RTC_AL_SEC_2SEC_EN | RTC_AL_SEC_AUTO_PDN);

    if (rtc_write(MT6357_RTC_AL_SEC, value) != POWER_SUCCESS)
        goto error;

    /*
     * Pull RTC PWRBB low.
     * The stock MT6765 implementation conditionally adds CLR
     * when an RTC alarm or SPAR condition is present.
     *
     * We do not yet have those boot-status checks in this shim.
     */
    value = RTC_BBPU_KEY | RTC_BBPU_PWREN;

    if (rtc_write(MT6357_RTC_BBPU, value) != POWER_SUCCESS)
        goto error;

    /* Mask day-of-week alarm for low-power shutdown. */
    if (rtc_write(MT6357_RTC_AL_MASK,
                  RTC_AL_MASK_DOW) != POWER_SUCCESS)
        goto error;

    /* Reload RTC state. */
    if (pwrap_read(MT6357_RTC_BBPU, &value) != POWER_SUCCESS)
        goto error;

    value |= RTC_BBPU_KEY | RTC_BBPU_RELOAD;

    if (rtc_write(MT6357_RTC_BBPU, value) != POWER_SUCCESS)
        goto error;

    /*
     * Final operation:
     * Clear RG_PWRHOLD in MT6357 PPCCTL0.
     */
    if (pwrap_read(MT6357_PPCCTL0, &value) != POWER_SUCCESS)
        goto error;

    value &= ~PMIC_RG_PWRHOLD;

    __asm__ volatile("dsb sy" ::: "memory");

    if (pwrap_write(MT6357_PPCCTL0, value) != POWER_SUCCESS)
        goto error;

    __asm__ volatile("dsb sy" ::: "memory");

    for (;;)
        __asm__ volatile("wfi");

error:
    con_str("POWER", "Shutdown failed");
}
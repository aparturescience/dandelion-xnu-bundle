#pragma once

#include <stdint.h>

#define POWER_SUCCESS       0
#define POWER_ERROR_PMIC   -1
#define POWER_ERROR_POLL   -2

void power_init(void);


int volume_up_button_pressed(void);
int volume_down_button_pressed(void);
/*
 * Returns:
 *   1  - power button pressed
 *   0  - power button released
 *  <0  - communication error
 */
int power_button_pressed(void);
/* Does not return. */
void power_reset(void);
void power_reboot_fastboot(void);
void power_off(void);
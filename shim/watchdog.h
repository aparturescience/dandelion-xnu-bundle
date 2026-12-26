#pragma once

#include <stdint.h>

void watchdog_init(void);
void watchdog_service(void);
int watchdog_disable(void);

uint64_t watchdog_read_counter(void);
uint64_t watchdog_read_frequency(void);

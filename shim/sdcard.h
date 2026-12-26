#pragma once

#include "emm.h"

int sdcard_init(void);
int sdcard_is_inserted(void);
int sdcard_is_ready(void);
int sdcard_get_info(struct mmc_info *info);
int sdcard_read(uint64_t lba, uint32_t count, void *buffer);
int sdcard_write(uint64_t lba, uint32_t count, const void *buffer);

#define sdcard_read_sectors  sdcard_read
#define sdcard_write_sectors sdcard_write

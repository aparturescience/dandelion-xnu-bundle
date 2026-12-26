/* Redmi 9C / MT6765 removable microSD API. See emm.c for the shared MSDC core. */
#include "sdcard.h"

int sdcard_init(void)
{
    return msdc_sd_init_internal();
}

int sdcard_is_inserted(void)
{
    return msdc_sd_is_inserted_internal();
}

int sdcard_is_ready(void)
{
    struct mmc_info info;
    return msdc_sd_get_info_internal(&info) == MMC_OK;
}

int sdcard_get_info(struct mmc_info *info)
{
    return msdc_sd_get_info_internal(info);
}

int sdcard_read(uint64_t lba, uint32_t count, void *buffer)
{
    return msdc_sd_read_internal(lba, count, buffer);
}

int sdcard_write(uint64_t lba, uint32_t count, const void *buffer)
{
    return msdc_sd_write_internal(lba, count, buffer);
}

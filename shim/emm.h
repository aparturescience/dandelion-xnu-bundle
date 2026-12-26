#pragma once

#include <stdint.h>

#define MMC_SECTOR_SIZE 512u

#define MMC_CARD_NONE 0u
#define MMC_CARD_EMMC 1u
#define MMC_CARD_SD   2u

/* Error codes returned by the bare-metal storage drivers. */
#define MMC_OK                0
#define MMC_ERR_INVALID      -1
#define MMC_ERR_NO_DEVICE    -2
#define MMC_ERR_TIMEOUT      -3
#define MMC_ERR_CRC          -4
#define MMC_ERR_IO           -5
#define MMC_ERR_NOT_READY    -6
#define MMC_ERR_RANGE        -7
#define MMC_ERR_POWER        -8
#define MMC_ERR_UNSUPPORTED  -9
#define MMC_ERR_WRITE_PROTECT -10

struct mmc_info {
    uint64_t sectors;             /* Number of 512-byte logical sectors. */
    uint64_t capacity_bytes;
    uint32_t sector_size;
    uint32_t ocr;
    uint32_t ext_csd_sector_count;
    uint32_t cid[4];              /* R2 response, most-significant word first. */
    uint32_t csd[4];              /* R2 response, most-significant word first. */
    uint16_t rca;
    uint8_t card_type;
    uint8_t high_capacity;         /* Block-addressed (not byte-addressed). */
    uint8_t bus_width;             /* Active bus width. Current shim driver uses 1. */
    uint8_t ready;
};

/* Internal shared-controller entry points used by sdcard.c. */
int msdc_sd_init_internal(void);
int msdc_sd_is_inserted_internal(void);
int msdc_sd_get_info_internal(struct mmc_info *info);
int msdc_sd_read_internal(uint64_t lba, uint32_t count, void *buffer);
int msdc_sd_write_internal(uint64_t lba, uint32_t count, const void *buffer);

int emmc_init(void);
int emmc_is_ready(void);
int emmc_get_info(struct mmc_info *info);
int emmc_read(uint64_t lba, uint32_t count, void *buffer);
int emmc_write(uint64_t lba, uint32_t count, const void *buffer);

/* More explicit aliases, useful at call sites that handle sector numbers. */
#define emmc_read_sectors  emmc_read
#define emmc_write_sectors emmc_write

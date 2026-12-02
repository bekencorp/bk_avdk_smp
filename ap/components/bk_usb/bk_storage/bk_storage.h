#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Device-side USB MSC gadget: enumerate the configured storage backend
 * (bk_storage_sdmmc.c / bk_storage_qspiflash.c) as a mass-storage device. */
int msc_storage_init(void);
int msc_storage_deinit(void);

/* Storage backend sector accessors (one per medium). */
void usbd_msc_get_cap_qspiflash(uint8_t busid, uint8_t lun, uint32_t *block_num, uint32_t *block_size);
int usbd_msc_sector_read_qspiflash(uint8_t busid, uint8_t lun, uint32_t sector, uint8_t *buffer, uint32_t length);
int usbd_msc_sector_write_qspiflash(uint8_t busid, uint8_t lun, uint32_t sector, uint8_t *buffer, uint32_t length);

void usbd_msc_get_cap_sdmmc(uint8_t busid, uint8_t lun, uint32_t *block_num, uint32_t *block_size);
int usbd_msc_sector_read_sdmmc(uint8_t busid, uint8_t lun, uint32_t sector, uint8_t *buffer, uint32_t length);
int usbd_msc_sector_write_sdmmc(uint8_t busid, uint8_t lun, uint32_t sector, uint8_t *buffer, uint32_t length);

#ifdef __cplusplus
}
#endif

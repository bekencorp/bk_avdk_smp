#include <common/bk_err.h>
#include "usbd_core.h"
#include "usbd_msc.h"

extern uint32_t bk_sd_card_get_card_size(void);
extern bk_err_t bk_sd_card_read_blocks(uint8_t *data, uint32_t block_addr, uint32_t block_num);
extern bk_err_t bk_sd_card_write_blocks(const uint8_t *data, uint32_t block_addr, uint32_t block_num);

#if CONFIG_USB_DEVICE && CONFIG_USBD_MSC

void usbd_msc_get_cap_sdmmc(uint8_t busid, uint8_t lun, uint32_t *block_num, uint32_t *block_size)
{
	(void)busid;
	(void)lun;
	*block_num = bk_sd_card_get_card_size();
	*block_size = 512;
}

int usbd_msc_sector_read_sdmmc(uint8_t busid, uint8_t lun, uint32_t sector, uint8_t *buffer, uint32_t length)
{
	(void)busid;
	(void)lun;
	return bk_sd_card_read_blocks(buffer, sector, length / 512);
}

int usbd_msc_sector_write_sdmmc(uint8_t busid, uint8_t lun, uint32_t sector, uint8_t *buffer, uint32_t length)
{
	(void)busid;
	(void)lun;
	return bk_sd_card_write_blocks(buffer, sector, length / 512);
}

#endif /* CONFIG_USB_DEVICE && CONFIG_USBD_MSC */

#include "usbd_core.h"
#include "usbd_msc.h"

#if CONFIG_USB_DEVICE && CONFIG_USBD_MSC

#include <driver/nand_ftl.h>

#define BK_STORAGE_NAND_QSPI_ID   QSPI_ID_0

void usbd_msc_get_cap_qspiflash(uint8_t busid, uint8_t lun, uint32_t *block_num, uint32_t *block_size)
{
	(void)busid;
	(void)lun;
	if (!bk_nand_ftl_is_inited(BK_STORAGE_NAND_QSPI_ID)) {
		(void)bk_nand_ftl_init(BK_STORAGE_NAND_QSPI_ID);
	}
	*block_num = bk_nand_ftl_sector_count(BK_STORAGE_NAND_QSPI_ID);
	*block_size = bk_nand_ftl_sector_size(BK_STORAGE_NAND_QSPI_ID);
}

int usbd_msc_sector_read_qspiflash(uint8_t busid, uint8_t lun, uint32_t sector, uint8_t *buffer, uint32_t length)
{
	(void)busid;
	(void)lun;
	return (bk_nand_ftl_read(BK_STORAGE_NAND_QSPI_ID, sector, buffer,
				 length / BK_NAND_FTL_SECTOR_SIZE) == BK_OK) ? 0 : -1;
}

int usbd_msc_sector_write_qspiflash(uint8_t busid, uint8_t lun, uint32_t sector, uint8_t *buffer, uint32_t length)
{
	int ret;
	(void)busid;
	(void)lun;
	ret = (bk_nand_ftl_write(BK_STORAGE_NAND_QSPI_ID, sector, buffer,
				 length / BK_NAND_FTL_SECTOR_SIZE) == BK_OK) ? 0 : -1;
	/* Keep host-visible writes durable; the FTL sync is cheap when clean. */
	(void)bk_nand_ftl_sync(BK_STORAGE_NAND_QSPI_ID);
	return ret;
}

#endif /* CONFIG_USB_DEVICE && CONFIG_USBD_MSC */

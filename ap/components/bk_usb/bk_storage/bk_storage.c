#include "bk_storage.h"

#include <soc/soc.h>
#include <common/bk_err.h>

#if CONFIG_USB_HOST
#include "usbh_core.h"
#include "usbh_msc.h"
#endif
#if CONFIG_USB_DEVICE
#include "usbd_core.h"
#include "usbd_msc.h"
#endif

#define BK_CHERRYUSB_BUS_ID 0

#define BK_STORAGE_MSC_IN_EP      0x81
#define BK_STORAGE_MSC_OUT_EP     0x02
#define BK_STORAGE_USBD_VID       0x0000
#define BK_STORAGE_USBD_PID       0x0000
#define BK_STORAGE_USBD_MAX_POWER 100

#ifdef CONFIG_USB_HS
#define BK_STORAGE_MSC_MAX_MPS 512
#else
#define BK_STORAGE_MSC_MAX_MPS 64
#endif

#if CONFIG_USB_HOST && CONFIG_USBH_MSC
static struct usbh_msc *s_bk_storage_msc;
static uint8_t s_bk_storage_msc_ready;

void usbh_msc_run(struct usbh_msc *msc_class)
{
	/* v1.6 usbh_msc_connect() only does GET_MAX_LUN and defers the SCSI
	 * INQUIRY / READ_CAPACITY to the application hook. Run it here so the
	 * adapter exposes a valid capacity. */
	int ret = usbh_msc_scsi_init(msc_class);
	if (ret < 0) {
		USB_LOG_ERR("[bk_storage] MSC scsi_init failed: %d\r\n", ret);
		s_bk_storage_msc = NULL;
		s_bk_storage_msc_ready = 0;
		return;
	}

	USB_LOG_INFO("[bk_storage] MSC host media ready: %u blocks x %u bytes\r\n",
		(unsigned int)msc_class->blocknum, (unsigned int)msc_class->blocksize);
	s_bk_storage_msc = msc_class;
	s_bk_storage_msc_ready = 1;
}

void usbh_msc_stop(struct usbh_msc *msc_class)
{
	if (s_bk_storage_msc == msc_class) {
		s_bk_storage_msc = NULL;
		s_bk_storage_msc_ready = 0;
	}
}

uint8_t usbh_ms_media_get_status(void)
{
	return s_bk_storage_msc_ready;
}

int usbh_device_write(uint32_t first_block, const uint8_t *dest, uint32_t block_num)
{
	return s_bk_storage_msc ? usbh_msc_scsi_write10(s_bk_storage_msc, first_block, dest, block_num) : BK_FAIL;
}

int usbh_device_read(uint32_t first_block, const uint8_t *dest, uint32_t block_num)
{
	return s_bk_storage_msc ? usbh_msc_scsi_read10(s_bk_storage_msc, first_block, dest, block_num) : BK_FAIL;
}

void usbh_msc_register(void)
{
}
#endif

#if CONFIG_USB_DEVICE && CONFIG_USBD_MSC
static struct usbd_interface s_bk_storage_msc_intf;
static uint8_t s_bk_storage_msc_inited;

static const uint8_t s_bk_storage_device_descriptor[] = {
	USB_DEVICE_DESCRIPTOR_INIT(USB_2_0, 0x00, 0x00, 0x00,
		BK_STORAGE_USBD_VID, BK_STORAGE_USBD_PID, 0x0200, 0x01)
};

static const uint8_t s_bk_storage_config_descriptor[] = {
	USB_CONFIG_DESCRIPTOR_INIT(9 + MSC_DESCRIPTOR_LEN, 0x01, 0x01,
		USB_CONFIG_BUS_POWERED, BK_STORAGE_USBD_MAX_POWER),
	MSC_DESCRIPTOR_INIT(0x00, BK_STORAGE_MSC_OUT_EP, BK_STORAGE_MSC_IN_EP, BK_STORAGE_MSC_MAX_MPS, 0x02)
};

static const uint8_t s_bk_storage_device_quality_descriptor[] = {
	0x0a, USB_DESCRIPTOR_TYPE_DEVICE_QUALIFIER, 0x00, 0x02,
	0x00, 0x00, 0x00, 0x40, 0x00, 0x00,
};

static const char *s_bk_storage_string_descriptors[] = {
	(const char[]){ 0x09, 0x04 },
	"Beken-USB",
	"Beken-USB MSC DEMO",
	"2022123456",
};

static const uint8_t *bk_storage_device_descriptor_callback(uint8_t speed)
{
	(void)speed;
	return s_bk_storage_device_descriptor;
}

static const uint8_t *bk_storage_config_descriptor_callback(uint8_t speed)
{
	(void)speed;
	return s_bk_storage_config_descriptor;
}

static const uint8_t *bk_storage_device_quality_descriptor_callback(uint8_t speed)
{
	(void)speed;
	return s_bk_storage_device_quality_descriptor;
}

static const char *bk_storage_string_descriptor_callback(uint8_t speed, uint8_t index)
{
	(void)speed;
	if (index >= (sizeof(s_bk_storage_string_descriptors) / sizeof(s_bk_storage_string_descriptors[0]))) {
		return NULL;
	}
	return s_bk_storage_string_descriptors[index];
}

static const struct usb_descriptor s_bk_storage_msc_descriptor = {
	.device_descriptor_callback = bk_storage_device_descriptor_callback,
	.config_descriptor_callback = bk_storage_config_descriptor_callback,
	.device_quality_descriptor_callback = bk_storage_device_quality_descriptor_callback,
	.string_descriptor_callback = bk_storage_string_descriptor_callback,
};

static void bk_storage_usbd_event_handler(uint8_t busid, uint8_t event)
{
	(void)busid;
	(void)event;
}

int msc_storage_init(void)
{
	if (s_bk_storage_msc_inited) {
		USB_LOG_INFO("[bk_storage] device MSC already initialized\r\n");
		return 0;
	}

	USB_LOG_INFO("[bk_storage] initializing device MSC adapter\r\n");
	usbd_desc_register(BK_CHERRYUSB_BUS_ID, &s_bk_storage_msc_descriptor);
	usbd_add_interface(BK_CHERRYUSB_BUS_ID,
		usbd_msc_init_intf(BK_CHERRYUSB_BUS_ID, &s_bk_storage_msc_intf, BK_STORAGE_MSC_OUT_EP, BK_STORAGE_MSC_IN_EP));
	s_bk_storage_msc_inited = 1;

	return (usbd_initialize(BK_CHERRYUSB_BUS_ID, SOC_USB_HS_BASE, bk_storage_usbd_event_handler) == 0) ? 0 : BK_FAIL;
}

int msc_storage_deinit(void)
{
	if (!s_bk_storage_msc_inited) {
		return 0;
	}

	s_bk_storage_msc_inited = 0;
	return (usbd_deinitialize(BK_CHERRYUSB_BUS_ID) == 0) ? 0 : BK_FAIL;
}

void usbd_msc_get_cap(uint8_t busid, uint8_t lun, uint32_t *block_num, uint32_t *block_size)
{
#if CONFIG_USBD_MSC_STORAGE_QSPI_NAND
	usbd_msc_get_cap_qspiflash(busid, lun, block_num, block_size);
#else
	usbd_msc_get_cap_sdmmc(busid, lun, block_num, block_size);
#endif
}

int usbd_msc_sector_read(uint8_t busid, uint8_t lun, uint32_t sector, uint8_t *buffer, uint32_t length)
{
#if CONFIG_USBD_MSC_STORAGE_QSPI_NAND
	return usbd_msc_sector_read_qspiflash(busid, lun, sector, buffer, length);
#else
	return usbd_msc_sector_read_sdmmc(busid, lun, sector, buffer, length);
#endif
}

int usbd_msc_sector_write(uint8_t busid, uint8_t lun, uint32_t sector, uint8_t *buffer, uint32_t length)
{
#if CONFIG_USBD_MSC_STORAGE_QSPI_NAND
	return usbd_msc_sector_write_qspiflash(busid, lun, sector, buffer, length);
#else
	return usbd_msc_sector_write_sdmmc(busid, lun, sector, buffer, length);
#endif
}
#endif

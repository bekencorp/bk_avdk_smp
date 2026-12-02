#include "bk_cherryusb_adapter.h"

#include <soc/soc.h>

#if CONFIG_USB_HOST
#include "usbh_core.h"
#endif
#if CONFIG_USB_DEVICE
#include "usbd_core.h"
#endif

#define BK_CHERRYUSB_BUS_ID 0

#if CONFIG_USB_FS_HOST
/* Dual-IP: bus 0 = HS IP (SOC_USB_HS_BASE), bus 1 = FS IP (SOC_USB_FS_BASE). */
#define BK_CHERRYUSB_FS_BUS_ID 1
#endif

void bk_cherryusb_register_host_classes(void)
{
	/* CherryUSB v1.6 host classes are registered through CLASS_INFO_DEFINE. */
}

void bk_cherryusb_register_device_classes(void)
{
}

bk_err_t bk_cherryusb_host_open(void)
{
#if CONFIG_USB_HOST
	return (usbh_initialize(BK_CHERRYUSB_BUS_ID, SOC_USB_HS_BASE, NULL) == 0) ? BK_OK : BK_FAIL;
#else
	return BK_FAIL;
#endif
}

bk_err_t bk_cherryusb_host_close(void)
{
#if CONFIG_USB_HOST
	return (usbh_deinitialize(BK_CHERRYUSB_BUS_ID) == 0) ? BK_OK : BK_FAIL;
#else
	return BK_FAIL;
#endif
}

#if CONFIG_USB_FS_HOST
bk_err_t bk_cherryusb_fs_host_open(void)
{
	/* FS/LS IP (compact FDRC) on bus 1; low-level power/clock/analog and
	 * the wrapper bring-up happen inside the FS port's usb_hc_init(). */
	return (usbh_initialize(BK_CHERRYUSB_FS_BUS_ID, SOC_USB_FS_BASE, NULL) == 0) ? BK_OK : BK_FAIL;
}

bk_err_t bk_cherryusb_fs_host_close(void)
{
	return (usbh_deinitialize(BK_CHERRYUSB_FS_BUS_ID) == 0) ? BK_OK : BK_FAIL;
}
#endif /* CONFIG_USB_FS_HOST */

bk_err_t bk_cherryusb_device_open(void)
{
#if CONFIG_USB_DEVICE
	return (usbd_initialize(BK_CHERRYUSB_BUS_ID, SOC_USB_HS_BASE, NULL) == 0) ? BK_OK : BK_FAIL;
#else
	return BK_FAIL;
#endif
}

bk_err_t bk_cherryusb_device_close(void)
{
#if CONFIG_USB_DEVICE
	return (usbd_deinitialize(BK_CHERRYUSB_BUS_ID) == 0) ? BK_OK : BK_FAIL;
#else
	return BK_FAIL;
#endif
}

#if CONFIG_USB_DEVICE
/* BK-specific DCD primitive: toggle the MUSB soft-connect (D+ pull-up).
 * Implemented by the beken_musb device port (usb_dc_beken_musb_mhdrc.c). */
extern void usbd_soft_connect(uint8_t busid, uint8_t connect);
#endif

bk_err_t bk_cherryusb_device_connect(void)
{
#if CONFIG_USB_DEVICE
	usbd_soft_connect(BK_CHERRYUSB_BUS_ID, 1u);
	return BK_OK;
#else
	return BK_FAIL;
#endif
}

bk_err_t bk_cherryusb_device_disconnect(void)
{
#if CONFIG_USB_DEVICE
	usbd_soft_connect(BK_CHERRYUSB_BUS_ID, 0u);
	return BK_OK;
#else
	return BK_FAIL;
#endif
}

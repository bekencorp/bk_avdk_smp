/**
 * @file lv_port_disp.h
 *
 */

#pragma once


#ifdef __cplusplus
extern "C" {
#endif

#include "lv_vendor.h"

/*********************
 *      INCLUDES
 *********************/
#include "lvgl.h"

/*********************
 *      DEFINES
 *********************/

/**********************
 *      TYPEDEFS
 **********************/

/* User supplied flush handler. When registered it fully replaces the built-in
 * partial/direct/full flush processing: the callback receives the raw rendered
 * area and is responsible for consuming it. lv_display_flush_ready() is still
 * called by the port right after the callback returns. */
typedef void (*lv_port_disp_user_flush_cb_t)(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map);

/**********************
 * GLOBAL PROTOTYPES
 **********************/
/* Initialize low level display driver */
void bk_lv_port_disp_init(lv_vnd_data_t *vnd_data);

/* Override the default disp_flush() processing. Must be called before
 * lv_vendor_init(). Pass NULL to restore the default behaviour. */
void lv_port_disp_set_user_flush_cb(lv_port_disp_user_flush_cb_t cb);

/* Force the LVGL display color format (e.g. LV_COLOR_FORMAT_ARGB8888 for a
 * transparent UI layer). Must be called before lv_vendor_init(). Pass
 * LV_COLOR_FORMAT_UNKNOWN to keep the port default. */
void lv_port_disp_set_color_format(lv_color_format_t cf);

void lv_port_disp_deinit(lv_vnd_data_t *vnd_data);

/* Enable updating the screen (the flushing process) when disp_flush() is called by LVGL
 */
void disp_enable_update(void);

/* Disable updating the screen (the flushing process) when disp_flush() is called by LVGL
 */
void disp_disable_update(void);

/**********************
 *      MACROS
 **********************/

#ifdef __cplusplus
} /*extern "C"*/
#endif

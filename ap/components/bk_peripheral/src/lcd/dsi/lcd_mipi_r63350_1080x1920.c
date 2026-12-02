// Copyright 2020-2021 Beken
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/**
 * @file lcd_mipi_r63350_1080x1920.c
 * @brief R63350 MIPI DSI Panel Driver (BOE BS055FHE-N30, 1080x1920)
 *
 * Panel timing from the vendor init code:
 *   VS=2, VBP=6, VFP=8, HS=8, HBP=80, HFP=80
 * 4 data lanes, 24bpp.
 *
 * Note: DISPON (0x29) / SLPOUT (0x11) are sent as true DCS packets
 * (dcs = true). This IC ignores them when they arrive as generic packets
 * (RDPM 0x0A stayed 0x08 and the panel stayed dark).
 */

#include <components/bk_lcd_panel.h>
#include <driver/mipi_dsi_types.h>
#include <common/avdk_pixel_types.h>

#if CONFIG_LCD_R63350_MIPI_1080x1920

static const lcd_mipi_init_cmd_t r63350_mipi_1080x1920_init_cmds[] = {
    {0xB0, (const uint8_t []){0x04}, 1},
    {0xD6, (const uint8_t []){0x01}, 1},
    {0xB3, (const uint8_t []){0x14,0x00,0x00,0x00,0x00,0x00}, 6},
    {0xB4, (const uint8_t []){0x0C,0x00}, 2},
    {0xB6, (const uint8_t []){0x4B,0xDB,0x00}, 3},
    /* 正扫 (normal scan) Gamma */
    {0xC1, (const uint8_t []){0x04,0x60,0x00,0x3F,0x98,0xF3,0xC7,0x2F,0xFF,0xFF,0xFF,0x5D,0x63,0xAC,0xB9,0xFF,0xFF,0xFF,0xE4,0x8B,
                             0x7F,0x0C,0xF8,0x00,0x00,0x00,0x00,0x00,0x6B,0x11,0x02,0x21,0x00,0x01,0x11}, 35},
    {0xC2, (const uint8_t []){0x31,0xF7,0x80,0x08,0x08,0x00,0x00,0x08}, 8},
    {0xC4, (const uint8_t []){0x70,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x06}, 11},
    {0xC6, (const uint8_t []){0xC8,0x01,0x76,0x06,0x6A,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x0A,0x1C,0x07,
                             0xC8}, 21},
    /* GAMMA 2.2, then GAMMA 2.5 (vendor sends both; 2.5 wins, kept in order) */
    {0xC7, (const uint8_t []){0x02,0x0E,0x17,0x22,0x31,0x41,0x49,0x58,0x3C,0x45,0x52,0x61,0x6A,0x71,0x7C,
                             0x02,0x0E,0x17,0x22,0x31,0x41,0x49,0x58,0x3C,0x45,0x52,0x61,0x6A,0x71,0x7C}, 30},
    {0xC7, (const uint8_t []){0x02,0x10,0x19,0x24,0x34,0x43,0x4C,0x5B,0x40,0x4A,0x58,0x66,0x6F,0x75,0x7C,
                             0x02,0x10,0x19,0x24,0x34,0x43,0x4C,0x5B,0x40,0x4A,0x58,0x66,0x6F,0x75,0x7C}, 30},
    {0xCB, (const uint8_t []){0xFF,0xFF,0xFF,0xFF,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xE0,0x00,0x00}, 15},
    {0xCC, (const uint8_t []){0x0E}, 1},
    {0xD0, (const uint8_t []){0x11,0x00,0x00,0x54,0xD4,0x40,0x19,0x19,0x09,0x00}, 10},
    /* ANX6585 / NT50198 */
    {0xD1, (const uint8_t []){0x04,0x48,0x06,0x0D}, 4},
    {0xD3, (const uint8_t []){0x1B,0x33,0xBB,0xBB,0xB3,0x33,0x33,0x33,0x33,0x00,0x01,0x00,0x00,0xD8,0xA0,0x08,0x4C,0x4C,0x33,0x33,
                             0x72,0x12,0x8A,0x57,0x3D,0xBC}, 26},
    {0xD5, (const uint8_t []){0x06,0x00,0x00,0x01,0x2B,0x01,0x2B}, 7},
    {0xDE, (const uint8_t []){0x00}, 1},   /* 自测模式关闭 */

    {0x00, (const uint8_t []){10}, 0xFF},
    /* Standard DCS commands: this IC ignores them as generic packets.
     * Vendor order first (DISPON -> SLPOUT). */
    {0x29, NULL, 0, true},
    {0x00, (const uint8_t []){20}, 0xFF},
    {0x11, NULL, 0, true},
    {0x00, (const uint8_t []){120}, 0xFF},
    {0x00, NULL, 0}   /* End marker */
};

/* Power-down: DISPOFF -> (>=1 frame) -> SLPIN -> charge-pump discharge. */
static const lcd_mipi_init_cmd_t r63350_mipi_1080x1920_off_cmds[] = {
    {0x28, NULL, 0, true},
    {0x00, (const uint8_t []){20},  0xFF},
    {0x10, NULL, 0, true},
    {0x00, (const uint8_t []){120}, 0xFF},
    {0x00, NULL, 0}   /* End marker */
};

/* BFh is the only register this IC answers on a DCS read; it returns
 * 02 3C 33 50 00, so the first three bytes form the ID 0x023C33.
 * RDDID (04h), A1h and DAh-DCh read back 0 on both page 4 (vendor default)
 * and page 0 (after B0=0x00), so they cannot be used here. */
static const uint8_t r63350_mipi_1080x1920_read_id_regs[] = {0xBF, 0};

const bk_display_dsi_panel_t lcd_device_r63350_mipi_1080x1920 = {
    .id = 0x633500,
    .name = "r63350_mipi_1080x1920",
    .n_lanes = DSI_ACTIVE_LANES_4,
    .fps = 36,
    .timing = {
        .h_size = PIXEL_1080,
        .v_size = PIXEL_1920,
        .hsync_pulse_width = 8,
        .hsync_back_porch = 80,
        .hsync_front_porch = 80,
        .vsync_pulse_width = 2,
        .vsync_back_porch = 6,
        .vsync_front_porch = 8,
    },
    .init_cmds = r63350_mipi_1080x1920_init_cmds,
    .off_cmds = r63350_mipi_1080x1920_off_cmds,
    .read_id_regs = r63350_mipi_1080x1920_read_id_regs,
    .read_id_bytes = 3,
    .reset_timing = {
        .idle_ms = 100,
        .active_ms = 100,
        .release_ms = 100,
    },
    .reset_active_level = false,
    .reset = bk_lcd_mipi_default_reset,
    .init  = bk_lcd_mipi_default_init,
    .off   = bk_lcd_mipi_default_off,
};

BK_LCD_PANEL_DEVICE_SECTION(lcd_device_r63350_mipi_1080x1920,
                            "r63350_mipi_1080x1920",
                            BK_LCD_PANEL_BUS_DSI);
#endif

// MIPI-DSI bus backend.
//
// Implements ::bk_display_bus_ctlr_t on top of the driver-layer
// mipi_dsi primitives. bk_display_dsi_bus_new() performs the full
// bring-up: MIPI sub-domain power vote, SoC D-PHY analog rail vote,
// mipi_dsi_init(). The DCS generic-write / read primitives are wired
// directly onto bus->ops.tx_param / rx_param - no separate panel-IO
// object is needed because the DSI host owns a single command channel.

#include <os/os.h>
#include <os/mem.h>
#include <avdk_check.h>
#include <common/bk_err.h>
#include <components/log.h>
#include <components/bk_display.h>
#include <driver/mipi_dsi.h>
#include <modules/pm.h>

#include "display_dsi_bus_vn_ctlr.h"

#define TAG "bk_dis_bus"

#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)
#define LOGD(...) BK_LOGD(TAG, ##__VA_ARGS__)

/*
 * BK7259 MIPI D-PHY analog domain power.
 *
 * The D-PHY analog block on this SoC is fed by two PMU AUXLDO rails
 * (2.8V + 3V) routed internally; they are chip-fixed, board-invariant
 * and never exposed to applications. Board-level rails such as panel
 * VDDIO and backlight supplies belong to the application/board layer
 * (e.g. doorbell's app_display.c), not to this SoC-internal helper.
 *
 * Kept as file-static helpers (rather than inlined four times) so the
 * delete() / error rollback paths read the same vote symmetrically.
 */
static void dsi_phy_analog_power_on(void)
{
    pm_auxldo_ctrl_cfg_t cfg;

    cfg = (pm_auxldo_ctrl_cfg_t){0};
    cfg.ldo   = AUXLDOS_SEL_2P8V;
    cfg.out   = PM_AUXLDO_2P8V_OUT_2P8V;
    cfg.user  = PM_AUXLDO_USER_DISPLAY;
    cfg.state = PM_AUXLDO_ENABLE;
    if (bk_pm_auxldo_ctrl_vote(&cfg) != BK_OK) {
        LOGE("dsi 2p8v ldo on err");
    }

    cfg = (pm_auxldo_ctrl_cfg_t){0};
    cfg.ldo   = AUXLDOS_SEL_3V;
    cfg.out   = PM_AUXLDO_3V_OUT_2P8V;
    cfg.user  = PM_AUXLDO_USER_DISPLAY;
    cfg.state = PM_AUXLDO_ENABLE;
    if (bk_pm_auxldo_ctrl_vote(&cfg) != BK_OK) {
        LOGE("dsi 3v ldo on err");
    }
}

static void dsi_phy_analog_power_off(void)
{
    pm_auxldo_ctrl_cfg_t cfg;

    cfg = (pm_auxldo_ctrl_cfg_t){0};
    cfg.ldo   = AUXLDOS_SEL_2P8V;
    cfg.out   = PM_AUXLDO_2P8V_OUT_2P8V;
    cfg.user  = PM_AUXLDO_USER_DISPLAY;
    cfg.state = PM_AUXLDO_DISABLE;
    if (bk_pm_auxldo_ctrl_vote(&cfg) != BK_OK) {
        LOGW("dsi 2p8v ldo off err");
    }

    cfg = (pm_auxldo_ctrl_cfg_t){0};
    cfg.ldo   = AUXLDOS_SEL_3V;
    cfg.out   = PM_AUXLDO_3V_OUT_2P8V;
    cfg.user  = PM_AUXLDO_USER_DISPLAY;
    cfg.state = PM_AUXLDO_DISABLE;
    if (bk_pm_auxldo_ctrl_vote(&cfg) != BK_OK) {
        LOGW("dsi 3v ldo off err");
    }
}

/*
 * DCS command channel directly on the bus controller.
 *
 * The DSI host has a single hardware command channel, so there is no
 * need for per-instance command-channel state - the ops are stateless
 * thin wrappers around the driver-layer mipi_dsi_* primitives.
 * mipi_dsi_init/deinit() handles the real bring-up / tear-down.
 */
static bk_err_t dsi_tx_param(bk_display_bus_ctlr_t *controller, int lcd_cmd,
                             const void *param, uint16_t param_size)
{
    (void)controller;
    mipi_dsi_gen_write_dcs_command(lcd_cmd, param, (uint8_t)param_size);
    return BK_OK;
}

/* True DCS write (DT 0x05 / 0x15 / 0x39). Some panel ICs only decode
 * standard commands such as 0x11/0x29 when they arrive as DCS packets. */
static bk_err_t dsi_tx_dcs_param(bk_display_bus_ctlr_t *controller, int lcd_cmd,
                                 const void *param, uint16_t param_size)
{
    uint8_t cmd_data[param_size + 1];

    (void)controller;
    cmd_data[0] = (uint8_t)lcd_cmd;
    if (param != NULL && param_size != 0) {
        os_memcpy(cmd_data + 1, param, param_size);
    }

    mipi_dsi_dcs_write((uint8_t)(param_size + 1), cmd_data);
    return BK_OK;
}

static bk_err_t dsi_rx_param(bk_display_bus_ctlr_t *controller, int lcd_cmd,
                             void *param, uint16_t param_size)
{
    (void)controller;
    if (!mipi_dsi_dcs_read((uint8_t)lcd_cmd, (uint8_t)param_size, param)) {
        return BK_ERR_TIMEOUT;
    }
    return BK_OK;
}

static avdk_err_t bk_display_dsi_set_clock(bk_display_bus_ctlr_t *controller, bk_panel_clock_config_t *clock)
{
    AVDK_RETURN_ON_FALSE(controller, AVDK_ERR_INVAL, TAG, AVDK_ERR_INVAL_NULL_TEXT);
    AVDK_RETURN_ON_FALSE(clock, AVDK_ERR_INVAL, TAG, AVDK_ERR_INVAL_NULL_TEXT);

    dsi_bus_vn_ctlr_t *bus = __containerof(controller, dsi_bus_vn_ctlr_t, ops);
    AVDK_RETURN_ON_FALSE(bus, AVDK_ERR_INVAL, TAG, "bus is NULL");

    /* Feed the bus' currently-selected clk_src into mipi_dsi_clock_set();
     * the driver may downgrade it to SYSCLK on PHY PLL miss and writes
     * the actual choice back via the same field. Mirror that choice into
     * both the bus and the caller's clock_config so the panel handle and
     * the DPU mux end up synchronised. */
    bk_panel_clock_config_t dsi =
    {
        .n_lanes = clock->n_lanes,
        .fps = clock->fps,
        .clk_src = bus->dsi_clk_src,
        .timing = clock->timing,
    };

    AVDK_RETURN_ON_ERROR(mipi_dsi_clock_set(&dsi), (char *)TAG, "mipi dsi clock set err");

    bus->dsi_clk_src = dsi.clk_src;
    clock->clk_src   = dsi.clk_src;
    return AVDK_ERR_OK;
}

static avdk_err_t bk_display_dsi_set_clock_src(bk_display_bus_ctlr_t *controller, dpu_clk_src_t clk_src)
{
    AVDK_RETURN_ON_FALSE(controller, AVDK_ERR_INVAL, TAG, AVDK_ERR_INVAL_NULL_TEXT);
    dsi_bus_vn_ctlr_t *bus = __containerof(controller, dsi_bus_vn_ctlr_t, ops);
    bus->dsi_clk_src = clk_src;
    return AVDK_ERR_OK;
}

static avdk_err_t bk_display_dsi_bus_delete(bk_display_bus_ctlr_t *controller)
{
    AVDK_RETURN_ON_FALSE(controller, AVDK_ERR_INVAL, TAG, AVDK_ERR_INVAL_NULL_TEXT);
    dsi_bus_vn_ctlr_t *bus = __containerof(controller, dsi_bus_vn_ctlr_t, ops);
    AVDK_RETURN_ON_FALSE(bus, AVDK_ERR_INVAL, TAG, "bus is NULL");

    dsi_phy_analog_power_off();
    AVDK_RETURN_ON_ERROR(mipi_dsi_deinit(), (char *)TAG, "mipi dsi deinit err");
    bk_pm_module_vote_power_ctrl(PM_POWER_SUB_DOMAIN_MIPI_DSI, PM_POWER_MODULE_STATE_OFF);

    os_free(bus);
    return AVDK_ERR_OK;
}

avdk_err_t bk_display_dsi_bus_new(bk_display_bus_handle_t *handle, bk_display_dsi_bus_config_t *config)
{
    AVDK_RETURN_ON_FALSE(handle, AVDK_ERR_INVAL, TAG, AVDK_ERR_INVAL_NULL_TEXT);

    dsi_bus_vn_ctlr_t *bus = os_malloc(sizeof(dsi_bus_vn_ctlr_t));
    AVDK_RETURN_ON_FALSE(bus, AVDK_ERR_NOMEM, TAG, AVDK_ERR_NOMEM_TEXT);

    os_memset(bus, 0, sizeof(dsi_bus_vn_ctlr_t));
    (void)config;  /* reserved for future per-board options */
    /* Default to DPHY_DPLL; applications may override via
     * bk_display_bus_set_clock_src() before bk_lcd_mipi_panel_new(). */
    bus->dsi_clk_src = DPU_CLK_SRC_DPHY_DPLL;

    bus->ops.set_clock = bk_display_dsi_set_clock;
    bus->ops.set_clock_src = bk_display_dsi_set_clock_src;
    bus->ops.delete = bk_display_dsi_bus_delete;
    bus->ops.tx_param = dsi_tx_param;
    bus->ops.tx_dcs_param = dsi_tx_dcs_param;
    bus->ops.rx_param = dsi_rx_param;

    bk_pm_module_vote_power_ctrl(PM_POWER_SUB_DOMAIN_MIPI_DSI, PM_POWER_MODULE_STATE_ON);
    dsi_phy_analog_power_on();

    if (mipi_dsi_init() != BK_OK) {
        LOGE("mipi dsi init failed\n");
        dsi_phy_analog_power_off();
        bk_pm_module_vote_power_ctrl(PM_POWER_SUB_DOMAIN_MIPI_DSI, PM_POWER_MODULE_STATE_OFF);
        os_free(bus);
        return AVDK_ERR_GENERIC;
    }

    *handle = &(bus->ops);
    return AVDK_ERR_OK;
}

avdk_err_t bk_display_dsi_bus_ioctl(bk_display_bus_handle_t handle,
                                    bk_display_dsi_bus_ioctl_cmd_t cmd, void *arg)
{
    AVDK_RETURN_ON_FALSE(handle, AVDK_ERR_INVAL, TAG, AVDK_ERR_INVAL_NULL_TEXT);

    switch (cmd) {
    case BK_DISPLAY_DSI_BUS_IOCTL_SET_VIDEO_MODE:
        AVDK_RETURN_ON_FALSE(arg, AVDK_ERR_INVAL, TAG, "arg is NULL");
        /* 0 == VIDMODE (stream pixels), 1 == CMDMODE (exchange DCS). */
        mipi_dsi_video_mode_set(*(const bool *)arg);
        return AVDK_ERR_OK;
    default:
        return AVDK_ERR_UNSUPPORTED;
    }
}

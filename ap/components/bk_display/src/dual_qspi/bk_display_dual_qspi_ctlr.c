#include <stdint.h>
#include "bk_display_ctlr.h"
#include <driver/lcd_qspi.h>
#include <driver/pwr_clk.h>
#include <components/media_types.h>
#include <components/bk_display.h>

#define TAG "dual_qspi_ctlr"

#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)
#define LOGD(...) BK_LOGD(TAG, ##__VA_ARGS__)
#define LOGV(...) BK_LOGV(TAG, ##__VA_ARGS__)

static avdk_err_t dual_qspi_display_half_done(private_display_dual_qspi_ctlr_t *dual)
{
    if (++dual->halves_done == 2) {
        dual->halves_done = 0;
        return dual->orig_cb ? dual->orig_cb(dual->orig_frame) : AVDK_ERR_OK;
    }
    return AVDK_ERR_OK;
}

static avdk_err_t dual_qspi_display_lcd0_free_cb(void *frame)
{
    return dual_qspi_display_half_done(__containerof((frame_buffer_t *)frame, private_display_dual_qspi_ctlr_t, disp_buffer1));
}

static avdk_err_t dual_qspi_display_lcd1_free_cb(void *frame)
{
    return dual_qspi_display_half_done(__containerof((frame_buffer_t *)frame, private_display_dual_qspi_ctlr_t, disp_buffer2));
}

static avdk_err_t dual_qspi_display_ctlr_open(bk_display_ctlr_t *controller)
{
    private_display_dual_qspi_ctlr_t *dual_qspi_controller = __containerof(controller, private_display_dual_qspi_ctlr_t, ops);
    AVDK_RETURN_ON_FALSE(dual_qspi_controller, AVDK_ERR_INVAL, TAG, "control is NULL");

    bk_pm_module_vote_psram_ctrl(PM_POWER_PSRAM_MODULE_NAME_VIDP_LCD, PM_POWER_MODULE_STATE_ON);
    bk_pm_module_vote_cpu_freq(PM_DEV_ID_DISP, PM_CPU_FRQ_480M);

    bk_display_open(dual_qspi_controller->disp_handle0);
    bk_display_open(dual_qspi_controller->disp_handle1);

    return AVDK_ERR_OK;
}

static avdk_err_t dual_qspi_display_ctlr_close(bk_display_ctlr_t *controller)
{
    private_display_dual_qspi_ctlr_t *dual_qspi_controller = __containerof(controller, private_display_dual_qspi_ctlr_t, ops);
    AVDK_RETURN_ON_FALSE(dual_qspi_controller, AVDK_ERR_INVAL, TAG, "control is NULL");

    bk_display_close(dual_qspi_controller->disp_handle0);
    bk_display_close(dual_qspi_controller->disp_handle1);

    bk_pm_module_vote_cpu_freq(PM_DEV_ID_DISP, PM_CPU_FRQ_DEFAULT);
    bk_pm_module_vote_psram_ctrl(PM_POWER_PSRAM_MODULE_NAME_VIDP_LCD, PM_POWER_MODULE_STATE_OFF);

    return AVDK_ERR_OK;
}

static avdk_err_t dual_qspi_display_ctlr_delete(bk_display_ctlr_t *controller)
{
    private_display_dual_qspi_ctlr_t *dual_qspi_controller = __containerof(controller, private_display_dual_qspi_ctlr_t, ops);
    AVDK_RETURN_ON_FALSE(dual_qspi_controller, AVDK_ERR_INVAL, TAG, "control is NULL");

    bk_display_delete(dual_qspi_controller->disp_handle0);
    bk_display_delete(dual_qspi_controller->disp_handle1);

    os_free(dual_qspi_controller);

    return AVDK_ERR_OK;
}

static avdk_err_t dual_qspi_display_ctlr_flush(bk_display_ctlr_t *controller, frame_buffer_t *frame, bk_err_t (*free_t)(void *args))
{
    private_display_dual_qspi_ctlr_t *dual = __containerof(controller, private_display_dual_qspi_ctlr_t, ops);
    AVDK_RETURN_ON_FALSE(dual, AVDK_ERR_INVAL, TAG, "control is NULL");

    dual->disp_buffer1.frame = frame->frame;
    dual->disp_buffer1.size  = frame->size / 2;
    dual->disp_buffer2.frame = frame->frame + frame->size / 2;
    dual->disp_buffer2.size  = frame->size / 2;
    dual->orig_frame = frame;
    dual->orig_cb    = free_t;
    dual->halves_done = 0;

    bk_display_flush(dual->disp_handle0, &dual->disp_buffer1, dual_qspi_display_lcd0_free_cb);
    bk_display_flush(dual->disp_handle1, &dual->disp_buffer2, dual_qspi_display_lcd1_free_cb);

    return AVDK_ERR_OK;
}

static avdk_err_t dual_qspi_display_ctlr_ioctl(bk_display_ctlr_t *controller, uint32_t cmd, void *args)
{
    return AVDK_ERR_OK;
}

avdk_err_t bk_display_dual_qspi_ctlr_new(bk_display_ctlr_handle_t *handle, bk_display_dual_qspi_ctlr_config_t *config)
{
    AVDK_RETURN_ON_FALSE(config && handle, AVDK_ERR_INVAL, TAG, AVDK_ERR_INVAL_NULL_TEXT);

    private_display_dual_qspi_ctlr_t *controller = os_malloc(sizeof(private_display_dual_qspi_ctlr_t));
    AVDK_RETURN_ON_FALSE(controller, AVDK_ERR_NOMEM, TAG, AVDK_ERR_NOMEM_TEXT);
    os_memset(controller, 0, sizeof(private_display_dual_qspi_ctlr_t));

    os_memcpy(&controller->config, config, sizeof(bk_display_dual_qspi_ctlr_config_t));

    controller->ops.open = dual_qspi_display_ctlr_open;
    controller->ops.close = dual_qspi_display_ctlr_close;
    controller->ops.delete = dual_qspi_display_ctlr_delete;
    controller->ops.flush = dual_qspi_display_ctlr_flush;
    controller->ops.ioctl = dual_qspi_display_ctlr_ioctl;

    bk_display_qspi_ctlr_new(&controller->disp_handle0, &controller->config.lcd0_config);
    bk_display_qspi_ctlr_new(&controller->disp_handle1, &controller->config.lcd1_config);

    *handle = &(controller->ops);

    return AVDK_ERR_OK;
}


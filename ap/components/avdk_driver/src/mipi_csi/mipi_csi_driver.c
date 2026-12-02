#include <os/os.h>
#include <os/mem.h>
#include <driver/int.h>
#include <driver/int_types.h>
#include <driver/mipi_csi.h>
#include <driver/gpio.h>
#include <driver/gpio_types.h>
#include <soc/soc.h>
#include "gpio_driver.h"
#include "sys_driver.h"

#define TAG "mipi_csi"

#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)
#define LOGD(...) BK_LOGD(TAG, ##__VA_ARGS__)

#define BASEADDR_CSI            SOC_CSI_HOST_REG_BASE
#define BASEADDR_CSI_PHY        SOC_CSI_PHY_REG_BASE
#define BASEADDR_CSI_EXT        SOC_CSI_EXT_REG_BASE

#define CSI_PHY_CTL01_OFFSET                0x0c
#define CSI_PHY_CTL23_OFFSET                0x10
/* CSI_CTL01[31:16] is csi_ctl1, so csi_ctl1[14] maps to bit 30 of the 32-bit register. */
#define CSI_PHY_CTL1_DATA_LANE1_HSRX_VOFFCAL_EN (1U << (16 + 14))
#define CSI_PHY_CTL2_DATA_LANE0_HSRX_VOFFCAL_EN (1U << 5)

#define MIPI_CSI_DEFAULT_LANES  2

#define CSI_INT_ST_MAIN         0x0cU
#define CSI_INT_ST_PHY_FATAL    0xe0U
#define CSI_INT_MSK_PHY_FATAL   0xe4U
#define CSI_INT_ST_PKT_FATAL    0xf0U
#define CSI_INT_MSK_PKT_FATAL   0xf4U
#define CSI_INT_ST_IPI_FATAL    0x140U
#define CSI_INT_MSK_IPI_FATAL   0x144U
#define CSI_INT_ST_CRC_FRAME    0x2a0U
#define CSI_INT_MSK_CRC_FRAME   0x2a4U
#define CSI_INT_ST_PLD_CRC      0x2b0U
#define CSI_INT_MSK_PLD_CRC     0x2b4U
#define CSI_IPI_SOFTRSTN        0xa0U
#define CSI_PHY_STOPSTATE       0x4cU   /* bit0: phy_stopstatedata_0 (lane0 LP-11) */
#define CSI_STOPSTATE_D0        (1U << 0)

/* INT_ST_MAIN group bits: one bit per error group, read-clear at the group
 * status register (INT_ST_xxx). */
#define CSI_MAIN_PHY_FATAL      (1U << 0)
#define CSI_MAIN_PKT_FATAL      (1U << 1)
#define CSI_MAIN_CRC_FRAME      (1U << 4)
#define CSI_MAIN_PLD_CRC        (1U << 5)
#define CSI_MAIN_IPI_FATAL      (1U << 18)

extern void bk_delay_us(UINT32 us);

static uint8_t s_mipi_csi_default_vc = 0;
static uint8_t s_mipi_csi_lanes = MIPI_CSI_DEFAULT_LANES;

static volatile uint32_t s_csi_ipi_recover;   /* IPI soft resets performed */

/* Blanking-aligned deferred reset.
 * Only the timer callback touches these: the ISR merely starts the timer, so
 * no ISR/task shared state is needed and no atomic RMW is used (BK7259 0x2c
 * SRAM LDREX/STREX can fail repeatedly during MI dispatch). */
static uint32_t s_csi_recover_t0_ms;          /* first poll of the current run */
static volatile uint8_t s_csi_recover_active; /* timer callback run in progress */

static uint32_t mipi_csi_lanes_to_reg(uint8_t lanes)
{
    if (lanes == 0)
    {
        lanes = s_mipi_csi_lanes;
    }

    if (lanes > 2)
    {
        LOGW("%s invalid lanes %u, fallback to %u\r\n", __func__, lanes, MIPI_CSI_DEFAULT_LANES);
        lanes = MIPI_CSI_DEFAULT_LANES;
    }

    s_mipi_csi_lanes = lanes;

    return (uint32_t)(lanes - 1) & 0x7u;
}

/* IPI soft reset: pulse ipi_softrstn low then high. Only the internal IPI
 * logic is reset; IPI_MODE/VCID/DT and the IPI timing registers keep their
 * values.
 *
 * Called from csi_recover_timer_cb() after the data lane has returned to
 * LP-11, never in the middle of a frame: a mid-frame reset leaves the rest of
 * the in-flight frame to refill the IPI FIFO and the wedge re-asserts.
 */
static void bk_mipi_csi_ipi_soft_reset(void)
{
    REG_WRITE(BASEADDR_CSI + CSI_IPI_SOFTRSTN, 0U);
    REG_WRITE(BASEADDR_CSI + CSI_IPI_SOFTRSTN, 1U);
    s_csi_ipi_recover++;
}

static void bk_mipi_csi_irq_mask_all(void)
{
    REG_WRITE(BASEADDR_CSI + CSI_INT_MSK_PHY_FATAL, 0U);
    REG_WRITE(BASEADDR_CSI + CSI_INT_MSK_PKT_FATAL, 0U);
    REG_WRITE(BASEADDR_CSI + CSI_INT_MSK_IPI_FATAL, 0U);
    REG_WRITE(BASEADDR_CSI + CSI_INT_MSK_CRC_FRAME, 0U);
    REG_WRITE(BASEADDR_CSI + CSI_INT_MSK_PLD_CRC, 0U);
}

/* Mask-only arm (no ISR registration): safe to call from the ISR itself. */
static void bk_mipi_csi_irq_arm_masks(void)
{
    REG_WRITE(BASEADDR_CSI + CSI_INT_MSK_PHY_FATAL, 0x3U);
    REG_WRITE(BASEADDR_CSI + CSI_INT_MSK_PKT_FATAL, 0x3U);
    REG_WRITE(BASEADDR_CSI + CSI_INT_MSK_IPI_FATAL, 0x3fU);
    REG_WRITE(BASEADDR_CSI + CSI_INT_MSK_CRC_FRAME, 0xfU);
    REG_WRITE(BASEADDR_CSI + CSI_INT_MSK_PLD_CRC, 0xfU);
}

#define CSI_RECOVER_LOG_MS      1000U

/* Blanking-aligned deferred reset timing. 50 fps -> 20 ms frame, ~5 ms
 * vertical blanking; the 1 ms poll plus 200 us confirmation fits easily. */
#define CSI_RECOVER_POLL_MS      1U
#define CSI_RECOVER_CONFIRM_US   200U
#define CSI_RECOVER_TIMEOUT_MS   60U   /* 3 frames, then force the reset */

static beken_timer_t s_csi_recover_timer;
static uint32_t s_csi_recover_log_ms;

/* Ask for one blanking-aligned IPI reset. ISR context: only starts the poll
 * timer; the actual write happens later, after the data lane has returned to
 * LP-11. The timer is the only shared state, so no atomic RMW is needed. */
static void csi_recover_request(void)
{
    (void)rtos_start_timer(&s_csi_recover_timer);
}

/*
 * Blanking-aligned reset worker (RTOS timer task, 1 ms while running).
 *
 * A reset issued in the middle of a frame leaves the remainder of that frame
 * to refill the IPI FIFO, so the wedge re-asserts immediately. Waiting for
 * PHY_STOPSTATE (0x4C) bit0 = 1 guarantees "frame finished, next SoT not yet
 * sent", so the first frame received after the reset is complete.
 *
 * Timeout: if LP-11 is never observed (lane stuck in HS), force the reset
 * after timeout instead of waiting for it indefinitely.
 */
static void csi_recover_timer_cb(void *arg)
{
    uint32_t now, elapsed, idle;

    (void)arg;

    now = rtos_get_time();
    if (s_csi_recover_active == 0U)
    {
        s_csi_recover_active = 1U;
        s_csi_recover_t0_ms = now;
    }
    elapsed = now - s_csi_recover_t0_ms;

    idle = (REG_READ(BASEADDR_CSI + CSI_PHY_STOPSTATE) & CSI_STOPSTATE_D0) != 0U;
    if (idle)
    {
        bk_delay_us(CSI_RECOVER_CONFIRM_US);
        idle = (REG_READ(BASEADDR_CSI + CSI_PHY_STOPSTATE) & CSI_STOPSTATE_D0) != 0U;
    }

    if (!idle && (elapsed < CSI_RECOVER_TIMEOUT_MS))
    {
        return; /* still inside the frame, poll again in 1 ms */
    }

    bk_mipi_csi_ipi_soft_reset();

    /* One line per second at most: a persistent condition can reset every few
     * frames and must not flood the console. Forced resets are always logged. */
    if (!idle)
    {
        s_csi_recover_log_ms = now;
        LOGW("csi ipi reset #%lu: lane busy after %lums, forced\r\n",
             s_csi_ipi_recover, elapsed);
    }
    else if ((now - s_csi_recover_log_ms) >= CSI_RECOVER_LOG_MS)
    {
        s_csi_recover_log_ms = now;
        LOGI("csi ipi reset #%lu (blanking, %lums)\r\n",
             s_csi_ipi_recover, elapsed);
    }

    /* Stop before re-arming: an ISR arriving after the arm starts a fresh run,
     * which this stop can no longer cancel. */
    (void)rtos_stop_timer(&s_csi_recover_timer);
    s_csi_recover_active = 0U;
    bk_mipi_csi_irq_arm_masks();
}

/*
 * CSI error ISR.
 *
 * Only the fatal groups armed in bk_mipi_csi_irq_enable() raise the pin
 * (phy_fatal / pkt_fatal / ipi_fatal / frame-crc / pld-crc). The benign
 * switch-transient groups (phy errsoths/erresc, bndry, seq) stay masked.
 *
 * INT_ST_* are read-clear: each group that fired is read exactly once so the
 * level de-asserts. A persistent IPI condition re-asserts immediately after
 * the RC read, so the IPI path is masked on the first hit and reopened by
 * csi_recover_timer_cb() right after the blanking-aligned reset. That bounds a
 * storm to a few ISR entries instead of the ~10^5 entries measured without the
 * guard.
 *
 * Only an IPI fatal (CSI_MAIN_IPI_FATAL) means the IPI stopped delivering
 * frames and needs the soft reset. CRC/pkt errors are acknowledged only: they
 * occur on normal source switches and must not reset the pipeline.
 */
static void bk_csi_isr(void)
{
    uint32_t main_st;

    main_st = REG_READ(BASEADDR_CSI + CSI_INT_ST_MAIN);

    if (main_st & CSI_MAIN_PHY_FATAL)  { (void)REG_READ(BASEADDR_CSI + CSI_INT_ST_PHY_FATAL); }
    if (main_st & CSI_MAIN_PKT_FATAL)  { (void)REG_READ(BASEADDR_CSI + CSI_INT_ST_PKT_FATAL); }
    if (main_st & CSI_MAIN_CRC_FRAME)  { (void)REG_READ(BASEADDR_CSI + CSI_INT_ST_CRC_FRAME); }
    if (main_st & CSI_MAIN_PLD_CRC)    { (void)REG_READ(BASEADDR_CSI + CSI_INT_ST_PLD_CRC); }

    if ((main_st & CSI_MAIN_IPI_FATAL) == 0U)
    {
        return;
    }

    (void)REG_READ(BASEADDR_CSI + CSI_INT_ST_IPI_FATAL);
    bk_mipi_csi_irq_mask_all();
    csi_recover_request();
}

/*
 * Unmask the fatal CSI interrupt groups and register INT_SRC_CSI.
 * The DWC host masks all interrupt sources at reset (INT_MSK_* = 0), so the
 * groups have to be armed explicitly before link errors can reach software.
 *
 * Ownership: the CSI host interrupt belongs entirely to this driver. It is
 * armed from bk_mipi_csi_controller_init_vc(), i.e. the layer that initialises
 * the controller when the sensor is opened; the VSI ISP driver does not touch
 * INT_SRC_CSI.
 *
 * Safe to call repeatedly: re-applies the masks and re-registers the handler.
 */
static void bk_mipi_csi_irq_enable(void)
{
    /* On-demand blanking poll for the deferred IPI reset. Created before the
     * masks/vector open, but started only by csi_recover_request() and stopped
     * as soon as the reset completes, so it costs nothing in normal operation. */
    if (!rtos_is_timer_init(&s_csi_recover_timer))
    {
        (void)rtos_init_timer(&s_csi_recover_timer, CSI_RECOVER_POLL_MS,
                              csi_recover_timer_cb, NULL);
    }

    bk_mipi_csi_irq_arm_masks();

    bk_int_isr_register(INT_SRC_CSI, bk_csi_isr, NULL);
#if CONFIG_SOC_SMP
    sys_drv_set_int_en(CPU2_CORE_ID, INT_SRC_CSI, 1);
#else
    sys_drv_set_int_en(rtos_get_core_id(), INT_SRC_CSI, 1);
#endif
}

/*
 * Symmetric teardown of bk_mipi_csi_irq_enable(): mask every group at the
 * source, cancel any pending recovery, stop the recovery timer and disable
 * the vector.
 */
static void bk_mipi_csi_irq_disable(void)
{
    bk_mipi_csi_irq_mask_all();

    if (rtos_is_timer_init(&s_csi_recover_timer) &&
        rtos_is_timer_running(&s_csi_recover_timer))
    {
        (void)rtos_stop_timer(&s_csi_recover_timer);
    }
    s_csi_recover_active = 0U;

#if CONFIG_SOC_SMP
    sys_drv_set_int_en(CPU2_CORE_ID, INT_SRC_CSI, 0);
#else
    sys_drv_set_int_en(rtos_get_core_id(), INT_SRC_CSI, 0);
#endif
}

bk_err_t bk_mipi_csi_controller_init_vc(uint16_t width, uint16_t height, uint8_t data_type, uint8_t vc, uint8_t lanes)
{
    uint8_t type = data_type; // default raw10
    uint8_t vc_id = vc & 0x03;

    // CSI PHY
    LOGI("%s %d %d format[0x%x] vc[%u] lanes[%u]\r\n", __func__, width, height, data_type, vc_id, lanes);

    /* Enable HS-RX DC-offset auto-calibration on data lane 1. */
    uint32_t phy_ctl = REG_READ(BASEADDR_CSI_PHY + CSI_PHY_CTL01_OFFSET);
    REG_WRITE(BASEADDR_CSI_PHY + CSI_PHY_CTL01_OFFSET,
              phy_ctl | CSI_PHY_CTL1_DATA_LANE1_HSRX_VOFFCAL_EN);

    /* Enable HS-RX DC-offset auto-calibration on data lane 0. */
    phy_ctl = REG_READ(BASEADDR_CSI_PHY + CSI_PHY_CTL23_OFFSET);
    REG_WRITE(BASEADDR_CSI_PHY + CSI_PHY_CTL23_OFFSET,
              phy_ctl | CSI_PHY_CTL2_DATA_LANE0_HSRX_VOFFCAL_EN);

    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000040)) = 0xffffffff;
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000044)) = 0xffffffff;
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000008)) = 0xffffffff;
    *((volatile unsigned int *)(BASEADDR_CSI + 0x000000c8)) = 0x0;
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000300)) = 0x0;
    uint32_t n_lanes_reg = REG_READ(BASEADDR_CSI + 0x00000004);
    n_lanes_reg = (n_lanes_reg & ~0x7u) | mipi_csi_lanes_to_reg(lanes);
    REG_WRITE(BASEADDR_CSI + 0x00000004, n_lanes_reg); // n_lanes, encoded as lane count - 1
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000010)) = 0x2c; // data ids
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000030)) = 0x0; // data id vc
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000018)) = 0x0; // ppi 8bit
    *((volatile unsigned int *)(BASEADDR_CSI + 0x000000ac)) = 0x0 << 24 | /*0x1f*/0x00 << 17 | 0x00<<16;
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000080)) = 0x01<<24 | 0x01<<16 | 0x01<<8 | 0x00<<0;
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000084)) = vc_id; // ipi vc
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000088)) = type; // embedded data() | data type(0x2c)
    *((volatile unsigned int *)(BASEADDR_CSI + 0x0000008c)) = 0x01<<8; // autoAttr flush
#if 0 // test pattern enable
    uint16_t ipi_hsa = 0x08; // h sync pulse width(clock cycles of pixclk)
    uint16_t ipi_hbp = 0x0e; // h back porch width(clock cycles of pixclk)
    uint16_t ipi_hact = 640; // 640>>2 = 160;
    uint16_t ipi_hfp = 0x08;
    uint16_t ipi_hsd = 0x20; // h sync delay(clock cycles of pixclk)
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000090)) = ipi_hsa;
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000094)) = ipi_hbp;
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000098)) = ipi_hsd;
    *((volatile unsigned int *)(BASEADDR_CSI + 0x0000009c)) = ipi_hsa + ipi_hbp + ipi_hact + ipi_hfp;
    uint16_t ipi_vsa = 0x08;
    uint16_t ipi_vbp = 0x02;
    uint16_t ipi_vact = 480; // 480>>2 = 120;
    uint16_t ipi_vfp = 0x02;
    *((volatile unsigned int *)(BASEADDR_CSI + 0x000000b0)) = ipi_vsa; // vsa
    *((volatile unsigned int *)(BASEADDR_CSI + 0x000000b4)) = ipi_vbp; // vbp
    *((volatile unsigned int *)(BASEADDR_CSI + 0x000000bc)) = ipi_vact; // active line
    *((volatile unsigned int *)(BASEADDR_CSI + 0x000000b8)) = ipi_vfp; // vfp
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000800)) = 0x3;
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000088)) = 0x24; // embedded data(disable) | data type(0x24)
    mipi_controller_tpg(ipi_vact, ipi_hact, 0x3FF);
#else
    uint16_t ipi_hsa = 0x20; // h sync pulse width(clock cycles of pixclk)
    uint16_t ipi_hbp = 0x10; // h back porch width(clock cycles of pixclk)
    uint16_t ipi_hact = width;// 1280;// 0x788; // 640>>2 = 160;
    uint16_t ipi_hfp = 0x10;
    uint16_t ipi_hsd = 0x50; // h sync delay(clock cycles of pixclk)
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000090)) = ipi_hsa;
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000094)) = ipi_hbp;
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000098)) = ipi_hsd;
    *((volatile unsigned int *)(BASEADDR_CSI + 0x0000009c)) = ipi_hsa + ipi_hbp + ipi_hact + ipi_hfp;
    uint16_t ipi_vsa = 0x20;
    uint16_t ipi_vbp = 0x10;
    uint16_t ipi_vact = height; // 720;// 0x440; // 480>>2 = 120;
    uint16_t ipi_vfp = 0x10;
    *((volatile unsigned int *)(BASEADDR_CSI + 0x000000b0)) = ipi_vsa; // vsa
    *((volatile unsigned int *)(BASEADDR_CSI + 0x000000b4)) = ipi_vbp; // vbp
    *((volatile unsigned int *)(BASEADDR_CSI + 0x000000bc)) = ipi_vact; // active line
    *((volatile unsigned int *)(BASEADDR_CSI + 0x000000b8)) = ipi_vfp; // vfp
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000800)) = 0x3;
#endif

    bk_mipi_csi_irq_enable();

    return BK_OK;
}

bk_err_t bk_mipi_csi_controller_init(uint16_t width, uint16_t height, uint8_t data_type, uint8_t lanes)
{
    return bk_mipi_csi_controller_init_vc(width, height, data_type, s_mipi_csi_default_vc, lanes);
}

void bk_mipi_csi_set_default_vc(uint8_t vc)
{
    s_mipi_csi_default_vc = vc & 0x03;
    LOGI("default vc set to %u\r\n", s_mipi_csi_default_vc);
}

void bk_mipi_csi_set_runtime_vc(uint8_t vc)
{
    uint8_t vc_id = vc & 0x03;
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000084)) = vc_id; // ipi vc
    *((volatile unsigned int *)(BASEADDR_CSI + 0x0000008c)) = 0x01 << 8; // flush ipi after vc switch
}

void bk_mipi_csi_controller_deinit(void)
{
    LOGI("mipi controller deinit\r\n");
    bk_mipi_csi_irq_disable();
    // *((volatile unsigned int *) (BASEADDR_CSI + 0x00004000)) = 0x3;  //config naneng dphy
    // *((volatile unsigned int *)(BASEADDR_CSI + 0x00000040)) = 0x0;
    // *((volatile unsigned int *)(BASEADDR_CSI + 0x00000044)) = 0x0;
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000008)) = 0x0;
}

extern void bk_delay_us(UINT32 us);
void bk_mipi_csi_controller_reset(void)
{
    // reset phy first
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000044)) = 0x0;
    //bk_delay_us(5);
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000044)) = 0x1;
    // reset csi host
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000008)) = 0x0;
    //bk_delay_us(5);
    *((volatile unsigned int *)(BASEADDR_CSI + 0x00000008)) = 0x1;
}

void bk_mipi_csi_phy_term_set(uint32_t v1, uint32_t v2)
{
    bk_mipi_csi_controller_reset();
}

void bk_mipi_csi_ext_set_enable(uint8_t mode)
{
    if (mode == 0)
    {
        // csi mode
        REG_WRITE(BASEADDR_CSI_EXT + 0x00000000, 0x3);
    }
    else
    {
        // dvp mode
        REG_WRITE(BASEADDR_CSI_EXT + 0x00000000, 0x1);
    }
}

void bk_dvp_io_config(void)
{
#if CONFIG_USR_GPIO_CFG_EN
    static const gpio_dev_t dvp_funcs[] = {
        CAMERA_DVP_PCLK_FUNC,
        CAMERA_DVP_HSYNC_FUNC,
        CAMERA_DVP_VSYNC_FUNC,
        CAMERA_DVP_PXDATA0_FUNC,
        CAMERA_DVP_PXDATA1_FUNC,
        CAMERA_DVP_PXDATA2_FUNC,
        CAMERA_DVP_PXDATA3_FUNC,
        CAMERA_DVP_PXDATA4_FUNC,
        CAMERA_DVP_PXDATA5_FUNC,
        CAMERA_DVP_PXDATA6_FUNC,
        CAMERA_DVP_PXDATA7_FUNC,
    };

    for (uint32_t i = 0; i < sizeof(dvp_funcs) / sizeof(dvp_funcs[0]); i++) {
        gpio_dev_map_by_func(dvp_funcs[i]);
    }
#endif
}

void bk_mipi_csi_enable_debug_pin(void)
{
    LOGI("%s\r\n", __func__);

    uint32_t reg = REG_READ(BASEADDR_CSI_EXT + 0x00000000);
    reg |= 0x40;// debug for 0x40
    REG_WRITE(BASEADDR_CSI_EXT + 0x00000000, reg);

    REG_WRITE(SOC_SYSTEM_REG_BASE + 0x39 * 4, 6); //mipi debug en

    reg = REG_READ(SOC_SYS_AHBP_REG_BASE + 0x23 * 4);
    reg |= 0x1;
    REG_WRITE(SOC_SYS_AHBP_REG_BASE + 0x23 * 4, reg); //mipi debug mode

    bk_mipi_csi_irq_enable();
}

void bk_mipi_csi_disable_debug_pin(void)
{
    LOGI("%s\r\n", __func__);
    REG_WRITE(SOC_SYSTEM_REG_BASE + 0x39 * 4, 0); //mipi debug disable
}
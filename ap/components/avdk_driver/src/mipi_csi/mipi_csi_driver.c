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
#define CSI_PHY_CTL1_DATA_LANE1_HSRX_VOFFCAL_EN (1U << 14)
#define CSI_PHY_CTL2_DATA_LANE0_HSRX_VOFFCAL_EN (1U << 5)
#define CSI_PHY_CTL3_CLK_HSRX_VOFFCAL_EN   (1U << (16 + 5))

#define MIPI_CSI_DEFAULT_LANES  2

static uint8_t s_mipi_csi_default_vc = 0;
static uint8_t s_mipi_csi_lanes = MIPI_CSI_DEFAULT_LANES;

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

static void bk_csi_isr(void)
{
    uint32_t state = REG_READ(BASEADDR_CSI + 0x0000000c);
    LOGI("%s, %d, state=%x\n", __func__, __LINE__, state);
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

    /* Enable HS-RX DC-offset auto-calibration on clock lane and data lane 0. */
    phy_ctl = REG_READ(BASEADDR_CSI_PHY + CSI_PHY_CTL23_OFFSET);
    REG_WRITE(BASEADDR_CSI_PHY + CSI_PHY_CTL23_OFFSET,
              phy_ctl | CSI_PHY_CTL3_CLK_HSRX_VOFFCAL_EN |
              CSI_PHY_CTL2_DATA_LANE0_HSRX_VOFFCAL_EN);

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

    bk_int_isr_register(INT_SRC_CSI, bk_csi_isr, NULL);
#if CONFIG_SOC_SMP
    sys_drv_set_int_en(CPU2_CORE_ID, INT_SRC_CSI, 1);
#else
    sys_drv_set_int_en(rtos_get_core_id(), INT_SRC_CSI, 1);
#endif
}

void bk_mipi_csi_disable_debug_pin(void)
{
    LOGI("%s\r\n", __func__);
    REG_WRITE(SOC_SYSTEM_REG_BASE + 0x39 * 4, 0); //mipi debug disable
}
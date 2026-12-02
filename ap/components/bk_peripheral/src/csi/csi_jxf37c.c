// Copyright 2024-2025 Beken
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

#include <os/os.h>
#include <os/mem.h>
#include "csi_calib_mem.h"
#include "csi_sensor_devices.h"
#include <driver/mipi_csi.h>
#include <components/bk_camera_bus.h>
#include <components/bk_camera_sensor.h>
#include <avdk_check.h>
#include <vsi_list.h>
#include <driver/isp_types.h>
#include <components/bk_isp_camera_types.h>
#include "vsios_i2c.h"
#include "vsi_comm_video.h"
#include "vsi_comm_isp.h"
#include "vsi_comm_sns.h"
#include "mpi_isp_calib.h"
#include "jxf37c_1080p_calib.h"

#include <driver/gpio.h>
#include <driver/gpio_types.h>
#include <driver/aon_rtc.h>
#include "gpio_driver.h"

#define F37C_WRITE_ADDRESS 0x80
#define F37C_READ_ADDRESS 0x81
#define CHIP_ID_ADDR_HB (0x0A)
#define CHIP_ID_ADDR_LB (0x0B)
#define CHIP_ID_VAL_HB (0x09)
#define CHIP_ID_VAL_LB (0x02)

#define F37C_REG_FRAME_H_L 0x22
#define F37C_REG_FRAME_H_H 0x23
#define F37C_FRAME_W 0x0500
#define F37C_FRAME_H 0x0465
#define F37C_FPS_BASE 30
#define F37C_PCLK (F37C_FRAME_W * F37C_FRAME_H * F37C_FPS_BASE)
#define F37C_LINES_PER_500MS (F37C_FRAME_H * F37C_FPS_BASE / 2)

#define WIN_MAX_X 1928
#define WIN_MAX_Y 1088

#define TAG "f37c"

#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)
#define LOGD(...) BK_LOGD(TAG, ##__VA_ARGS__)

#define F37C_REG_BYTE_NUM  1
#define F37C_DATA_BYTE_NUM 1
/* Register definitions follow the same organization as csi_sc3336p.c.
 * Values and bit meanings below are specific to the SOI F37C documents. */
#define F37C_REG_GAIN          0x00
#define F37C_REG_MIRROR_FLIP   0x12
#define F37C_MIRROR_BITS       (1U << 5)
#define F37C_VFLIP_BITS        (1U << 4)
#define F37C_SLEEP_BIT         (1U << 6)
#define F37C_EXPOSURE_MARGIN   4
#define F37C_MIN_AGAIN         1024
#define F37C_MAX_AGAIN         (31 * 1024)


#define F37C_REG_EXPOSURE_H		0x02
#define F37C_REG_EXPOSURE_L		0x01


enum F37C_REG_INDEX {
	REG_EXPOSURE_H		= 0,
	REG_EXPOSURE_L		= 1,
	REG_FRAME_H_L		= 2,
	REG_FRAME_H_H		= 3,
    REG_PGA = 4,
};

#define F37C_1080P_30FPS_LINEAR_MODE (0)

#define F37C_VMAX_1080P30_LINEAR (F37C_FRAME_H)

typedef struct vsif37c_DEVICE_S {
    vsi_u8_t i2cBus;
    vsios_i2c_attr_t i2cAttr;
    ISP_SNS_MODE_S snsMode;
    vsi_u8_t snsModeId;
    vsi_bool_t stream;
    AE_SNS_DEFAULT_S aeDefault;
    ISP_SNS_REGS_INFO_S snsRegsInfo;
    /* AOV fast wake: last cycle's converged exposure deposited via
     * BK_CAMERA_SENSOR_IOCTL_SET_INIT_EXPOSURE, applied once as the AE init
     * value so the first frame does not start from the cold-boot default. */
    vsi_u32_t init_exposure;
    vsi_bool_t init_exposure_valid;
} f37c_DEVICE_S;

static f37c_DEVICE_S *f37cDev[ISP_DEV_CNT][ISP_PORT_CNT] = {0};

static ISP_CALIB_DATA_S * F37C_1080P_CalibParam_dynamic = NULL;

static f37c_DEVICE_S *f37c_GetSensorDev(ISP_PORT IspPort)
{
    if (f37cDev[IspPort.devId][IspPort.portId] == NULL)
    {
        f37cDev[IspPort.devId][IspPort.portId] = os_malloc(sizeof(f37c_DEVICE_S));
        if (f37cDev[IspPort.devId][IspPort.portId] == NULL)
        {
            LOGE("%s %d f37cDev[%d][%d] malloc failed \r\n", __func__, __LINE__, IspPort.devId, IspPort.portId);
            return NULL;
        }
        os_memset(f37cDev[IspPort.devId][IspPort.portId], 0 , sizeof(f37c_DEVICE_S));
    }

    return f37cDev[IspPort.devId][IspPort.portId];
}

static int f37c_SetStream(ISP_PORT IspPort, vsi_bool_t stream);


static int f37c_InitRegInfo(ISP_PORT IspPort)
{
	f37c_DEVICE_S *pf37cDev = f37c_GetSensorDev(IspPort);
    if (pf37cDev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return VSI_FAILURE;
    }
	ISP_SNS_REGS_INFO_S *pSnsRegsInfo = &pf37cDev->snsRegsInfo;
	pSnsRegsInfo->snsDev = pf37cDev->i2cBus;

	pSnsRegsInfo->addrByteNum = pf37cDev->i2cAttr.reg_bytes;
	pSnsRegsInfo->dataByteNum = pf37cDev->i2cAttr.data_bytes;
	pSnsRegsInfo->slaveAddr   = pf37cDev->i2cAttr.slave_addr;
	pSnsRegsInfo->regCnt = 5;
	pSnsRegsInfo->delayMax = 2;

	pSnsRegsInfo->snsData[REG_EXPOSURE_H].delayFrameNum = 2;
	pSnsRegsInfo->snsData[REG_EXPOSURE_H].regAddr = F37C_REG_EXPOSURE_H;
    pSnsRegsInfo->snsData[REG_EXPOSURE_H].data = 0x01;
	pSnsRegsInfo->snsData[REG_EXPOSURE_L].delayFrameNum = 2;
	pSnsRegsInfo->snsData[REG_EXPOSURE_L].regAddr = F37C_REG_EXPOSURE_L;
    pSnsRegsInfo->snsData[REG_EXPOSURE_L].data = 0x00;
	pSnsRegsInfo->snsData[REG_FRAME_H_L].delayFrameNum = 2;
	pSnsRegsInfo->snsData[REG_FRAME_H_L].regAddr = F37C_REG_FRAME_H_L;
	pSnsRegsInfo->snsData[REG_FRAME_H_L].data = F37C_FRAME_H & 0xFF;
	pSnsRegsInfo->snsData[REG_FRAME_H_H].delayFrameNum = 2;
	pSnsRegsInfo->snsData[REG_FRAME_H_H].regAddr = F37C_REG_FRAME_H_H;
	pSnsRegsInfo->snsData[REG_FRAME_H_H].data = (F37C_FRAME_H >> 8) & 0xFF;

    pSnsRegsInfo->snsData[REG_PGA].delayFrameNum = 2;
    pSnsRegsInfo->snsData[REG_PGA].regAddr = F37C_REG_GAIN;
    pSnsRegsInfo->snsData[REG_PGA].data = 0x00;

	return 0;
}

static int f37c_SensorInit(ISP_PORT IspPort, vsi_u8_t snsDev)
{
    if (F37C_1080P_CalibParam_dynamic == NULL)
    {
        F37C_1080P_CalibParam_dynamic = CSI_CALIB_MALLOC(sizeof(F37C_1080P_CalibParam));
        if (F37C_1080P_CalibParam_dynamic == NULL)
        {
            LOGE("Failed to malloc F37C_1080P_CalibParam_dynamic\n");
            return -1;
        }
        os_memcpy(F37C_1080P_CalibParam_dynamic, &F37C_1080P_CalibParam, sizeof(F37C_1080P_CalibParam));
    }

    f37c_DEVICE_S *pf37cDev = f37c_GetSensorDev(IspPort);
    if (pf37cDev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return -1;
    }
    int ret;

    os_memset(pf37cDev, 0, sizeof(*pf37cDev));
    pf37cDev->i2cBus              = snsDev;
    pf37cDev->i2cAttr.slave_addr  = F37C_WRITE_ADDRESS;
    pf37cDev->i2cAttr.reg_bytes   = F37C_REG_BYTE_NUM;
    pf37cDev->i2cAttr.data_bytes  = F37C_DATA_BYTE_NUM;
    f37c_InitRegInfo(IspPort);

    ret = vsios_i2c_sys_init(snsDev);
    if (ret) {
        LOGE("Failed to i2c init %d\n", snsDev);
        return -1;
    }

    f37c_SetStream(IspPort, 0);

    return  0;
}

static int f37c_SensorExit(ISP_PORT IspPort)
{
    f37c_DEVICE_S *pf37cDev = f37c_GetSensorDev(IspPort);
    if (pf37cDev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return -1;
    }

    vsios_i2c_sys_exit(pf37cDev->i2cBus);

    if (F37C_1080P_CalibParam_dynamic != NULL)
    {
        CSI_CALIB_FREE(F37C_1080P_CalibParam_dynamic);
        F37C_1080P_CalibParam_dynamic = NULL;
    }
    return  0;
}

static int f37c_WriteReg(ISP_PORT IspPort, vsi_u32_t addr, vsi_u32_t data)
{
	f37c_DEVICE_S *pf37cDev = f37c_GetSensorDev(IspPort);
    if (pf37cDev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return -1;
    }
	vsi_u8_t i2cBus = pf37cDev->i2cBus;
	vsios_i2c_attr_t *pI2cAttr = &pf37cDev->i2cAttr;

    int ret = vsios_i2c_write(i2cBus, pI2cAttr, addr, data);
    if (ret != 0) {
        LOGE("F37C AE write failed slave=0x%02x reg=0x%02x ret=%d\n",
             (unsigned)pI2cAttr->slave_addr, (unsigned)addr, ret);
    }
    return ret;
}

static int f37c_ReadReg(ISP_PORT IspPort, vsi_u32_t addr, vsi_u32_t *pData)
{
    f37c_DEVICE_S *pf37cDev = f37c_GetSensorDev(IspPort);
    if (pf37cDev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return -1;
    }
    vsi_u8_t i2cBus = pf37cDev->i2cBus;
    vsios_i2c_attr_t *pI2cAttr = &pf37cDev->i2cAttr;

    *pData = vsios_i2c_read(i2cBus, pI2cAttr, addr);

    return  0;
}

/* Consume the deposited warm-start exposure once, clamped to this mode's
 * exposure range (mirrors the native SC3336 driver). */
static void f37c_ApplyInitExposure(f37c_DEVICE_S *dev, AE_SNS_DEFAULT_S *ae_default)
{
    uint64_t min_exposure, max_exposure;
    uint32_t init_exposure;

    if (dev == NULL || ae_default == NULL || !dev->init_exposure_valid) {
        return;
    }

    min_exposure = (uint64_t)ae_default->minIntLine * ae_default->minAgain *
                   ae_default->minDgain / ISP_SNS_GAIN_ACCU;
    max_exposure = (uint64_t)ae_default->maxIntLine * ae_default->maxAgain *
                   ae_default->maxDgain / ISP_SNS_GAIN_ACCU;

    init_exposure = dev->init_exposure;
    if (init_exposure < min_exposure) {
        init_exposure = (uint32_t)min_exposure;
    } else if (init_exposure > max_exposure) {
        init_exposure = (uint32_t)max_exposure;
    }

    ae_default->initExposure = init_exposure;
    dev->init_exposure_valid = false;
    LOGI("apply initExposure=%u range=[%llu,%llu]\n",
         (unsigned)init_exposure,
         (unsigned long long)min_exposure,
         (unsigned long long)max_exposure);
}

static int f37c_InitAeDefault(ISP_PORT IspPort)
{
    f37c_DEVICE_S *pf37cDev = f37c_GetSensorDev(IspPort);
    if (pf37cDev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return -1;
    }
    AE_SNS_DEFAULT_S *pAeSnsDft = &pf37cDev->aeDefault;

    pAeSnsDft->fullLinesMax = 0xFFFF;
    pAeSnsDft->fullLinesStd = F37C_VMAX_1080P30_LINEAR;
    pAeSnsDft->fullLines = pAeSnsDft->fullLinesStd;
    pAeSnsDft->fps = F37C_FPS_BASE * ISP_SNS_FPS_ACCU;
    pAeSnsDft->linesPer500ms = F37C_LINES_PER_500MS;

    pAeSnsDft->maxIntLine  = pAeSnsDft->fullLines - F37C_EXPOSURE_MARGIN;
    pAeSnsDft->minIntLine  = 1;
    pAeSnsDft->intLineStep = 1;

    pAeSnsDft->maxAgain  = F37C_MAX_AGAIN;
    pAeSnsDft->minAgain  = F37C_MIN_AGAIN;
    pAeSnsDft->againStep = 1;

    pAeSnsDft->maxDgain  = 1024;
    pAeSnsDft->minDgain  = 1024;
    pAeSnsDft->dgainStep = 1;

    pAeSnsDft->aeTarget = 48;
    pAeSnsDft->dampOver = 0x40;
    pAeSnsDft->dampUnder = 0x40;
    pAeSnsDft->tolerance = 1;
    pAeSnsDft->initExposure = 0x100 * pAeSnsDft->minAgain;
    f37c_ApplyInitExposure(pf37cDev, pAeSnsDft);

    return  0;
}

static int f37c_SetMode(ISP_PORT IspPort, ISP_SNS_MODE_S *pSnsMode)
{
    f37c_DEVICE_S *pf37cDev = f37c_GetSensorDev(IspPort);
    if (pf37cDev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return -1;
    }
    if ((pSnsMode->width == pf37cDev->snsMode.width) &&
        (pSnsMode->height == pf37cDev->snsMode.height) &&
        (pSnsMode->hdrMode == pf37cDev->snsMode.hdrMode) &&
        (pSnsMode->stichMode == pf37cDev->snsMode.stichMode)) {
        return  0;
    }

    os_memcpy(&pf37cDev->snsMode, pSnsMode, sizeof(*pSnsMode));
    pf37cDev->snsModeId = F37C_1080P_30FPS_LINEAR_MODE;
    f37c_InitAeDefault(IspPort);

    return  0;
}

/* Same lifecycle as the native SC3336P driver: keep the sensor in
 * standby during ISP setup, then release it when the ISP requests stream-on. */
static int f37c_SetStream(ISP_PORT IspPort, vsi_bool_t stream)
{
    f37c_DEVICE_S *dev = f37c_GetSensorDev(IspPort);
    bk_camera_bus_t *bus = bk_camera_bus_get();
    uint8_t value;
    if (dev == NULL || bus == NULL) return -1;
    if (dev->stream == stream) {
        LOGI("F37C stream already %u, skip\n", (unsigned)stream);
        return 0;
    }
    int ret = bus->read8(bus, F37C_REG_MIRROR_FLIP, &value);
    if (ret != 0) return ret;
    if (stream) {
        value &= (uint8_t)~F37C_SLEEP_BIT;
    } else {
        value |= F37C_SLEEP_BIT;
    }
    ret = bus->write8(bus, F37C_REG_MIRROR_FLIP, value);
    if (ret != 0) return ret;
    dev->stream = stream;
    LOGI("F37C stream=%u reg12=0x%02x\n", (unsigned)stream, value);

    if (stream) {
        /* A wake cycle occasionally produces no frame at all (SP pop timeouts
         * until the state machine errors out). A lost sleep-bit write leaves
         * the sensor in standby with no MIPI output, so verify it really left
         * standby and retry the toggle instead of trusting the write. */
        for (int attempt = 0; attempt < 3; ++attempt) {
            uint8_t chk = 0xff;
            if (bus->read8(bus, F37C_REG_MIRROR_FLIP, &chk) != 0) continue;
            if ((chk & F37C_SLEEP_BIT) == 0) break;
            LOGW("F37C still in standby after stream=1 (0x12=0x%02x), retry %d\n",
                 chk, attempt + 1);
            bus->write8(bus, F37C_REG_MIRROR_FLIP, (uint8_t)(chk & ~F37C_SLEEP_BIT));
            /* ~1 ms settle: this runs during wake, no RTOS delay available. */
            {
                uint64_t t0 = bk_aon_rtc_get_us();
                while (bk_aon_rtc_get_us() - t0 < 1000u) {
                }
            }
        }
    }

    /* TEMP DIAG: AOV seed-vs-standby investigation. Read back exposure/gain
     * right after the sleep-bit toggle to learn whether the sensor kept the
     * seeded exposure across standby. */
    {
        uint8_t exp_h = 0, exp_l = 0, pga = 0;
        bus->read8(bus, F37C_REG_EXPOSURE_H, &exp_h);
        bus->read8(bus, F37C_REG_EXPOSURE_L, &exp_l);
        bus->read8(bus, F37C_REG_GAIN, &pga);
        LOGI("F37C stream=%u readback exp=0x%02x%02x pga=0x%02x\n",
             (unsigned)stream, exp_h, exp_l, pga);
    }
    return 0;
}

static int f37c_SetIspDefault(ISP_PORT IspPort)
{
    VSI_MPI_ISP_SetCalib(IspPort, F37C_1080P_CalibParam_dynamic);

    return  0;
}

static int f37c_InitIspSnsFunc(ISP_SNS_FUNC_S *pIspSnsFunc)
{
    pIspSnsFunc->pfnSensorInit    = f37c_SensorInit;
    pIspSnsFunc->pfnSensorExit    = f37c_SensorExit;
    pIspSnsFunc->pfnWriteReg      = f37c_WriteReg;
    pIspSnsFunc->pfnReadReg       = f37c_ReadReg;
    pIspSnsFunc->pfnSetMode       = f37c_SetMode;
    pIspSnsFunc->pfnSetStream     = f37c_SetStream;
    pIspSnsFunc->pfnSetIspDefault = f37c_SetIspDefault;

    return  0;
}

static int f37c_GetAeDefault(ISP_PORT IspPort, AE_SNS_DEFAULT_S *pAeSnsDft)
{
    f37c_DEVICE_S *pf37cDev = f37c_GetSensorDev(IspPort);
    if (pf37cDev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return -1;
    }

    os_memcpy(pAeSnsDft, &pf37cDev->aeDefault, sizeof(*pAeSnsDft));
    /* Fast wake may skip SetMode (mode unchanged), so GetAeDefault is the
     * guaranteed read path for the warm-start exposure deposit. */
    f37c_ApplyInitExposure(pf37cDev, pAeSnsDft);

    return  0;
}


/* JX-F37C V1.1 PGA[6:4]=exponent, PGA[3:0]=fraction.
 * Valid bank-0 register 0x00 codes: 0x00..0x4f, gain 1x..31x.
 * Round down to a real sensor code and report that exact Q10 gain. */
static uint8_t f37c_QuantizeGain(uint32_t *gain)
{
    uint32_t requested = *gain;
    uint8_t code = 0;
    if (requested < F37C_MIN_AGAIN) requested = F37C_MIN_AGAIN;
    if (requested > F37C_MAX_AGAIN) requested = F37C_MAX_AGAIN;
    for (uint8_t candidate = 0; candidate <= 0x4f; ++candidate) {
        uint32_t actual = (uint32_t)(16 + (candidate & 0x0f)) << ((candidate >> 4) + 6);
        if (actual > requested) break;
        code = candidate;
    }
    *gain = (uint32_t)(16 + (code & 0x0f)) << ((code >> 4) + 6);
    return code;
}

static int f37c_GainUpdate(ISP_PORT IspPort, vsi_u32_t *pAgain, vsi_u32_t *pDgain)
{
    f37c_DEVICE_S *dev = f37c_GetSensorDev(IspPort);
    if (dev == NULL || pAgain == NULL || pDgain == NULL) return -1;
    uint32_t gain = *pAgain;
    dev->snsRegsInfo.snsData[REG_PGA].data = f37c_QuantizeGain(&gain);
    *pAgain = gain;
    *pDgain = 1024; /* F37C exposes no separate digital-gain register here. */
    return 0;
}

static int f37c_IntTimeUpdate(ISP_PORT IspPort, vsi_u32_t *pIntLine)
{
    f37c_DEVICE_S *pf37cDev = f37c_GetSensorDev(IspPort);
    if (pf37cDev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return -1;
    }
    ISP_SNS_REGS_INFO_S *pSnsRegsInfo = &pf37cDev->snsRegsInfo;

    if (*pIntLine < 1) *pIntLine = 1;
    uint32_t max_lines = pf37cDev->aeDefault.fullLines - F37C_EXPOSURE_MARGIN;
    if (*pIntLine > max_lines) *pIntLine = max_lines;
    pSnsRegsInfo->snsData[REG_EXPOSURE_H].data = (*pIntLine >> 8) & 0xFF;
    pSnsRegsInfo->snsData[REG_EXPOSURE_L].data = *pIntLine & 0xFF;

    return  0;
}

static int f37c_GetSnsRegInfo(ISP_PORT IspPort, ISP_SNS_REGS_INFO_S *pSnsRegsInfo)
{
    f37c_DEVICE_S *pf37cDev = f37c_GetSensorDev(IspPort);
    if (pf37cDev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return -1;
    }

    os_memcpy(pSnsRegsInfo, &pf37cDev->snsRegsInfo, sizeof(*pSnsRegsInfo));

    return  0;
}

static int f37c_SetFps(ISP_PORT IspPort, vsi_u32_t fps)
{
    f37c_DEVICE_S *pf37cDev = f37c_GetSensorDev(IspPort);
    AE_SNS_DEFAULT_S *pAeSnsDft;
    ISP_SNS_REGS_INFO_S *pSnsRegsInfo;
    vsi_u32_t vts;

    if (pf37cDev == NULL)
    {
        return -1;
    }
    if ((fps > (F37C_FPS_BASE * ISP_SNS_FPS_ACCU)) || (fps < (10 * ISP_SNS_FPS_ACCU)))
    {
        return -1;
    }

    pAeSnsDft = &pf37cDev->aeDefault;
    pSnsRegsInfo = &pf37cDev->snsRegsInfo;
    vts = ((vsi_u32_t)F37C_FRAME_H * F37C_FPS_BASE * ISP_SNS_FPS_ACCU + fps - 1) / fps;
    if (vts > pAeSnsDft->fullLinesMax)
    {
        vts = pAeSnsDft->fullLinesMax;
    }
    pSnsRegsInfo->snsData[REG_FRAME_H_H].data = (vts >> 8) & 0xFF;
    pSnsRegsInfo->snsData[REG_FRAME_H_L].data = vts & 0xFF;
    pAeSnsDft->fullLines = vts;
    pAeSnsDft->fps = fps;
    pAeSnsDft->maxIntLine = pAeSnsDft->fullLines - F37C_EXPOSURE_MARGIN;
    pAeSnsDft->linesPer500ms = F37C_LINES_PER_500MS;
    return 0;
}

static int f37c_SlowFrameRate(ISP_PORT IspPort, vsi_u32_t fullLines)
{
    f37c_DEVICE_S *dev = f37c_GetSensorDev(IspPort);
    if (!dev || fullLines < F37C_FRAME_H || fullLines > dev->aeDefault.fullLinesMax) return -1;
    /* Apply VTS directly: converting1688 to nominal fps and back adds a line. */
    dev->snsRegsInfo.snsData[REG_FRAME_H_H].data = (fullLines >> 8) & 0xff;
    dev->snsRegsInfo.snsData[REG_FRAME_H_L].data = fullLines & 0xff;
    dev->aeDefault.fullLines = fullLines;
    dev->aeDefault.fps = (vsi_u32_t)F37C_FRAME_H * F37C_FPS_BASE * ISP_SNS_FPS_ACCU / fullLines;
    dev->aeDefault.maxIntLine = fullLines - F37C_EXPOSURE_MARGIN;
    dev->aeDefault.linesPer500ms = F37C_LINES_PER_500MS;
    return 0;
}

static int f37c_InitAeSnsFunc(AE_SNS_FUNC_S *pAeSnsFunc)
{
    pAeSnsFunc->pfnGetAeDefault  = f37c_GetAeDefault;

    pAeSnsFunc->pfnSetFps        = f37c_SetFps;
    pAeSnsFunc->pfnSlowFrameRate = f37c_SlowFrameRate;
    pAeSnsFunc->pfnIntTimeUpdate = f37c_IntTimeUpdate;
    pAeSnsFunc->pfnGainUpdate    = f37c_GainUpdate;
    pAeSnsFunc->pfnSetExpRatio   = NULL;
    pAeSnsFunc->pfnGetSnsRegInfo = f37c_GetSnsRegInfo;

    return  0;
}

const ISP_SNS_OBJ_S snsF37CObj = {
    .pfnInitIspSnsFunc = f37c_InitIspSnsFunc,
    .pfnInitAeSnsFunc  = f37c_InitAeSnsFunc,
};

avdk_err_t jxf37c_detect(bk_camera_sensor_handle_t *handle, bk_camera_sensor_config_t *config);

/* SOI confirmed production table, 24MHz MCLK; preserve all126 writes in order. */
static const uint8_t sensor_f37c_1920x1080_30fps_24MHz_SOI_20261029_init_table[][2] = {
    {0x12, 0x40},
    {0x48, 0xB3},
    {0x48, 0x33},
    {0x0E, 0x11},
    {0x0F, 0x0C},
    {0x10, 0x24},
    {0x11, 0x80},
    {0x57, 0x60},
    {0x58, 0x18},
    {0x5F, 0x01},
    {0x46, 0x18},
    {0xB6, 0x00},
    {0x0D, 0xD0},
    {0x20, 0x00},
    {0x21, 0x05},
    {0x22, 0x65},
    {0x23, 0x04},
    {0x24, 0xC0},
    {0x25, 0x38},
    {0x26, 0x43},
    {0x27, 0x67},
    {0x28, 0x11},
    {0x29, 0x04},
    {0x2A, 0x51},
    {0x2B, 0x14},
    {0x2C, 0x00},
    {0x2D, 0x00},
    {0x2E, 0x13},
    {0x2F, 0x44},
    {0x41, 0xC4},
    {0x42, 0x03},
    {0x47, 0x32},
    {0x76, 0x60},
    {0x77, 0x09},
    {0x80, 0x01},
    {0xAF, 0x22},
    {0xAB, 0x00},
    {0x1D, 0x00},
    {0x1E, 0x04},
    {0x6C, 0x40},
    {0x9E, 0xF0},
    {0x70, 0x8D},
    {0x71, 0x4D},
    {0x72, 0x6C},
    {0x73, 0x36},
    {0x74, 0x02},
    {0x78, 0x9B},
    {0x89, 0x01},
    {0x6B, 0x00},
    {0x86, 0x00},
    {0x30, 0x8D},
    {0x31, 0x12},
    {0x32, 0x2F},
    {0x33, 0x20},
    {0x34, 0x3F},
    {0x35, 0x3F},
    {0x3A, 0xA0},
    {0x56, 0x80},
    {0x59, 0x50},
    {0x5A, 0x22},
    {0x61, 0x18},
    {0x64, 0xC2},
    {0x85, 0x48},
    {0x8A, 0x20},
    {0x91, 0x88},
    {0x94, 0xE0},
    {0x9B, 0x8F},
    {0xA6, 0x00},
    {0xA7, 0x80},
    {0xA9, 0x48},
    {0xBF, 0x01},
    {0x5A, 0x19},
    {0x5D, 0x84},
    {0x5E, 0x90},
    {0x5F, 0x40},
    {0xBF, 0x00},
    {0x45, 0x09},
    {0x5B, 0xB3},
    {0x5C, 0x36},
    {0x5D, 0x51},
    {0x5E, 0x4F},
    {0x65, 0x32},
    {0x66, 0x10},
    {0x67, 0x32},
    {0x68, 0x00},
    {0x69, 0x70},
    {0x6A, 0x23},
    {0x7A, 0x00},
    {0x8D, 0x67},
    {0x8F, 0x90},
    {0xA4, 0x87},
    {0xA5, 0xAB},
    {0xB8, 0x01},
    {0xBF, 0x01},
    {0x5F, 0xC0},
    {0x64, 0x84},
    {0x65, 0x10},
    {0x66, 0x40},
    {0x67, 0xB0},
    {0x6F, 0x52},
    {0xBF, 0x00},
    {0x13, 0x81},
    {0x96, 0x84},
    {0x4A, 0x01},
    {0xB2, 0xC0},
    {0xB3, 0x32},
    {0xB1, 0x80},
    {0x50, 0x02},
    {0x49, 0x40},
    {0xBF, 0x01},
    {0x6F, 0x52},
    {0x5E, 0x10},
    {0xBF, 0x00},
    {0xBC, 0x11},
    {0x82, 0x00},
    {0x19, 0x20},
    {0x12, 0x40},
    {0xBF, 0x01},
    {0x50, 0x09},
    {0x51, 0xBF},
    {0x52, 0x28},
    {0x53, 0x14},
    {0x54, 0xA0},
    {0x55, 0x78},
    {0x56, 0x0F},
    {0xBF, 0x00},
};

static avdk_err_t f37c_init(bk_camera_sensor_ctlr_t *controller)
{
    bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    AVDK_RETURN_ON_FALSE(csi_sensor, AVDK_ERR_INVAL, TAG, "csi sensor is NULL");
    bk_camera_bus_t *bus = csi_sensor->config.bus;

    bk_mipi_csi_ext_set_enable(0);

    uint32_t size = ARRAY_SIZE(sensor_f37c_1920x1080_30fps_24MHz_SOI_20261029_init_table);

    for (uint32_t i = 0; i < size; i++)
    {
        bus->write8(bus, sensor_f37c_1920x1080_30fps_24MHz_SOI_20261029_init_table[i][0], sensor_f37c_1920x1080_30fps_24MHz_SOI_20261029_init_table[i][1]);
    }

    bk_mipi_csi_phy_term_set(0x303, 0x808);

    /* 回读关键寄存器, 用于确认 sensor 是否真的退出 sleep 且 MIPI 已使能 */
    {
        static const uint8_t readback_regs[] = {0x0A, 0x0B, 0x12, 0x6C, 0x70, 0x71, 0x72, 0x73, 0x74};

        for (uint32_t i = 0; i < ARRAY_SIZE(readback_regs); i++)
        {
            uint8_t val = 0;
            avdk_err_t ret = bus->read8(bus, readback_regs[i], &val);

            LOGI("f37c readback reg[0x%02x] = 0x%02x, ret=%d\n", readback_regs[i], val, (int)ret);
        }
    }

    return 0;
}

static avdk_err_t f37c_set_ppi(bk_camera_sensor_ctlr_t *controller, uint16_t width, uint16_t height)
{
    bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    AVDK_RETURN_ON_FALSE(csi_sensor, AVDK_ERR_INVAL, TAG, "csi sensor is NULL");

    if (width == 0 || width > WIN_MAX_X || height == 0 || height > WIN_MAX_Y)
    {
        LOGE("%s, %d width: %d, height: %d, fail...\n", __func__, __LINE__, width, height);
        return AVDK_ERR_INVAL;
    }

    bk_mipi_csi_controller_init(width, height, 0x2b, csi_sensor->config.mipi_lanes);
    return 0;
}

static avdk_err_t f37c_set_fps(bk_camera_sensor_ctlr_t *controller, uint16_t fps)
{
    bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    bk_camera_bus_t *bus;
    uint16_t frame_h;

    AVDK_RETURN_ON_FALSE(csi_sensor, AVDK_ERR_INVAL, TAG, "csi sensor is NULL");
    bus = csi_sensor->config.bus;
    AVDK_RETURN_ON_FALSE(bus, AVDK_ERR_INVAL, TAG, "bus is NULL");
    if (fps == 0 || fps > F37C_FPS_BASE)
    {
        return AVDK_ERR_INVAL;
    }

    frame_h = (uint16_t)((F37C_PCLK + F37C_FRAME_W * fps - 1) / (F37C_FRAME_W * fps));
    bus->write8(bus, F37C_REG_FRAME_H_L, frame_h & 0xFF);
    bus->write8(bus, F37C_REG_FRAME_H_H, (frame_h >> 8) & 0xFF);

    /* AE shadow table owns regs 0x22/0x23 on every frame commit; keep it in
     * sync or the AE path rewrites the 30fps default and the fps jumps back. */
    for (unsigned dev_id = 0; dev_id < ISP_DEV_CNT; ++dev_id) {
        for (unsigned port_id = 0; port_id < ISP_PORT_CNT; ++port_id) {
            f37c_DEVICE_S *dev = f37cDev[dev_id][port_id];
            if (dev == NULL) continue;
            dev->snsRegsInfo.snsData[REG_FRAME_H_L].data = frame_h & 0xFF;
            dev->snsRegsInfo.snsData[REG_FRAME_H_H].data = (frame_h >> 8) & 0xFF;
            dev->aeDefault.fullLines = frame_h;
            dev->aeDefault.fps = fps * ISP_SNS_FPS_ACCU;
            dev->aeDefault.maxIntLine = frame_h - F37C_EXPOSURE_MARGIN;
        }
    }
    return AVDK_ERR_OK;
}

/* SOI: reg0x12 bit5=mirror, bit4=flip; Bayer order is unchanged. */
static avdk_err_t f37c_set_orientation(bk_camera_sensor_ctlr_t *controller, uint8_t mask, bool enable)
{
    if (controller == NULL) return AVDK_ERR_INVAL;
    bk_camera_csi_sensor_t *sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    if (!sensor || !sensor->config.bus) return AVDK_ERR_INVAL;
    bk_camera_bus_t *bus = sensor->config.bus;
    uint8_t value = 0;
    avdk_err_t ret = bus->read8(bus, F37C_REG_MIRROR_FLIP, &value);
    if (ret != AVDK_ERR_OK) return ret;
    value = enable ? (value | mask) : (value & (uint8_t)~mask);
    return bus->write8(bus, F37C_REG_MIRROR_FLIP, value);
}
static avdk_err_t f37c_set_hmirror(bk_camera_sensor_ctlr_t *controller, bool enable)
{ return f37c_set_orientation(controller, F37C_MIRROR_BITS, enable); }
static avdk_err_t f37c_set_vflip(bk_camera_sensor_ctlr_t *controller, bool enable)
{ return f37c_set_orientation(controller, F37C_VFLIP_BITS, enable); }

static avdk_err_t f37c_set_format(bk_camera_sensor_ctlr_t *controller, bk_camera_sensor_format_t *format)
{
    bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    AVDK_RETURN_ON_FALSE(csi_sensor, AVDK_ERR_INVAL, TAG, "csi sensor is NULL");
    AVDK_RETURN_ON_FALSE(format, AVDK_ERR_INVAL, TAG, "format is NULL");
    avdk_err_t ret = f37c_set_ppi(controller, format->width, format->height);
    if (ret != AVDK_ERR_OK)
    {
        return ret;
    }
    return f37c_set_fps(controller, format->fps);
}

static avdk_err_t f37c_ctrl(bk_camera_sensor_ctlr_t *controller, uint8_t cmd, uint16_t addr, uint8_t val)
{
    bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    AVDK_RETURN_ON_FALSE(csi_sensor, AVDK_ERR_INVAL, TAG, "csi sensor is NULL");
    bk_camera_bus_t *bus = csi_sensor->config.bus;

    if (cmd == 0) // sensor reg read
    {
        uint8_t dump_val;
        bus->read8(bus, addr, &dump_val);
        LOGI("f37c {%04x, %02x}\n", addr, dump_val);
    }

    if (cmd == 1) // sensor reg write
    {
        uint8_t dump_val;
        bus->read8(bus, addr, &dump_val);
        LOGI("f37c {%04x, %02x} -> {%04x, %02x}\n", addr, dump_val, addr, val);
        bus->write8(bus, addr, val);
    }

    return 0;
}

static const csi_sensor_config_t csi_sensor_f37c =
{
    .name = "f37c",
    .clk = MCLK_24M,
    .mipi_data_type = 0x2b,
    /* default config */
    .default_width = 1920,
    .default_height = 1080,
    .default_fps = 30,
    .id = 0,
    .address = (F37C_WRITE_ADDRESS >> 1),
    .init = f37c_init,
    .detect = jxf37c_detect,
    .set_ppi = f37c_set_ppi,
    .set_fps = f37c_set_fps,
    .reg_ctrl = f37c_ctrl,
};

static const ISP_PUB_ATTR_S f37c_mipi_linear_attr = {
    .pSnsObj      = (void*)&snsF37CObj,
    .ispInputType = INPUT_TYPE_SENSOR,
    .ispMode      = ISP_MODE_RAW,
    .hdrMode      = HDR_MODE_LINEAR,
    /* F37C native bayer is BGGR; keep it decoupled from hmirror/vflip so the
     * ISP port always programs the real sensor phase (RGGB is rejected by the
     * MP channel and swaps R/B on any path that accepts it). */
    .pixelFormat  = PIXEL_FORMAT_BGGR10,
    .snsFps      = 30 * ISP_SNS_FPS_ACCU,
};

static const bk_camera_sensor_format_t f37c_format_array[] = {
    {
        .width = 1920,
        .height = 1080,
        .fps = 30,
        /* Native bayer BGGR; never rewrite this per mirror/flip state. */
        .output_pixel_fmt = BK_PIXEL_FORMAT_BGGR10,
    },
    {
        .width = 1920,
        .height = 1080,
        .fps = 25,
        .output_pixel_fmt = BK_PIXEL_FORMAT_BGGR10,
    },
    {
        .width = 1920,
        .height = 1080,
        .fps = 20,
        .output_pixel_fmt = BK_PIXEL_FORMAT_BGGR10,
    },
    {
        .width = 1920,
        .height = 1080,
        .fps = 15,
        .output_pixel_fmt = BK_PIXEL_FORMAT_BGGR10,
    },
    {
        .width = 1920,
        .height = 1080,
        .fps = 10,
        .output_pixel_fmt = BK_PIXEL_FORMAT_BGGR10,
    },
};

static avdk_err_t f37c_query_support_formats(bk_camera_sensor_ctlr_t *controller, bk_camera_sensor_format_array_t *format_array)
{
    AVDK_RETURN_ON_FALSE(format_array, AVDK_ERR_INVAL, TAG, "format array is NULL");
    format_array->format_array = &f37c_format_array[0];
    format_array->size = ARRAY_SIZE(f37c_format_array);
    return AVDK_ERR_OK;
}

static avdk_err_t f37c_ioctl(bk_camera_sensor_ctlr_t *controller, uint32_t cmd, void *arg)
{
    (void)controller;

    switch (cmd)
    {
        case BK_CAMERA_SENSOR_IOCTL_GET_DEFAULT_CPROC:
        {
            bk_isp_cproc_attr_t *out = (bk_isp_cproc_attr_t *)arg;
            const ISP_CPROC_ATTR_S *src;

            AVDK_RETURN_ON_FALSE(out, AVDK_ERR_INVAL, TAG, "default cproc arg is NULL");
            src = &F37C_1080P_CalibParam.modules.cproc;
            out->enable = src->enable ? 1 : 0;
            out->op_type = src->opType;
            out->manual.brightness = src->manualAttr.brightness;
            out->manual.contrast = src->manualAttr.contrast;
            out->manual.saturation = src->manualAttr.saturation;
            out->manual.hue = src->manualAttr.hue;
            os_memcpy(out->auto_attr.brightness, src->autoAttr.brightness, sizeof(out->auto_attr.brightness));
            os_memcpy(out->auto_attr.contrast, src->autoAttr.contrast, sizeof(out->auto_attr.contrast));
            os_memcpy(out->auto_attr.saturation, src->autoAttr.saturation, sizeof(out->auto_attr.saturation));
            os_memcpy(out->auto_attr.hue, src->autoAttr.hue, sizeof(out->auto_attr.hue));
            return AVDK_ERR_OK;
        }

        case BK_CAMERA_SENSOR_IOCTL_SET_INIT_EXPOSURE:
        {
            /* AOV fast wake: last cycle's converged exposure is deposited here
             * and consumed once by f37c_ApplyInitExposure(). */
            bk_camera_sensor_init_exposure_t *config =
                (bk_camera_sensor_init_exposure_t *)arg;
            AVDK_RETURN_ON_FALSE(config && config->exposure,
                                 AVDK_ERR_INVAL, TAG,
                                 "init exposure is invalid");
            for (unsigned dev_id = 0; dev_id < ISP_DEV_CNT; ++dev_id) {
                for (unsigned port_id = 0; port_id < ISP_PORT_CNT; ++port_id) {
                    f37c_DEVICE_S *dev = f37cDev[dev_id][port_id];
                    if (dev == NULL) continue;
                    dev->init_exposure = config->exposure;
                    dev->init_exposure_valid = true;
                }
            }
            return AVDK_ERR_OK;
        }

        case BK_CAMERA_SENSOR_IOCTL_CHECK_ALIVE:
        {
            /* Used by the fast wake-up path: the sensor keeps its supply and
             * reset across AP power-off, so the chip ID must still match and
             * reg 0x12 must still hold the standby state parked by the
             * keep-alive turn-off. */
            bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
            bk_camera_bus_t *bus = csi_sensor->config.bus;
            uint8_t hb = 0, lb = 0, reg12 = 0;
            avdk_err_t r1 = AVDK_ERR_GENERIC, r2 = AVDK_ERR_GENERIC;
            uint32_t attempt;

            AVDK_RETURN_ON_FALSE(bus, AVDK_ERR_INVAL, TAG, "bus is NULL");

            /* The rails never dropped in keep-alive mode, so the register file
             * is readable as soon as the AP I2C controller is restored. Poll
             * instead of waiting a fixed delay: a healthy sensor answers on the
             * first try, while a really lost one still gets 3 attempts (~3 ms)
             * before the caller falls back to a cold start. */
            for (attempt = 0; attempt < 3; attempt++) {
                hb = 0;
                lb = 0;
                r1 = bus->read8(bus, CHIP_ID_ADDR_HB, &hb);
                r2 = bus->read8(bus, CHIP_ID_ADDR_LB, &lb);
                if (r1 == AVDK_ERR_OK && r2 == AVDK_ERR_OK &&
                    hb == CHIP_ID_VAL_HB && lb == CHIP_ID_VAL_LB) {
                    break;
                }
                if (attempt < 2) {
                    rtos_delay_milliseconds(1);
                }
            }

            if (r1 != AVDK_ERR_OK || r2 != AVDK_ERR_OK ||
                hb != CHIP_ID_VAL_HB || lb != CHIP_ID_VAL_LB) {
                LOGE("check alive: id 0x%02X%02X mismatch, ret=%d/%d\n", hb, lb, r1, r2);
                return AVDK_ERR_GENERIC;
            }

            /* Keep-alive turn-off parks the sensor in standby (0x12 bit6);
             * mirror/flip (bit5/bit4) may also be set, so mask. */
            if (bus->read8(bus, F37C_REG_MIRROR_FLIP, &reg12) != AVDK_ERR_OK ||
                (reg12 & F37C_SLEEP_BIT) == 0) {
                LOGE("check alive: reg12=0x%02x not standby\n", reg12);
                return AVDK_ERR_GENERIC;
            }

            LOGI("check alive ok: id 0x%02X%02X reg12=0x%02x\n", hb, lb, reg12);
            return AVDK_ERR_OK;
        }

        default:
            return AVDK_ERR_UNSUPPORTED;
    }
}

static void *f37c_get_sensor_object(bk_camera_sensor_ctlr_t *controller)
{
    bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    AVDK_RETURN_ON_FALSE(csi_sensor, NULL, TAG, "csi sensor is NULL");
    return (void*)&snsF37CObj;
}

static void *f37c_get_sensor_cfg(bk_camera_sensor_ctlr_t *controller)
{
    bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    AVDK_RETURN_ON_FALSE(csi_sensor, NULL, TAG, "csi sensor is NULL");
    return (void*)csi_sensor->sensor_config;
}

avdk_err_t jxf37c_detect(bk_camera_sensor_handle_t *handle, bk_camera_sensor_config_t *config)
{
    uint8_t hb_id = 0, lb_id = 0;

    AVDK_RETURN_ON_FALSE(config->bus, AVDK_ERR_GENERIC, TAG, "bus is NULL");
    config->bus->write_address = F37C_WRITE_ADDRESS;

    /* disbale camera power */
    BK_LOG_ON_ERR(bk_gpio_enable_output(config->pin_pwdn));
    bk_gpio_set_capacity(config->pin_pwdn, GPIO_DRIVER_CAPACITY_3);

    BK_LOG_ON_ERR(bk_gpio_enable_output(config->pin_reset));
    bk_gpio_set_capacity(config->pin_reset, GPIO_DRIVER_CAPACITY_3);

    bk_gpio_set_output_low(config->pin_reset);
    rtos_delay_milliseconds(20);
    bk_gpio_set_output_high(config->pin_reset);

    bk_gpio_set_output_high(config->pin_pwdn);
    rtos_delay_milliseconds(10);

    config->bus->read8(config->bus, CHIP_ID_ADDR_HB, &hb_id);
    config->bus->read8(config->bus, CHIP_ID_ADDR_LB, &lb_id);

    LOGI("%s, id: 0x%02X%02X\n", __func__, hb_id, lb_id);

    if (hb_id != CHIP_ID_VAL_HB
        || lb_id != CHIP_ID_VAL_LB)
    {
        return AVDK_ERR_GENERIC;
    }

    LOGI("%s success\n", __func__);

    bk_camera_csi_sensor_t *csi_sensor = os_malloc(sizeof(bk_camera_csi_sensor_t));
    AVDK_RETURN_ON_FALSE(csi_sensor, AVDK_ERR_NOMEM, TAG, AVDK_ERR_NOMEM_TEXT);
    os_memset(csi_sensor, 0, sizeof(bk_camera_csi_sensor_t));
    os_memcpy(&csi_sensor->config, config, sizeof(bk_camera_sensor_config_t));

    csi_sensor->ops.init = f37c_init;
    csi_sensor->ops.set_format = f37c_set_format;
    csi_sensor->ops.set_hmirror = f37c_set_hmirror;
    csi_sensor->ops.set_vflip = f37c_set_vflip;
    csi_sensor->ops.reg_ctrl = f37c_ctrl;
    csi_sensor->ops.get_sensor_object = f37c_get_sensor_object;
    csi_sensor->ops.get_sensor_cfg = f37c_get_sensor_cfg;
    csi_sensor->ops.query_support_formats = f37c_query_support_formats;
    csi_sensor->ops.ioctl = f37c_ioctl;

    csi_sensor->isp_pub_attr = &f37c_mipi_linear_attr;
    csi_sensor->sensor_config = &csi_sensor_f37c;
    *handle = (bk_camera_sensor_handle_t)&csi_sensor->ops;

    return AVDK_ERR_OK;
}


BK_CAMERA_SENSOR_DETECT_SECTION(jxf37c_detect, CSI_CAMERA_PORT);

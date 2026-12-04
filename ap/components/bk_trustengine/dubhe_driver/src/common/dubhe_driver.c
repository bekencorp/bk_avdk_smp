/**
 * @if copyright_display
 *      Copyright (C), 2018-2021, Arm Technology (China) Co., Ltd.
 *      All rights reserved
 *
 *      The content of this file or document is CONFIDENTIAL and PROPRIETARY
 *      to Arm Technology (China) Co., Ltd. It is subject to the terms of a
 *      License Agreement between Licensee and Arm Technology (China) Co., Ltd
 *      restricting among other things, the use, reproduction, distribution
 *      and transfer.  Each of the embodiments, including this information and
 *      any derivative work shall retain this copyright notice.
 * @endif
 */

#include <stdint.h>
#include "pal_log.h"
#include "dubhe_event.h"
#include "dubhe_regs.h"
#include "dubhe_aca.h"
#include "dubhe_sca.h"
#include "dubhe_hash.h"
#include "dubhe_trng.h"
#include "dubhe_otp.h"
#include "dubhe_driver.h"
#include "system_hw.h"
#include <modules/pm.h>
#include "bk_misc.h"
#include <driver/int.h>
#include <os/os.h>
#include "sys_driver.h"
#if defined( ARM_CE_DUBHE_OTP )
#include <driver/otp.h>
#endif

unsigned long _g_Dubhe_RegBase;
static int do_dubhe_driver_init( unsigned long dbh_base_addr );
int dubhe_driver_init( unsigned long dbh_base_addr );

static beken_mutex_t s_dubhe_init_mutex = NULL;
/* PM callbacks have been registered. */
static bool dubhe_inited = false;
/* The engine finished initialization and is usable. */
static volatile bool dubhe_ready = false;

static int dubhe_init_lock(void)
{
    uint32_t int_level;

    if ( s_dubhe_init_mutex == NULL ) {
        int_level = rtos_enter_critical();
        if ( s_dubhe_init_mutex == NULL ) {
            if ( rtos_init_mutex( &s_dubhe_init_mutex ) != BK_OK ) {
                s_dubhe_init_mutex = NULL;
                rtos_exit_critical( int_level );
                return -1;
            }
        }
        rtos_exit_critical( int_level );
    }

    rtos_lock_mutex( &s_dubhe_init_mutex );
    return 0;
}

static void dubhe_init_unlock(void)
{
    rtos_unlock_mutex( &s_dubhe_init_mutex );
}

static void dubhe_dma_disable(void)
{
    uint32_t value = 0;

    value = DBH_READ_REGISTER( TOP_CTRL, CLK_CTRL );
    DBH_REG_FLD_SET( CLK_CTRL, DMA_AHB_EN, value, 0 );
    DBH_WRITE_REGISTER( TOP_CTRL, CLK_CTRL, value );
}

int dubhe_clk_enable( dubhe_module_type_t type )
{
    int ret        = 0;
    uint32_t value = 0;

    value = DBH_READ_REGISTER( TOP_CTRL, CLK_CTRL );
    switch ( type ) {
    case DBH_MODULE_HASH:
        DBH_REG_FLD_SET( CLK_CTRL, HASH_EN, value, 1 );
        break;
    case DBH_MODULE_SCA:
        DBH_REG_FLD_SET( CLK_CTRL, SCA_EN, value, 1 );
        break;
    case DBH_MODULE_ACA:
        DBH_REG_FLD_SET( CLK_CTRL, ACA_EN, value, 1 );
        break;
    case DBH_MODULE_OTP:
        DBH_REG_FLD_SET( CLK_CTRL, OTP_EN, value, 1 );
        break;
    case DBH_MODULE_TRNG:
        DBH_REG_FLD_SET( CLK_CTRL, TRNG_EN, value, 1 );
        break;
    default:
        PAL_LOG_ERR( "invalid dubhe module %d\n", type );
        ret = -1;
        return ret;
    }

    DBH_WRITE_REGISTER( TOP_CTRL, CLK_CTRL, value );

    return ret;
}

int dubhe_clk_disable( dubhe_module_type_t type )
{
    int ret        = 0;
    uint32_t value = 0;

    value = DBH_READ_REGISTER( TOP_CTRL, CLK_CTRL );
    switch ( type ) {
    case DBH_MODULE_HASH:
        DBH_REG_FLD_SET( CLK_CTRL, HASH_EN, value, 0 );
        break;
    case DBH_MODULE_SCA:
        DBH_REG_FLD_SET( CLK_CTRL, SCA_EN, value, 0 );
        break;
    case DBH_MODULE_ACA:
        DBH_REG_FLD_SET( CLK_CTRL, ACA_EN, value, 0 );
        break;
    case DBH_MODULE_OTP:
        DBH_REG_FLD_SET( CLK_CTRL, OTP_EN, value, 0 );
        break;
    case DBH_MODULE_TRNG:
        DBH_REG_FLD_SET( CLK_CTRL, TRNG_EN, value, 0 );
        break;
    default:
        PAL_LOG_ERR( "invalid dubhe module %d\n", type );
        ret = -1;
        return ret;
    }

    DBH_WRITE_REGISTER( TOP_CTRL, CLK_CTRL, value );

    return ret;
}

static int dubhe_lv_enter(uint64_t sleep_time, void *args)
{
    dubhe_driver_cleanup();
    return 0;
}

static int dubhe_lv_exit(uint64_t sleep_time, void *args)
{
    int ret = do_dubhe_driver_init(SOC_SHANHAI_BASE);

    if ( ret != 0 ) {
        /*
         * This callback runs with interrupts disabled, so no RTOS mutex
         * may be taken here.  Only poke the power bit and let the next
         * dubhe_driver_init() retry from task context.
         */
        sys_ll_set_cpu_power_sleep_wakeup_pwd_encp( 1 );
        dubhe_ready = false;
    } else {
        dubhe_ready = true;
    }

    return ret;
}

static void dubhe_lv_init(void)
{
    pm_cb_conf_t enter = {dubhe_lv_enter, NULL};
    pm_cb_conf_t exit = {dubhe_lv_exit, NULL};
    bk_pm_sleep_register_cb(PM_MODE_LOW_VOLTAGE, PM_DEV_ID_SECURE_WORLD, &enter, &exit);
}

static void te200_isr(void)
{
	extern int dubhe_intr_handler( void );
	dubhe_intr_handler();
}

static int do_dubhe_driver_init( unsigned long dbh_base_addr )
{
    if (sys_ll_get_cpu_power_sleep_wakeup_pwd_encp() != 0) {
        sys_ll_set_cpu_power_sleep_wakeup_pwd_encp(0);
        bk_delay_us(100);
    }

#if defined( ARM_CE_DUBHE_OTP )
    /*
     * The TrustEngine OTP driver waits for the OTP init-done flag without a
     * timeout, so the macrocell must be powered before any TrustEngine
     * sub-module is initialized.  Do it first so a power-on failure leaves
     * the engine untouched and the caller can retry.
     */
    if (bk_otp_power_on( ) != BK_OK) {
        return BK_ERR_OTP_INIT_FAIL;
    }
#endif

    _g_Dubhe_RegBase = dbh_base_addr;

#if !defined(TEE_M)
    bk_int_isr_register(INT_SRC_ENC_SEC,  te200_isr,  NULL);
    sys_drv_int_enable(ENCP_SEC_INTERRUPT_CTRL_BIT);
#endif

#if DUBHE_SECURE
    dubhe_dma_disable();
#endif

#if defined( ARM_CE_DUBHE_ACA )
    dubhe_aca_driver_init( );
#endif
#if defined( ARM_CE_DUBHE_HASH )
    dubhe_clk_enable( DBH_MODULE_HASH );
    arm_ce_hash_driver_init( );
#endif
#if defined( ARM_CE_DUBHE_SCA )
    arm_ce_sca_driver_init( );
#endif
#if defined( ARM_CE_DUBHE_TRNG )
    arm_ce_trng_driver_init( );
#endif
#if defined( ARM_CE_DUBHE_OTP )
    arm_ce_otp_driver_init( );
#endif

#if defined( DUBHE_FOR_RUNTIME )
    dubhe_event_init( );
#endif

    return 0;
}

int dubhe_driver_init( unsigned long dbh_base_addr )
{
    int ret = 0;

    if (dubhe_init_lock() != 0) {
        return BK_FAIL;
    }

    if ((dubhe_ready == false) || (sys_ll_get_cpu_power_sleep_wakeup_pwd_encp() != 0)) {
        if (sys_ll_get_cpu_power_sleep_wakeup_pwd_encp() != 0) {
            sys_ll_set_cpu_power_sleep_wakeup_pwd_encp(0);
            bk_delay_us(500); //for power-on init, bk7239n need more delay before dubhe can work correctly
        }

        ret = do_dubhe_driver_init(dbh_base_addr);
        if (ret == 0) {
            if (dubhe_inited == false) {
                dubhe_lv_init();
                dubhe_inited = true;
            }
            dubhe_ready = true;
        } else {
            /* Restore power-down so the next call retries instead of
             * skipping a rebuild with a half-initialized engine. */
            sys_ll_set_cpu_power_sleep_wakeup_pwd_encp(1);
            dubhe_ready = false;
        }
    }

    dubhe_init_unlock();
    return ret;
}

void dubhe_driver_cleanup( void )
{

#if !defined(TEE_M)
    sys_drv_int_disable(ENCP_SEC_INTERRUPT_CTRL_BIT);
    bk_int_isr_unregister(INT_SRC_ENC_SEC);
#endif

#if defined( ARM_CE_DUBHE_ACA )
    dubhe_aca_driver_cleanup( );
    extern void mbedtls_dubhe_cleanup( );
    mbedtls_dubhe_cleanup( );
#endif

    dubhe_event_cleanup( );
    //bk_delay_us(100);
    dubhe_ready = false;
    sys_ll_set_cpu_power_sleep_wakeup_pwd_encp(1);
}

/*************************** The End Of File*****************************/

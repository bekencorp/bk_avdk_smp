/*
 * Copyright (C), 2018-2019, Arm Technology (China) Co., Ltd.
 * All rights reserved
 *
 * The content of this file or document is CONFIDENTIAL and PROPRIETARY
 * to Arm Technology (China) Co., Ltd. It is subject to the terms of a
 * License Agreement between Licensee and Arm Technology (China) Co., Ltd
 * restricting among other things, the use, reproduction, distribution
 * and transfer.  Each of the embodiments, including this information and,,
 * any derivative work shall retain this copyright notice.
 */

#include "soc/bk7259/reg_base.h"
#include "partitions.h"
#include "sdkconfig.h"
#include "ram_regions.h"


OUTPUT_FORMAT("elf32-littlearm", "elf32-bigarm", "elf32-littlearm")

#define __MSP_STACK_SIZE_BYTES (4 << 10)
__MSP_STACK_SIZE = __MSP_STACK_SIZE_BYTES;
#if (CONFIG_SPE)
#if (CONFIG_SOC_SMP)
__MIN_HEAP_SIZE  = (64 << 10);  /* SMP: two cores use more RAM for stacks */
#else
__MIN_HEAP_SIZE  = (86 << 10);
#endif
#else
#if (CONFIG_SOC_SMP)
__MIN_HEAP_SIZE  = (16 << 10);  /* SMP NS: ~18KB heap after SPE carve-out */
#elif (CONFIG_SECURITY_FIRMWARE)
/*
 * BK7259 secure-boot single-core (CONFIG_SOC_SMP=n) Non-Secure app: the NS RAM
 * is the SPE-carved remainder (CONFIG_CP_RAM_SIZE - CONFIG_CP_SPE_RAM_SIZE),
 * not the whole SRAM. The default non-SMP NS heap of 50KB does not fit after
 * .data/.bss/.ramcode/stack, tripping the "Heap smaller than minimize size"
 * link assert. Use the same modest heap floor as the SMP-NS case (post
 * SPE carve-out), which is what this secure-boot layout actually has room for.
 */
__MIN_HEAP_SIZE  = (16 << 10);
#else
__MIN_HEAP_SIZE  = (50 << 10);
#endif
#endif
PERSIST_MEM_AREA_SIZE = 4;
REBOOT_TAG_AREA_SIZE = 4;

#if CONFIG_MPU
__MPU_PROTECT_SIZE = 0x20;
#else
__MPU_PROTECT_SIZE = 0x0;
#endif

/*****************************************************************************
The follow four shared memory address area mapping to the same physical memory
    0x08000000 ~ 0x080a0000  ---- instruction area, recommend put sram code
    0x18000000 ~ 0x180a0000  ---- instruction area, recommend put sram code
    0x28000000 ~ 0x280a0000  ---- data area, recommend put sram data
    0x38000000 ~ 0x380a0000  ---- data area, recommend put sram data
******************************************************************************/

#if CONFIG_SPE
#define __CP_APP_NS_ADDR_OFFSET 0x0
#else
#define __CP_APP_NS_ADDR_OFFSET 0x10000000
#endif

__CP_APP_IRAM_OFFSET = 0x00000000;

#if CONFIG_SRAM_DIRECT_ADDR
__CP_APP_RAM_OFFSET = 0x04000000 + __CP_APP_NS_ADDR_OFFSET;
#else
__CP_APP_RAM_OFFSET = 0x0 + __CP_APP_NS_ADDR_OFFSET;
#endif

#if CONFIG_SPE
__CP_APP_RAM_BASE = CONFIG_CP_RAM_ADDR + __CP_APP_RAM_OFFSET;
__CP_APP_RAM_SIZE = CONFIG_CP_RAM_SIZE;
#else
__CP_APP_RAM_BASE = CONFIG_CP_RAM_ADDR + __CP_APP_RAM_OFFSET + CONFIG_CP_SPE_RAM_SIZE;
__CP_APP_RAM_SIZE = CONFIG_CP_RAM_SIZE - CONFIG_CP_SPE_RAM_SIZE;
#endif

__CP_SWAP_BASE = CONFIG_SWAP_ADDR + __CP_APP_RAM_OFFSET;

__CP_APP_IRAM_BASE = __CP_APP_RAM_BASE - __CP_APP_IRAM_OFFSET;
__CP_APP_IRAM_SIZE = __CP_APP_RAM_SIZE;

MEMORY
{
  FLASH (rx)            : ORIGIN = (SOC_FLASH_DATA_BASE + CONFIG_CP_VIRTUAL_PARTITION_OFFSET), LENGTH = CONFIG_CP_VIRTUAL_PARTITION_SIZE
  IRAM (rx)             : ORIGIN = __CP_APP_IRAM_BASE, LENGTH = __CP_APP_IRAM_SIZE
  RAM (rw)              : ORIGIN = __CP_APP_RAM_BASE, LENGTH = __CP_APP_RAM_SIZE
  SWAP (rw)             : ORIGIN = __CP_SWAP_BASE, LENGTH = CONFIG_SWAP_SIZE

#if CONFIG_PSRAM
#if (CONFIG_PSRAM_AS_SYS_MEMORY)
  /* CP image uses CP_PSRAM_HEAP from partitions/ram_regions.h */
  PSRAM_HEAP (rw)       : ORIGIN = CONFIG_CP_PSRAM_HEAP_ADDR, LENGTH = CONFIG_CP_PSRAM_HEAP_SIZE
#endif
#if (CONFIG_CPU0_PSRAM_SECTION_ADDR)
  PSRAM_SECTION (rw)    : ORIGIN = CONFIG_CPU0_PSRAM_SECTION_ADDR, LENGTH = CONFIG_CPU0_PSRAM_SECTION_SIZE
#endif
#endif
}

/* Dedicated AP MBIST/MCHECK stub window: fixed physical address 0x2805_C000
 * (4 KB), right below the CP stacks and outside the heap. Expressing it
 * through __CP_APP_RAM_OFFSET keeps the same physical location in every
 * build: 0x2C05_C000 for a Secure CP (SPE=1) and 0x3C05_C000 for the
 * Non-Secure TF-M CP (SPE=0). The ft_test stub payloads are linked for the
 * 0x2C05_C000 CPU alias, so the physical address must not move. */
/* The fixed 4 KB window is only usable when it also fits below the CP stacks
 * that sit at the top of RAM: 0x2805C000 + 4 KB + CP stacks (2 x 4 KB for SMP,
 * 4 KB otherwise). Smaller CP RAM layouts (for example test/platform with
 * 0x4F000, or app_ab with 0x5E800) must not reserve it; the weak
 * __ap_mbist_stub_start reference then resolves to 0 and the driver skips the
 * sweep at run time. */
#if (CONFIG_SOC_SMP)
#define __CP_STACK_TOTAL_SIZE (__MSP_STACK_SIZE_BYTES * 2)
#else
#define __CP_STACK_TOTAL_SIZE __MSP_STACK_SIZE_BYTES
#endif

#if CONFIG_AP_MBIST_ENABLE && \
    ((CONFIG_CP_RAM_ADDR + CONFIG_CP_RAM_SIZE) >= (0x2805C000 + 0x1000 + __CP_STACK_TOTAL_SIZE))
#define __AP_MBIST_STUB_RESERVED 1
#else
#define __AP_MBIST_STUB_RESERVED 0
#endif

#if __AP_MBIST_STUB_RESERVED
__AP_MBIST_STUB_SIZE = 0x1000;
/* Use preprocessor constants here, not linker symbols: a symbol in the .heap
 * size expression makes ld evaluate _heap_start as section-relative and the
 * whole RAM region ends up in .heap. */
#if CONFIG_SRAM_DIRECT_ADDR
#define __AP_MBIST_STUB_ALIAS (0x04000000 + __CP_APP_NS_ADDR_OFFSET)
#else
#define __AP_MBIST_STUB_ALIAS (0x0 + __CP_APP_NS_ADDR_OFFSET)
#endif
#define __AP_MBIST_STUB_ADDR (0x2805C000 + __AP_MBIST_STUB_ALIAS)
/* Space kept below the end of CP RAM for the stub window and the CP stacks. */
#define __CP_HEAP_TAIL_SIZE ((CONFIG_CP_RAM_ADDR + CONFIG_CP_RAM_SIZE) - 0x2805C000)
#else
__AP_MBIST_STUB_SIZE = 0x0;
/* Without the stub window only the CP stacks are kept below the RAM end. */
#define __CP_HEAP_TAIL_SIZE __CP_STACK_TOTAL_SIZE
#endif

#if (CONFIG_SOC_SMP)
ENTRY(Reset_Handler_Core0)
PROVIDE(Reset_Handler = Reset_Handler_Core0);
#else
ENTRY(Reset_Handler)
#endif

SECTIONS
{
    ASSERT((. == ALIGN(512)), "vector table address align fault.")
    .vectors :
    {
#if (CONFIG_SOC_SMP)
        __vector_core0_table = .;
        KEEP(*(.vectors_core0))
#else
        __vector_table = .;
        KEEP(*(.vectors))
#endif
        *(.fix.reset_entry)
    } > FLASH

    .gnu.sgstubs ALIGN(32) : ALIGN(32)
    {
        *(.gnu.sgstubs*)
        . = ALIGN(32);
    } > FLASH

    .cli_cmds_table ALIGN(32) : ALIGN(32)
    {
        PROVIDE(_cli_cmds_start = .);
        KEEP(*(.cli_cmdtabl))
        KEEP(*(.cli_cmdtabl*))
        PROVIDE(_cli_cmds_end = .);
    } > FLASH

    .text :
    {
        . = ALIGN(4);
        _stext = .;

        . = ALIGN(8);
        __periph_init_start = .;
        KEEP(*(SORT(.dev_init_fn*)))
        __periph_init_end = .;
        . = ALIGN(8);

        . = ALIGN(8);
        __comp_init_start = .;
        KEEP(*(SORT(.comp_init_fn*)))
        __comp_init_end = .;
        . = ALIGN(8);

        . = ALIGN(8);
        __app_init_start = .;
        KEEP(*(SORT(.app_init_fn*)))
        __app_init_end = .;
        . = ALIGN(8);

#if (CONFIG_WIFI_IRAM_OPT_LEVEL >= 2)
        EXCLUDE_FILE (
            /* OS (FreeRTOS) (WiFi Tier2: resident in SRAM when level >= 2) */
            *libos_source.a:tasks.c.obj
            *libos_source.a:queue.c.obj
            *libos_source.a:list.c.obj
            *libos_source.a:timers.c.obj
            *libos_source.a:port.c.obj
            *rtos_pub.c.obj
            *heap_4.c.obj
            *mem_arch.c.obj
            /* Interrupt handling */
            *arch_interrupt.c.obj
            *interrupts.c.obj
            /* WiFi RX / list / RF */
            *rxl_hwdesc.c.obj
            *rxl_cntrl.c.obj
            *co_list.c.obj
            *rf_cntrl.c.obj
#if (CONFIG_WIFI_IRAM_OPT_LEVEL >= 3)
            /* lwIP (WiFi Tier3: resident in SRAM when level >= 3) */
            *liblwip_intf_v2_1.a:wlanif.c.obj
            *liblwip_intf_v2_1.a:pbuf.c.obj
#endif
        ) *(.text .text.* .rodata .rodata.*)
#else
        *(.text .text.* .rodata .rodata.*)
#endif
#if (CONFIG_WIFI_IRAM_OPT_LEVEL < 2)
        *(.iram2 .iram2.*)    /* Tier2 stays in FLASH below level 2 */
#endif
#if (CONFIG_WIFI_IRAM_OPT_LEVEL < 3)
        *(.iram3 .iram3.*)    /* Tier3 stays in FLASH below level 3 */
#endif

        . = ALIGN(4);
        __devconfig_start = .;
        *(".devconfig.*")
        KEEP(*(SORT_BY_NAME(".devconfig*")))
        __devconfig_end = .;

        . = ALIGN(4);
        __apps_start = .;
        KEEP (*(.apps_data))
        __apps_end = .;

        _etext = .;
        . = ALIGN(4);
    } > FLASH

    .a_device_null :
    {
      KEEP(*(.a_deviceobj_null))
    } > FLASH

    .a_devices :
    {
      __device_start = .;
      KEEP(*(.a_deviceobj_*))
      __device_end = .;
    } > FLASH

    .a_init_entries :
    {
      __a_init_start = .;
      KEEP(*(.a_init_entry_*))
      __a_init_end = .;
    } > FLASH

    /* Factory CP image drives the external QSPI SPI-NAND itself; the device
     * descriptor registry lives in this section (see qspi_nand_dev.h). */
    .qspi_nand_device_list ALIGN(4) : ALIGN(4)
    {
      __qspi_nand_device_array_start = .;
      KEEP(*(.qspi_nand_device_list.*))
      __qspi_nand_device_array_end = .;
    } > FLASH

    .avdk_ipc :
    {
      __start_ipc_chan_reg = .;
      KEEP(*(.ipc_chan_reg*))
      __stop_ipc_chan_reg = .;
    } > FLASH

    .ARM.extab :
    {
        *(.ARM.extab* .gnu.linkonce.armextab.*)
        . = ALIGN(4);
    } > FLASH

    __exidx_start = .;
    .ARM.exidx :
    {
        *(.ARM.exidx* .gnu.linkonce.armexidx.*)
    } > FLASH
    __exidx_end = .;

    .copy.table :
    {
        . = ALIGN(4);
        __copy_table_start__ = .;
        LONG (__iram_flash_begin)
        LONG (__iram_start__)
        LONG ((__iram_end__ - __iram_start__) / 4)

        LONG (__data_flash_begin)
        LONG (__data_start__)
        LONG ((__data_end__ - __data_start__) / 4)

#if (CONFIG_CPU0_PSRAM_SECTION_ADDR)
        LONG (__psram_text)
        LONG (__psram_data_start__)
        LONG ((__psram_data_end__ - __psram_data_start__) / 4)
#endif
        __copy_table_end__ = .;
    } > FLASH

    .zero.table :
    {
        . = ALIGN(4);
        __zero_table_start__ = .;
        LONG (_bss_start)
        LONG ((_bss_end - _bss_start) / 4)
        LONG (_heap_start)
        LONG ((_heap_end - _heap_start) / 4)
        LONG (_swap_start)
        LONG ((_swap_end - _swap_start) / 4)
        /* Add each additional bss section here */
#if (CONFIG_CPU0_PSRAM_SECTION_ADDR)
        LONG (__psram_bss_start__)
        LONG ((__psram_bss_end__ - __psram_bss_start__) / 4)
#endif
        __zero_table_end__ = .;
    } > FLASH

    .iram :
    {
        . = ALIGN(512);
        PROVIDE(__iram_flash_begin = LOADADDR(.iram));
        __iram_start__ = .;

        *(.itcm)
        *(.itcm_sec_code)
        *(.iram)
#if (CONFIG_WIFI_IRAM_OPT_LEVEL >= 2)
        *(.iram2 .iram2.*)    /* WiFi Tier2: resident in SRAM when level >= 2 */
#endif
#if (CONFIG_WIFI_IRAM_OPT_LEVEL >= 3)
        *(.iram3 .iram3.*)    /* WiFi Tier3: resident in SRAM when level >= 3 */
#endif
        *(.interrupt)
        KEEP(*(.interrupt.text*))

#if (CONFIG_WIFI_IRAM_OPT_LEVEL >= 2)
       /* OS (FreeRTOS) (WiFi Tier2: resident in SRAM when level >= 2) */
        *libos_source.a:tasks.c.obj*(.text .text.* .rodata .rodata.*)
        *libos_source.a:queue.c.obj*(.text .text.* .rodata .rodata.*)
        *libos_source.a:list.c.obj*(.text .text.* .rodata .rodata.*)
        *libos_source.a:timers.c.obj*(.text .text.* .rodata .rodata.*)
        *libos_source.a:port.c.obj*(.text .text.* .rodata .rodata.*)
        *rtos_pub.c.obj*(.text .text.* .rodata .rodata.*)
        *heap_4.c.obj*(.text .text.* .rodata .rodata.*)
        *mem_arch.c.obj*(.text .text.* .rodata .rodata.*)
        /* Interrupt handling */
        *arch_interrupt.c.obj*(.text .text.* .rodata .rodata.*)
        *interrupts.c.obj*(.text .text.* .rodata .rodata.*)
        /* WiFi RX / list / RF */
        *rxl_hwdesc.c.obj*(.text .text.* .rodata .rodata.*)
        *rxl_cntrl.c.obj*(.text .text.* .rodata .rodata.*)
        *co_list.c.obj*(.text .text.* .rodata .rodata.*)
        *rf_cntrl.c.obj*(.text .text.* .rodata .rodata.*)
#endif
#if (CONFIG_WIFI_IRAM_OPT_LEVEL >= 3)
        /* lwIP WLAN netif + pbuf (WiFi Tier3: resident in SRAM when level >= 3) */
        *liblwip_intf_v2_1.a:wlanif.c.obj*(.text .text.* .rodata .rodata.*)
        *liblwip_intf_v2_1.a:pbuf.c.obj*(.text .text.* .rodata .rodata.*)
#endif

        . = ALIGN(4);
        __iram_end__ = .;
    } > IRAM AT > FLASH

    .ramcode :
    {
        . = . +  SIZEOF(.iram);
        . = ALIGN(512);
    } > RAM AT > FLASH

    .data :
    {
        PROVIDE(__etext = LOADADDR(.data));
        PROVIDE(__data_flash_begin = LOADADDR(.data));

        . = ALIGN(4);
        __data_start__ = .;

        . = ALIGN(512);
        KEEP(*(.vectors_iram))

#if CONFIG_SOC_SMP
        . = ALIGN(512);
        __vector_core1_table = .;
        KEEP(*(.vectors_core1))
#endif

#ifdef CONFIG_GCOV
        /* added in template for gcov: */
        PROVIDE_HIDDEN (__init_array_start = .);
        KEEP (*(SORT(.init_array.*)))
        KEEP (*(.init_array*))
        PROVIDE_HIDDEN (__init_array_end = .);
        . = ALIGN(4);
#endif

        *(.dtcm)
        *(.dtcm_section*)
        *(.dtcm_sec_data*)
        *(.data)
        *(".data.*")
        *(.sdata)

        *(.video_spec_data*)
        *(.gnu.linkonce.d*)
        . = ALIGN(4);
        __data_end__ = .;
    } > RAM AT > FLASH

    _data_flash_begin = __data_flash_begin;
    _data_ram_begin = __data_start__;
    _data_ram_end = .;

    s_rom_end = LOADADDR(.data) + SIZEOF(.data);

    .uninitialized (NOLOAD):
    {
        . = ALIGN(32);
        __uninitialized_start = .;
        *(.uninitialized)
        *(".uninitialized.*")
        *(.noinit)
        *(.noinit*)
        KEEP(*(.keep.uninitialized))
        . = ALIGN(32);
        __uninitialized_end = .;
    } > RAM

    .PERSIST_MEM : ALIGN(4)
    {
        __persist_mem__ = .;
        . += PERSIST_MEM_AREA_SIZE;
    } > RAM

    .REBOOT_TAG : ALIGN(4)
    {
        __reboot_tag__ = .;
        . += REBOOT_TAG_AREA_SIZE;
    } > RAM

    .bss (NOLOAD):
    {
        . = ALIGN(4);
        _bss_start = .;
        *(.bss)
        *(.bss*)
        *(COMMON)

        . = ALIGN(4);
        _bss_end = .;
    } > RAM

    bss_size = _bss_end - _bss_start;

#if (CONFIG_SOC_SMP)
    _msp_total_size = __MSP_STACK_SIZE * 2;
#else
    _msp_total_size = __MSP_STACK_SIZE;
#endif

    .heap (COPY) :
    {
        . = ALIGN(8);
        _heap_start = .;
        /* The heap ends below the stub window (when present) or below the CP
         * stacks. The tail is a preprocessor constant so _heap_start stays
         * absolute in this expression. */
        . = . + (ORIGIN(RAM) + LENGTH(RAM) - __CP_HEAP_TAIL_SIZE - _heap_start - 8); /* 8 bytes for boundary protection */
        . = ALIGN(8);
        _heap_end = .;
    } > RAM

#if __AP_MBIST_STUB_RESERVED
    /* AP MBIST/MCHECK stub window: fixed physical 0x2805C000 (4 KB), right
     * below the CP stacks and outside the heap (NOLOAD). The ft_test stub
     * payloads are linked for the 0x2C05C000 CPU alias. */
    .ap_mbist_stub (__AP_MBIST_STUB_ADDR) (NOLOAD) :
    {
        . = ALIGN(1024);
        __ap_mbist_stub_start = .;
        . = . + __AP_MBIST_STUB_SIZE;
        __ap_mbist_stub_end = .;
    } > RAM
#endif

#if (CONFIG_SOC_SMP)
    .stack_core1 (ORIGIN(RAM) + LENGTH(RAM) - __MSP_STACK_SIZE * 2) (COPY) :
    {
        . = ALIGN(8);
        _sstack_core1 = .;
        __StackLimitCore1 = .;
        . = . + __MSP_STACK_SIZE;
        . = ALIGN(8);
        __StackTopCore1 = .;
        _estack_core1 = .;
        _estack_cpu1 = _estack_core1;
    } > RAM

    .stack_core0 (ORIGIN(RAM) + LENGTH(RAM) - __MSP_STACK_SIZE) (COPY) :
    {
        . = ALIGN(8);
        _sstack_core0 = .;
        __StackLimitCore0 = .;
        . = . + __MSP_STACK_SIZE;
        . = ALIGN(8);
        __StackTopCore0 = .;
        _estack_core0 = .;
        _estack_cpu0 = _estack_core0;
        __StackTop = __StackTopCore0;
    } > RAM
#else
    .stack (ORIGIN(RAM) + LENGTH(RAM) - __MSP_STACK_SIZE) (COPY) :
    {
        . = ALIGN(8);
        _sstack = .;
        __StackLimit = .;
        __StackLimitCore0 = .;
        . = . + __MSP_STACK_SIZE;
        . = ALIGN(8);
        __StackTopCore0 = .;
        __StackTop = .;
        _estack = .;
    } > RAM
#endif

    .swap (NOLOAD):
    {
        . = ALIGN(8);
        _swap_start = .;
        _shared_memory_start = .;
        * (.shared_memory)
        * (.shared_memory*)
        _shared_memory_end = .;
        * (.swap_data)
        * (.swap_data*)
        . = ALIGN(8);
        _swap_end = .;
    } > SWAP

#if (CONFIG_CPU0_PSRAM_SECTION_ADDR)
    .psram.data :
    {
        . = ALIGN(4);
        PROVIDE(__psram_text = LOADADDR(.psram.data));
        __psram_data_start__ = .;

        *(.psram.data)
        *(.psram.data*)

        . = ALIGN(4);
        __psram_data_end__ = .;
    } > PSRAM_SECTION AT > FLASH

    .psram.bss (NOLOAD):
    {
        . = ALIGN(4);
        __psram_bss_start__ = .;
        *(.psram.bss)
        *(.psram.bss*)
        . = ALIGN(4);
        __psram_bss_end__ = .;
    } > PSRAM_SECTION
#endif

    /* Set stack top to end of RAM, and stack limit move down by
     * size of stack_dummy section */
    __MSPTop = ORIGIN(RAM) + LENGTH(RAM);
    __MSPLimit = __MSPTop - __MSP_STACK_SIZE;

    ASSERT((s_rom_end < ORIGIN(FLASH) + LENGTH(FLASH)), "ROM overflow!!!")
    ASSERT(((ORIGIN(RAM) + LENGTH(RAM)) > (_heap_start + __MSP_STACK_SIZE + 8)), "Stack overflowed with bss")
    ASSERT(((_heap_end - _heap_start) >= __MIN_HEAP_SIZE), "Heap smaller than minimize size!!!")
#if __AP_MBIST_STUB_RESERVED
    ASSERT((__ap_mbist_stub_start == __AP_MBIST_STUB_ADDR), "AP MBIST stub window must stay at the fixed physical address 0x2805C000")
    ASSERT((__ap_mbist_stub_end - __ap_mbist_stub_start) == 0x1000, "AP MBIST stub window size mismatch")
    ASSERT((__ap_mbist_stub_end <= (ORIGIN(RAM) + LENGTH(RAM) - __CP_STACK_TOTAL_SIZE)), "AP MBIST stub window overlaps the CP stacks")
#endif
    ASSERT((_shared_memory_end - _shared_memory_start) == 1024, ".shared_memory sections must be 1024 bytes!!!")
#if (CONFIG_SOC_SMP)
    PROVIDE(_estack_cpu0 = _estack_core0);
    PROVIDE(_estack_cpu1 = _estack_core1);
    PROVIDE(__StackTop = __StackTopCore0);
#endif
}
//eof


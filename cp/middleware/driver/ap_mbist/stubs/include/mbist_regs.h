#pragma once

#include <stdint.h>

#define REG32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))

#define AP_SYS_CFG_BASE  0x48000000u
#define AP_MCHK_BASE     0x48010000u

#define AP_SYS_CFG(idx) REG32(AP_SYS_CFG_BASE + ((uint32_t)(idx) * 4u))
#define AP_MCHK(idx)    REG32(AP_MCHK_BASE + ((uint32_t)(idx) * 4u))

/* Completion handshake read by the CP. Each stub writes the first word of its
 * own CP-SRAM data window, reserved as .stub_status by the stub linker script.
 * SRAM is used instead of an AP SYS_CFG register because 0x28/0x29 are real
 * GPU buffer registers, not scratch. The fault handler writes a different
 * magic so WFI alone is not success. */
extern volatile uint32_t __stub_status__;
#define MBIST_STATUS_REG   (__stub_status__)
#define MBIST_DONE_MAGIC   ((CPU_ID == 3) ? 0x5A0D0003u : 0x5A0D0002u)
#define MBIST_FAULT_MAGIC  0xFA17C0DEu

static inline void mbist_dsb(void)
{
    __asm volatile ("dsb 0xF" ::: "memory");
}

static inline void mbist_wfi(void)
{
    __asm volatile ("wfi");
}

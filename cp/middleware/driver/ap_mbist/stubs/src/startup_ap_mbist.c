#include <stdint.h>

#include "mbist_regs.h"

extern uint32_t __INITIAL_SP;
extern uint32_t __data_load_start__;
extern uint32_t __data_start__;
extern uint32_t __data_end__;
extern uint32_t __bss_start__;
extern uint32_t __bss_end__;

int mbist_main(void);

void Reset_Handler(void);
void Default_Handler(void);
void NMI_Handler(void) __attribute__((weak, alias("Default_Handler")));
void HardFault_Handler(void) __attribute__((weak, alias("Default_Handler")));

__attribute__((section(".isr_vector"), used))
const void *g_ap_mbist_vectors[] = {
    &__INITIAL_SP,
    Reset_Handler,
    NMI_Handler,
    HardFault_Handler,
};

#if CPU_ID == 2
#define L2C_PL310_BASE 0xA0000000u
#define L2C_REG(addr)  REG32(L2C_PL310_BASE + (addr))

static void l2_cache_init(void)
{
    if (!L2C_REG(0x100u)) {
        L2C_REG(0x104u) = 0x02020000u;
    }

    L2C_REG(0x0C00u) = 0x0u;
    L2C_REG(0x0220u) = 0x1FFu;
    L2C_REG(0x0214u) = 0x1FFu;
    L2C_REG(0x077Cu) = 0xFFFFu;
    while (L2C_REG(0x077Cu) != 0u) {
    }
    L2C_REG(0x0220u) = 0x1FFu;
    L2C_REG(0x0100u) = 0x1u;
}

static void l2_cache_active(void)
{
    const uint32_t cached_base = 0x28140000u;

    REG32(0xE000ED94u) = 0x0u;          /* MPU->CTRL */
    REG32(0xE000EDC0u) = 0xFFF44F44u;   /* MPU->MAIR0 */
    REG32(0xE000ED98u) = 0x0u;          /* MPU->RNR */
    REG32(0xE000ED9Cu) = cached_base | (0x1u << 1);
    REG32(0xE000EDA0u) = (cached_base + 0x1FFE0u) | (0x02u << 1) | 0x1u;
    REG32(0xE000ED94u) = 0x7u;
    mbist_dsb();

    /* L2 data RAM sample: 8 ways x 4 banks, 32 writes total.
     * Way stride 0x4000 is one 16 KB way, so a fixed set walks way0..7;
     * bank stride 0x20 is one cache line and bank = PA[6:5], set = PA[13:5],
     * so the bank loop visits set0..3 and all four data-RAM banks.
     * Full tag-RAM coverage stays in l2_cache_init() (0x77C invalidate by way). */
    for (uint32_t way = 0u; way < 8u; way++) {
        for (uint32_t bank = 0u; bank < 4u; bank++) {
            REG32(cached_base + (way * 0x4000u) + (bank * 0x20u)) = 0x1u;
        }
    }
}
#endif

void Reset_Handler(void)
{
    uint32_t *src = &__data_load_start__;
    uint32_t *dst = &__data_start__;

    while (dst < &__data_end__) {
        *dst++ = *src++;
    }

    for (dst = &__bss_start__; dst < &__bss_end__; dst++) {
        *dst = 0u;
    }

#if CPU_ID == 2
    l2_cache_init();
    l2_cache_active();
#endif

    (void)mbist_main();

    for (;;) {
        mbist_wfi();
    }
}

void Default_Handler(void)
{
    MBIST_STATUS_REG = MBIST_FAULT_MAGIC;
    mbist_dsb();

    for (;;) {
        mbist_wfi();
    }
}

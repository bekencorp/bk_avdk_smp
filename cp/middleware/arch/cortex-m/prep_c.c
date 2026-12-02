// Copyright 2020-2025 Beken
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

#include "sdkconfig.h"
#include <stdint.h>

#if CONFIG_ARMV8_M_MAINLINE
#include "armv8m_reg.h"
#endif

#include "cmsis_gcc.h"
#include "bk_arch.h"

#include "os/os.h"
#include "cache.h"


void _soc_start(void);
void soc_prep_data_relocation(void);

#define sys_write_word(addr,val)                 *((volatile uint32_t *)(addr)) = val    /**< write value by word size */
#define sys_read_word(addr,val)                  val = *((volatile uint32_t *)(addr))    /**< read value by word size */
#define sys_get_word(addr)                       *((volatile uint32_t *)(addr))          /**< get value by word size */

/* Unrolled copy: runs from IRAM to avoid Flash code/data read contention (faster .data copy). */
#define COPY_UNROLL 8
__attribute__((optimize("-O3"))) __attribute__((section(".iram"))) __attribute__((noinline))
void data_copy_block_ram(uint32_t *dest, const uint32_t *src, uint32_t word_cnt)
{
    uint32_t n = word_cnt / COPY_UNROLL;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t *d = dest + (i * COPY_UNROLL);
        const uint32_t *s = src + (i * COPY_UNROLL);
        d[0] = s[0];
        d[1] = s[1];
        d[2] = s[2];
        d[3] = s[3];
        d[4] = s[4];
        d[5] = s[5];
        d[6] = s[6];
        d[7] = s[7];
    }
    uint32_t r = word_cnt & (COPY_UNROLL - 1);
    dest += n * COPY_UNROLL;
    src += n * COPY_UNROLL;
    for (uint32_t i = 0; i < r; i++)
        dest[i] = src[i];
}

__attribute__((optimize("-O3"))) \
__attribute__((section(".flash_boot_code"))) \
__STATIC_FORCEINLINE void sys_memcpy_word(uint32_t *out, const uint32_t *in, uint32_t word_cnt)
{
    for(int i = 0; i < word_cnt; i++)
    {
        sys_write_word((out + i), sys_get_word(in + i));
    }

}

__attribute__((optimize("-O3"))) \
__attribute__((section(".flash_boot_code"))) \
__STATIC_FORCEINLINE void sys_memset_word(uint32_t *b, uint32_t word_cnt)
{
    // Note:
    // the word count == sizeof(buf)/sizeof(uint32_t)
    for(int i = 0; i < word_cnt; i++)
    {
        sys_write_word((b + i), 0);
    }
}

/**
 * @file
 * @brief Full C support initialization
 *
 */
__attribute__((optimize("-O3", "-fno-tree-loop-distribute-patterns")))\
__attribute__((section(".iram"))) \
__attribute__((noinline))
void b_bss_fill_ram(uint32_t *p, uint32_t words)
{
    while (words >= 8) {
        p[0] = 0;
        p[1] = 0;
        p[2] = 0;
        p[3] = 0;
        p[4] = 0;
        p[5] = 0;
        p[6] = 0;
        p[7] = 0;
        p += 8;
        words -= 8;
    }
    while (words--)
        *p++ = 0;
}

void b_bss_zero(void)
{
  typedef struct {
    uint32_t* dest;
    uint32_t  wlen;
  } __zero_table_t;

  extern const __zero_table_t __zero_table_start__;
  extern const __zero_table_t __zero_table_end__;

  for (__zero_table_t const* pTable = &__zero_table_start__; pTable < &__zero_table_end__; ++pTable) {
    b_bss_fill_ram(pTable->dest, pTable->wlen);
  }
}

  typedef struct {
    uint32_t const* src;
    uint32_t* dest;
    uint32_t  wlen;
} boot_copy_table_t;

extern const boot_copy_table_t __copy_table_start__;
extern const boot_copy_table_t __copy_table_end__;

/*
 * C translation of the asm body below (r0 = dest, r1 = src, r2 = words):
 *
 *   while (words >= 8) {
 *       uint32_t r3  = src[0], r4  = src[1], r5  = src[2], r6  = src[3];
 *       uint32_t r7  = src[4], r8  = src[5], r9  = src[6], r10 = src[7];
 *       src += 8;
 *       dest[0] = r3;  dest[1] = r4;  dest[2] = r5;  dest[3] = r6;
 *       dest[4] = r7;  dest[5] = r8;  dest[6] = r9;  dest[7] = r10;
 *       dest += 8;
 *       words -= 8;
 *   }
 *
 *   if (words != 0) {
 *       do {
 *           uint32_t r3 = *src++;
 *           *dest++ = r3;
 *       } while (--words != 0);
 *   }
 */
__attribute__((naked, noinline, aligned(32)))
static void b_iram_copy_word(uint32_t *dest, const uint32_t *src, uint32_t words)
{
	__asm volatile(
		"push  {r4-r10, lr}      \n\t"
		"1:                     \n\t"
		"cmp   r2, #8           \n\t"
		"bcc   2f               \n\t"
		"ldmia r1!, {r3-r10}    \n\t"
		"stmia r0!, {r3-r10}    \n\t"
		"subs  r2, r2, #8       \n\t"
		"b     1b               \n\t"
		"2:                     \n\t"
		"cbz   r2, 3f           \n\t"
		"ldr   r3, [r1], #4     \n\t"
		"str   r3, [r0], #4     \n\t"
		"subs  r2, r2, #1       \n\t"
		"bne   2b               \n\t"
		"3:                     \n\t"
		"pop   {r4-r10, pc}     \n\t"
		:
		:
		: "memory");
}

/* Copy the first copy-table entry (.iram). Must run before any IRAM resident
 * routine is called. The first entry must stay the IRAM block. */
void b_iram_copy(void)
{
  boot_copy_table_t const* pTable = &__copy_table_start__;

  if (pTable < &__copy_table_end__) {
    b_iram_copy_word(pTable->dest, pTable->src, pTable->wlen);
    /* Instruction barrier: ensure the just-copied IRAM code is visible to the
     * instruction fetch before it is executed from IRAM. */
    __DSB();
    __ISB();
  }
}

/* Copy the remaining copy-table entries (.data) from IRAM. The IRAM block was
 * already copied by b_iram_copy(). */
void b_data_copy(void)
{
  boot_copy_table_t const* pTable = &__copy_table_start__;

  if (pTable < &__copy_table_end__)
    ++pTable;

  for (; pTable < &__copy_table_end__; ++pTable) {
    data_copy_block_ram(pTable->dest, pTable->src, pTable->wlen);
  }
}

#if (CONFIG_SUPPORT_FPU)
static inline void b_arm_floating_point_init(void)
{
	/*
	 * Upon reset, the Co-Processor Access Control Register is, normally,
	 * 0x00000000. However, it might be left un-cleared by firmware running
	 * before Zephyr boot.
	 */
	SYS_CTRL_BLK->CPACR &= (~(CPACR_CP10_MSK | CPACR_CP11_MSK));

	/* Full access */
	SYS_CTRL_BLK->CPACR |= CPACR_CP10_FULL_ACCESS | CPACR_CP11_FULL_ACCESS;
	
	/* Make the side-effects of modifying the FPCCR be realized
	 * immediately.
	 * barrier_dsync_fence_full();
	 * barrier_isync_fence_full();
	 */

	/* Initialize the Floating Point Status and Control Register. */
#if defined(CONFIG_ARMV8_1_M_MAINLINE)
	/*
	 * For ARMv8.1-M with FPU, the FPSCR[18:16] LTPSIZE field must be set
	 * to 0b100 for "Tail predication not applied" as it's reset value
	 */
	__set_FPSCR(4 << FPU_FPDSCR_LTPSIZE_Pos);
#else
	__set_FPSCR(0);
#endif

	/*
	 * Note:
	 * The use of the FP register bank is enabled, however the FP context
	 * will be activated (FPCA bit on the CONTROL register) in the presence
	 * of floating point instructions.
	 * Upon reset, the CONTROL.FPCA bit is, normally, cleared. However,
	 * it might be left un-cleared by firmware running before Zephyr boot.
	 * We must clear this bit to prevent errors in exception unstacking.
	 *
	 * Note:
	 * In Sharing FP Registers mode CONTROL.FPCA is cleared before switching
	 * to main, so it may be skipped here (saving few boot cycles).
	 *
	 * If CONFIG_INIT_ARCH_HW_AT_BOOT is set, CONTROL is cleared at reset.
	 */
}
#endif /* CONFIG_SUPPORT_FPU */

/**
 *
 * @brief Prepare to and run Entry Main
 *
 * This routine prepares for the execution of and runs Entry code.
 *
 */
void b_prep_entry_main(void)
{
#if (CONFIG_SOC_PREP_HOOK)
	void soc_prep_hook(void);

	soc_prep_hook();
#endif

#if (CONFIG_SUPPORT_FPU)
	b_arm_floating_point_init();
#endif

	soc_prep_data_relocation();

#if CONFIG_SOC_SMP
    uint32_t core_id = portGET_CORE_ID();
    if (core_id == 0) {
#endif
		b_iram_copy();
		b_bss_zero();
		b_data_copy();
#if CONFIG_SOC_SMP
	}
#endif

	arch_icache_invd_all();
}

void b_program_start(void)
{
	_soc_start();
}

/*
 * AP MBIST/MCHECK one-shot production test.
 *
 * Ported from the ATE branch
 *   bk_avdk_smp_release_7259_ate_25.W18.06
 *   cp/components/bk_cli/uart_debug/command_ate.c (case 0x55 0x65)
 * and adapted to a live CP application:
 *   - the two AP bare-metal stubs live in the dedicated 4 KB CP-SRAM window
 *     that the CP linker reserves below the CP stacks and above the heap
 *     (fixed physical 0x2805_C000, link alias 0x2C05_C000 for a Secure CP and
 *     0x3C05_C000 for the Non-Secure TF-M CP). Both are embedded in the CP
 *     image and copied there through the non-cacheable CPU alias before the
 *     cores are released (ap0: 0x2C05_C000/0x2C05_C400, ap1:
 *     0x2C05_C800/0x2C05_CC00); the SWAP slot is not touched, no RAM/partition
 *     CSV is changed, and no AP HSRAM, AP heap or flash XIP is used;
 *   - the test only runs from the boot autostart path, before the AP is
 *     started, so no AP handshake is needed; production prints one result line
 *     (ret:0/1,count:n,time:<ms>, where time covers AP power-on through the
 *     OTP commit) and keeps the detailed trace behind AP_MBIST_DEBUG;
 *   - there is no ATE wire protocol / GPIO scope debug, results go to the
 *     console;
 *   - the CP clock, VDDDIG, AON routing, PPRO and AUX LDO state are saved and
 *     restored around the sweep;
 *   - the AP heartbeat monitor is told the AP is powered off before the AP
 *     cores are reset, so the CP does not assert after the heartbeat stops;
 *   - the AP repair words are merged with any records already present in
 *     OTP_M55SUB_MEMCHECK, burned back into the same item and locked
 *     read-only; the 58 lock fields are the one-shot completion criterion
 *     (there is no OTP flag item);
 *   - on a board whose MEMCHK item is still fully read-write the same sweep
 *     runs from driver_init(), before the shared PSRAM controller is
 *     initialized and before the CP application (Wi-Fi/BT/802.15.4) starts;
 *   - PASS, BIST fail and repair overflow all write the maximum repair set and
 *     lock the item; a bring-up failure or a sweep without a verdict leaves
 *     OTP untouched. Every finished sweep lets the AP start and only decides
 *     whether OTP was written; an autostart timeout recovers the CP
 *     configuration, resets the AP subsystem and starts the AP as well.
 *
 * Hardware sequence (register-for-register from the ATE implementation):
 *   power-on  : HS LDO/HS power/AUX LDO -> PMU AP mem stairway ->
 *               PPRO access -> PSRAM enable -> PMU retention/clk/rstn/iso ->
 *               AP cluster clocks
 *   boot      : stage both stubs in SRAM -> clean reset edge -> boot vectors
 *               -> wait both cores in WFI
 *   per combo : M52 DVFS -> AP HS Buck/LDO -> AON routing -> AP clock ->
 *               MCHK trigger -> poll/decide -> scan repair slots -> reset MCHK
 *   result    : merge existing and new repair words under the per-RAM slot
 *               limit and the 20-word OTP budget -> burn -> lock read-only
 */

#include <common/bk_include.h>

#if CONFIG_SOC_BK7259

#include <components/system.h>
#include <modules/pm.h>
#include <os/mem.h>
#include <os/os.h>
#include <driver/otp.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "cache.h"
#include "sys_hal.h"
#include "sys_ll.h"
#include "aon_pmu_ll.h"
#include "sys_ahbp_ll.h"
#include "bk_api_ipc.h"

#include "ap_mbist.h"
#include "ap_mbist_payloads.h"
#if !CONFIG_SPE
#include "tfm_ap_mbist_nsc.h"
#include "tfm_otp_nsc.h"
#include "tfm_ap_boot_nsc.h"
#if CONFIG_AP_MBIST_ENABLE && !CONFIG_TFM_OTP_NSC
#error "AP MBIST on a Non-Secure CP needs CONFIG_TFM_OTP_NSC for the OTP repair path"
#endif
#endif

/* Self-test switch (Kconfig AP_MBIST_SELFTEST). When set, the sweep prints the
 * MCHECK result and keeps it in RAM for the AP boot path, but never programs
 * OTP; every boot re-runs the test. */
#ifndef CONFIG_AP_MBIST_SELFTEST
#define CONFIG_AP_MBIST_SELFTEST 0
#endif

/* Debug switch (Kconfig AP_MBIST_DEBUG). When set, each combo prints the EMA /
 * AON / VDDDIG_HS / HS LDO configuration snapshot and the scan timing so the
 * values can be compared with the ATE/FT log. */
#ifndef CONFIG_AP_MBIST_DEBUG
#define CONFIG_AP_MBIST_DEBUG 0
#endif

#if CONFIG_TASK_WDT
/* The sweep runs synchronously from driver_init() and busy-polls the MCHK
 * engine, so the boot thread never reaches the idle hook (the normal feed
 * point) while it waits. Feed the task watchdog from the long poll loop,
 * otherwise a slow sweep trips the 60 s assert. */
extern void bk_task_wdt_feed(void);
#endif

/* ------------------------------------------------------------------------ */
/* Register banks                                                            */
/* ------------------------------------------------------------------------ */
/* CP runs in the Secure world in this project (CONFIG_SPE), so
 * SOC_ADDR_OFFSET is 0. Keeping the offset in the expression documents the
 * aliasing rule and keeps the bases correct if the CP is ever moved to NS. */
#define AP_PMU_CFG_BASE   ((volatile uint32_t *)(0x44000000U + SOC_ADDR_OFFSET))
#define AP_PPRO_CFG_BASE  ((volatile uint32_t *)(0x44050000U + SOC_ADDR_OFFSET))
#define AP_SYS_CFG_BASE   ((volatile uint32_t *)(0x48000000U + SOC_ADDR_OFFSET))
#define AP_MCHK_CFG_BASE  ((volatile uint32_t *)(0x48010000U + SOC_ADDR_OFFSET))

/* The AP MEM_CHECK window is Secure Only, and the AP SYS_CFG block is still
 * Secure while the sweep runs from driver_init(), before the AP PPHS is
 * applied. A Secure CP touches both directly; the TF-M Non-Secure CP reaches
 * them through the validated NSC gateways. */
#if CONFIG_SPE
static inline uint32_t ap_mchk_read(uint32_t reg)
{
	return AP_MCHK_CFG_BASE[reg];
}

static inline void ap_mchk_write(uint32_t reg, uint32_t value)
{
	AP_MCHK_CFG_BASE[reg] = value;
}

static inline uint32_t ap_syscfg_read(uint32_t reg)
{
	return AP_SYS_CFG_BASE[reg];
}

static inline void ap_syscfg_write(uint32_t reg, uint32_t value)
{
	AP_SYS_CFG_BASE[reg] = value;
}
#else
/* Sticky gateway failure: the NS sweep cannot program the AP clock/EMA state or
 * drive the MCHK engine without the Secure-only registers, so a rejected
 * gateway call must fail the sweep instead of being silently dropped. The MCHK
 * and SYS_CFG gateways are closed once the AP PPHS has been applied, so a late
 * call lands here as well. */
static bool s_ns_gateway_fault;

static inline uint32_t ap_mchk_read(uint32_t reg)
{
	uint32_t value = 0U;

	if (psa_ap_mchk_read(reg, &value) != BK_OK) {
		s_ns_gateway_fault = true;
	}
	return value;
}

static inline void ap_mchk_write(uint32_t reg, uint32_t value)
{
	if (psa_ap_mchk_write(reg, value) != BK_OK) {
		s_ns_gateway_fault = true;
	}
}

static inline uint32_t ap_syscfg_read(uint32_t reg)
{
	uint32_t value = 0U;

	if (psa_ap_syscfg_read(reg, &value) != BK_OK) {
		s_ns_gateway_fault = true;
	}
	return value;
}

static inline void ap_syscfg_write(uint32_t reg, uint32_t value)
{
	if (psa_ap_syscfg_write(reg, value) != BK_OK) {
		s_ns_gateway_fault = true;
	}
}
#endif

#define AP_MCHK_RESET_CFG    0x06U   /* Reg02: clear mbist_en/mchk_en, hold sw_reset */
#define AP_MCHK_READY_CFG    0x07U   /* Reg02: release sw_reset, wait for TRIGGER */
#define AP_MCHK_TRIGGER_CFG  0x3FU   /* Reg02: MBIST + MCHECK */

/* Stub completion handshake. Each stub writes its magic to the first word of
 * its own CP-SRAM data window (reserved as .stub_status by the stub linker
 * scripts), and the fault handler writes a different value before WFI. The CP
 * only treats WFI as success when both magics are present, so a HardFault
 * cannot be mistaken for a completed stub. SRAM is used instead of an AP
 * SYS_CFG register because 0x28/0x29 are real GPU buffer registers. */
#define AP_STUB_DONE_CPU0    0x5A0D0002U
#define AP_STUB_DONE_CPU1    0x5A0D0003U

/* ------------------------------------------------------------------------ */
/* AP stub staging (must match the linker scripts in stubs/linker)   */
/* ------------------------------------------------------------------------ */
/* Dedicated stub window reserved by cp/middleware/soc/bk7259/bk7259_bsp.ld
 * (.ap_mbist_stub, physical 0x2805C000, 4 KB, NOLOAD), below the CP stacks and
 * outside the heap. The AP fetches it through the 0x2C00_0000 CP-SRAM CPU alias
 * (non-cacheable): that is the one view both MPUs agree on, the AP MPU maps
 * 0x2C00_0000..0x2C05_FFFF read/write/executable (its 0x28 alias is
 * execute-never) and the CP MPU maps the same window read/write.
 * The CP stages it through the RAM alias of the running build: 0x2C05_C000 for
 * a Secure CP (SPE=1) and 0x3C05_C000 for the Non-Secure TF-M CP (SPE=0), so
 * the physical window is identical in both projects.
 *   ap0: vector + code 0x2C05_C000, data/bss/stack 0x2C05_C400 (1 KB each)
 *   ap1: data/bss/stack 0x2C05_C800, vector + code 0x2C05_CC00 (1 KB each)
 * The window is outside the heap, so the SWAP slot is no longer borrowed and
 * no backup/restore is needed; no RAM/partition CSV change is required.
 * The CP copies both payloads from the CP image before releasing the AP, so no
 * flash XIP, AP HSRAM or AP heap is involved. */
#define AP_STUB_CPU0_ADDR   (0x2C05C000U + SOC_ADDR_OFFSET)   /* CP view: staging + status */
#define AP_STUB_CPU0_RAM    (0x2C05C400U + SOC_ADDR_OFFSET)   /* data/bss/stack (1 KB) */
#define AP_STUB_CPU1_RAM    (0x2C05C800U + SOC_ADDR_OFFSET)   /* data/bss/stack (1 KB) */
#define AP_STUB_CPU1_ADDR   (0x2C05CC00U + SOC_ADDR_OFFSET)   /* CP view: staging + status */
/* Boot vector seen by the AP core. It resets Secure and fetches through the
 * Secure SRAM alias in both projects, so the payloads stay linked for the
 * 0x2C view even when the CP staging path runs Non-Secure. */
#define AP_STUB_CPU0_VEC    0x2C05C000U
#define AP_STUB_CPU1_VEC    0x2C05CC00U
#define AP_STUB_CPU0_SIZE   0x400U
#define AP_STUB_CPU1_SIZE   0x400U
#define AP_STUB_WINDOW_SIZE 0x1000U

/* First word of each stub data window: written by the stub, polled here. */
#define AP_STUB_STATUS_CPU0  AP_STUB_CPU0_RAM
#define AP_STUB_STATUS_CPU1  AP_STUB_CPU1_RAM

/* The 0x2C CPU alias is 0x0400_0000 above the 0x28 view used by the CP linker
 * and the partition table; the NS build adds SOC_ADDR_OFFSET on top. Map back
 * so the bounds below compare in one space. */
#define AP_STUB_SRAM_ALIAS  (0x04000000U + SOC_ADDR_OFFSET)
#define AP_STUB_CP_ADDR(a)  ((a) - AP_STUB_SRAM_ALIAS)

_Static_assert((AP_STUB_CP_ADDR(AP_STUB_CPU0_ADDR) & (AP_STUB_WINDOW_SIZE - 1U)) == 0U,
	       "the stub window must be 4 KB aligned");
_Static_assert((AP_STUB_CP_ADDR(AP_STUB_CPU0_ADDR) + AP_STUB_CPU0_SIZE) <=
	       AP_STUB_CP_ADDR(AP_STUB_CPU0_RAM),
	       "ap0 code window overlaps its stack/data window");
_Static_assert((AP_STUB_CP_ADDR(AP_STUB_CPU0_RAM) + AP_STUB_CPU0_SIZE) <=
	       AP_STUB_CP_ADDR(AP_STUB_CPU1_RAM),
	       "ap0 stack window overlaps the ap1 stack window");
_Static_assert((AP_STUB_CP_ADDR(AP_STUB_CPU1_RAM) + AP_STUB_CPU0_SIZE) <=
	       AP_STUB_CP_ADDR(AP_STUB_CPU1_ADDR),
	       "ap1 stack window overlaps the ap1 code window");
_Static_assert((AP_STUB_CP_ADDR(AP_STUB_CPU1_ADDR) + AP_STUB_CPU1_SIZE) <=
	       (AP_STUB_CP_ADDR(AP_STUB_CPU0_ADDR) + AP_STUB_WINDOW_SIZE),
	       "ap1 code window exceeds the reserved stub window");
_Static_assert(AP_STUB_WINDOW_SIZE >= (4U * AP_STUB_CPU0_SIZE),
	       "the reserved window must hold both stub windows");

/* ------------------------------------------------------------------------ */
/* Timing / limits                                                           */
/* ------------------------------------------------------------------------ */
#define AP_POLL_TIMEOUT_MS       500U
#define AP_WFI_TIMEOUT_MS        200U
#define AP_LDO_READY_TIMEOUT_US  50000U
#define AP_AUX_LDO_SETTLE_US     1000U
#define AP_OTP_REPAIR_LIMIT      20U
#define AP_OTP_ITEM_SIZE         232U

/* Production boot budget for the hardware sweep: AP power-on, the three combos,
 * the repair scan and the teardown must finish within 1 s. The OTP commit runs
 * after the deadline check and is deliberately allowed to finish once started:
 * interrupting an OTP burn is worse than a longer boot. A passing sweep measures
 * about 60 ms on the bench. */
#define AP_AUTOSTART_TIMEOUT_MS  1000U

/* ------------------------------------------------------------------------ */
/* OTP_M55SUB_MEMCHECK layout                                                */
/* ------------------------------------------------------------------------ */
/* 232 B = 58 words at absolute OTP word 13..70. The 4-bit lock field of every
 * word is the one-shot completion criterion: all zero means the item has not
 * been completed, any non-zero field means an earlier run programmed it. */
#define AP_OTP_ITEM_FIRST_WORD   13U
#define AP_OTP_ITEM_WORDS        58U

/* Production prints exactly one result line per scan: ret:0/1,count:n,time:<ms>.
 * time covers AP power-on, the core boot, the three combos, the repair scan
 * and the OTP merge/burn/lock. The result line goes through BK_LOGI/BK_LOGE so
 * it survives the release log filter; the detailed combo trace is compiled only
 * when AP_MBIST_DEBUG is set. */
#define ATP_RESULT_LOG(ret, count, ms) \
	do { \
		if ((ret) == 0U) { \
			BK_LOGI("ap_mbist", "[ap_mbist] ret:%u,count:%u,time:%ums\r\n", \
				(unsigned)(ret), (unsigned)(count), (unsigned)(ms)); \
		} else { \
			BK_LOGE("ap_mbist", "[ap_mbist] ret:%u,count:%u,time:%ums\r\n", \
				(unsigned)(ret), (unsigned)(count), (unsigned)(ms)); \
		} \
	} while (0)
#if CONFIG_AP_MBIST_DEBUG && !CONFIG_RELEASE_VERSION
#define ATP_LOG(fmt, ...)     bk_printf("[ap_mbist] " fmt "\r\n", ##__VA_ARGS__)
#else
#define ATP_LOG(fmt, ...)     do { } while (0)
#endif

/* ------------------------------------------------------------------------ */
/* Types                                                                     */
/* ------------------------------------------------------------------------ */
typedef enum {
	AP_RC_OK            = 0x00U,
	AP_RC_POLL_TIMEOUT  = 0x01U,
	AP_RC_FAIL_BIT_SET  = 0x02U,   /* bit2 (mbist) or bit5 (mchk) + masks */
	AP_RC_PASS_BIT_MISS = 0x03U,
	AP_RC_FAIL_NO_MASK  = 0x04U,   /* fail bit, both block masks zero */
} ap_rc_t;

typedef struct {
	uint32_t pmu2_before;
	uint32_t pmu2_after;
	uint32_t pmu74;
	uint32_t sys3;
	uint32_t sys4_before;
	uint32_t sys4_after;
} ap_dbg_t;

typedef struct {
	const char *name;
	uint8_t start_slot;
	uint8_t slot_count;
	uint8_t addr_bits;
} ap_repair_section_t;

typedef struct {
	uint8_t stage;
	uint8_t combo_idx;
	uint8_t rc;
	uint8_t mbist_mask;
	uint16_t mchk_mask;
	uint16_t repair_total;
	ap_dbg_t dbg;
} ap_result_t;

typedef struct {
	uint8_t aon_sel;        /* ana_reg9[18:16] */
	bool reg11_corepsw;     /* ana_reg11 bit11 */
	bool reg11_alopsw;      /* ana_reg11 bit12 */
	bool reg14_alo2core;    /* ana_reg14 bit0 */
	bool reg14_psram_en;    /* ana_reg14 bit31 */
	uint32_t reg41_aux;     /* ana_reg41[31:28] */
	uint32_t ppro_f;        /* PPRO[0xF] */
	uint32_t cksel_core;
	uint32_t ckdiv_core;
	uint32_t vdddig;
	uint32_t ana16;         /* ana_reg16 Buck/LDO level before the sweep */
	uint32_t ap_clk;        /* AP_SYS_CFG[0x8] AP clock before the sweep */
	uint32_t ema[4];        /* AP_SYS_CFG[0x50..0x53] EMA margins before the sweep */
} ap_saved_t;

/* ------------------------------------------------------------------------ */
/* State                                                                     */
/* ------------------------------------------------------------------------ */
/* Stage 4 is a failed sweep without a BIST verdict (poll timeout, missing pass
 * bit, or a fail bit with both block masks empty): no flag is burned, so a
 * fixture / engine problem can be retried on the next boot. */
#define AP_STAGE_PASS       0U
#define AP_STAGE_BRINGUP    1U
#define AP_STAGE_BIST_FAIL  2U
#define AP_STAGE_OVERFLOW   3U
#define AP_STAGE_NO_VERDICT 4U

static bool s_ap_booted;
static uint32_t s_pmu2_before;
static uint32_t s_repair_acc[128];
static bool s_repair_overflow;

/* CP configuration saved before the sweep, restored by the teardown. */
static ap_saved_t s_saved;

/* Hard deadline for the synchronous sweep, armed by ap_mbist_run(). The poll
 * loops compare the tick counter against it so a stuck MCHK engine cannot hold
 * the boot beyond the production budget. */
static uint64_t s_deadline_tick;

static inline bool ap_mbist_aborted(void)
{
	return bk_get_tick() >= s_deadline_tick;
}

/* Set only after the sweep really takes the PM sleep-blocking vote. Teardown
 * returns the vote only when it is held, so a run that aborts before the vote
 * cannot release a vote it never took and let PM enter low-voltage early. */
static bool s_pm_vote_held;

/* Fast completion cache: once the item is known locked (or this boot locked
 * it), later AP starts skip the OTP scan without touching the OTP bus. */
#if !CONFIG_AP_MBIST_SELFTEST
static bool s_memchk_locked_cached;
#endif

/* Snapshot of OTP_M55SUB_MEMCHECK taken before the sweep. Existing records
 * keep their original OTP word positions so the final update only appends
 * bits, and s_existing_present[] marks the slots they occupy so scan_repair()
 * cannot allocate a second record in the same per-RAM slot. */
static uint8_t s_existing_otp[AP_OTP_ITEM_SIZE];
static bool s_existing_present[128];
static bool s_existing_loaded;

static const ap_repair_section_t *repair_section_for_slot(uint32_t slot);
static int load_existing_repair(void);

/* Three production combos, low -> high by AP vdd_hs. The ATE project locks
 * the HS Buck at step 7 and sweeps only the HS LDO. vol_value packs
 *   [7:4] = vbuckhssel (ana_reg16[17:15])
 *   [3:0] = vcorehssel (ana_reg16[14:11], 25 mV/step, 0x4 = 0.800 V)
 * clk_cfg selects the AP clock and the paired M52 clock (see apply_m52).
 * vdddig is the M52 VDDDIG step (ana_reg10.vcorehsel, 0x9 = 0.825 V). */
static const uint8_t s_combos[][3] = {
	{ 0x75U, 2U, 0x0BU },   /* AP 320M / HS 0.825V, Buck 7, M52 VDDDIG 0.875V */
	{ 0x78U, 3U, 0x0DU },   /* AP 480M / HS 0.900V, Buck 7, M52 VDDDIG 0.925V */
	{ 0x7AU, 3U, 0x0DU },   /* AP 480M / HS 0.950V, Buck 7, M52 VDDDIG 0.925V */
};
#define AP_COMBO_COUNT (sizeof(s_combos) / sizeof(s_combos[0]))

/* MCHK_CFG[8..135] is a per-section dynamic repair list, not one global
 * array. A section starts at its *_addrA register; its capacity is the number
 * of consecutive A/B/C/D repair points of that memory instance. Equal
 * addresses in different sections are different repair targets. */
static const ap_repair_section_t s_repair_sections[] = {
	{"CPU0_ICACHE_0",      0x00, 2, 12}, {"CPU0_ICACHE_1",      0x02, 2, 12},
	{"CPU0_DCACHE_0",      0x04, 2, 10}, {"CPU0_DCACHE_1",      0x06, 2, 10},
	{"CPU0_DCACHE_2",      0x08, 2, 10}, {"CPU0_DCACHE_3",      0x0A, 2, 10},
	{"CPU0_DCACHE_4",      0x0C, 2, 10}, {"CPU0_DCACHE_5",      0x0E, 2, 10},
	{"CPU0_DCACHE_6",      0x10, 2, 10}, {"CPU0_DCACHE_7",      0x12, 2, 10},
	{"CPU1_ICACHE_0",      0x14, 2, 12}, {"CPU1_ICACHE_1",      0x16, 2, 12},
	{"CPU1_DCACHE_0",      0x18, 2, 10}, {"CPU1_DCACHE_1",      0x1A, 2, 10},
	{"CPU1_DCACHE_2",      0x1C, 2, 10}, {"CPU1_DCACHE_3",      0x1E, 2, 10},
	{"CPU1_DCACHE_4",      0x20, 2, 10}, {"CPU1_DCACHE_5",      0x22, 2, 10},
	{"CPU1_DCACHE_6",      0x24, 2, 10}, {"CPU1_DCACHE_7",      0x26, 2, 10},
	{"DTCM_0",             0x28, 2, 13}, {"DTCM_1",             0x2A, 2, 13},
	{"DTCM_2",             0x2C, 2, 13}, {"DTCM_3",             0x2E, 2, 13},
	{"L2DATA",             0x30, 4, 16}, {"L2TAG",              0x34, 2, 13},
	{"CORESIGHT",          0x36, 2, 11}, {"S3MEM",              0x38, 4, 16},
	{"S4MEM",              0x3C, 4, 16}, {"S5MEM",              0x40, 4, 16},
	{"S6MEM",              0x44, 4, 16}, {"NPU",                0x48, 4, 15},
	{"P0RAM",              0x4C, 2, 13}, {"P1RAM",              0x4E, 2, 13},
	{"USBFS",              0x50, 2, 12}, {"USBHS",              0x52, 2, 12},
	{"USBRV2",             0x54, 2, 15}, {"H26E_1",             0x56, 2, 14},
	{"ISP_SP108X1280",     0x58, 2, 14}, {"ISP_SP96X1280",      0x5A, 2, 13},
	{"ISP_SP84X1280X2",    0x5C, 2, 14}, {"ISP_SP32X1280X2_0",  0x5E, 2, 13},
	{"ISP_SP32X1280X2_1",  0x60, 2, 13}, {"ISP_SP64X1K",        0x62, 2, 12},
	{"ISP_SP90X1K",        0x64, 2, 13}, {"ISP_SP60X2048X7",    0x66, 4, 16},
	{"ISP_SP72X1280",      0x6A, 2, 13}, {"H264_0",             0x6C, 2, 14},
	{"H264_1",             0x6E, 2, 14}, {"H264_2",             0x70, 2, 14},
	{"H264_3",             0x72, 4, 16}, {"DPU_0",              0x76, 2, 13},
	{"DPU_1",              0x78, 2, 12}, {"DPU_2",              0x7A, 2, 12},
	{"DPU_3",              0x7C, 2, 12}, {"DPU_4",              0x7E, 2, 12},
};

/* ------------------------------------------------------------------------ */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------ */
extern void bk_delay_us(uint32_t us);
extern bk_err_t sys_hal_ctrl_vdddig_h_vol(uint32_t vol_value);
extern uint32_t sys_hal_vdddig_h_vol_get(void);

static inline void ap_dsb(void)
{
	__asm volatile ("dsb 0xF" ::: "memory");
}

/* First word of a stub data window: written by the stub, cleared/polled here.
 * The window is reached through the non-cacheable 0x2C CP-SRAM alias. */
static inline volatile uint32_t *stub_status(uint32_t addr)
{
	return (volatile uint32_t *)(uintptr_t)addr;
}

static inline uint32_t ana_get(uint32_t reg)
{
	return sys_hal_analog_get((analog_reg_t)reg);
}

static inline void ana_set(uint32_t reg, uint32_t value)
{
	sys_hal_analog_set((analog_reg_t)reg, value);
}

static void mchk_reset_ready(void)
{
	ap_mchk_write(0x2U, AP_MCHK_RESET_CFG);
	ap_mchk_write(0x2U, AP_MCHK_READY_CFG);
}

static void mchk_sw_reset_hold(void)
{
	ap_mchk_write(0x2U, ap_mchk_read(0x2U) & ~0x1U);
}

static void hold_ap_in_reset(void)
{
	/* AON PMU reg2 bit17 = ap_rstn. Keeping the AP in reset after the test
	 * removes the bus disturbance from the CP and stops the cluster current. */
	uint32_t v = AP_PMU_CFG_BASE[0x2];

	v &= ~(0x1U << 17);
	AP_PMU_CFG_BASE[0x2] = v;
}

/* ------------------------------------------------------------------------ */
/* State save/restore                                                        */
/* ------------------------------------------------------------------------ */
static void save_state(ap_saved_t *s)
{
	s->aon_sel       = (uint8_t)((ana_get(9U) >> 16) & 0x7U);
	s->reg11_corepsw = (ana_get(11U) & (0x1U << 11)) != 0U;
	s->reg11_alopsw  = (ana_get(11U) & (0x1U << 12)) != 0U;
	s->reg14_alo2core = (ana_get(14U) & (0x1U << 0)) != 0U;
	s->reg14_psram_en = (ana_get(14U) & (0x1U << 31)) != 0U;
	s->reg41_aux      = ana_get(41U) & (0xFU << 28);
#if CONFIG_SPE
	s->ppro_f         = AP_PPRO_CFG_BASE[0xFU];
#else
	/* PPRO is Secure Only. The sweep runs before the AP PPHS, so the AP master
	 * keeps its Secure reset attribute and there is no PPRO state to save. */
	s->ppro_f         = 0U;
#endif
	s->cksel_core     = sys_ll_get_cpu_clk_div_mode1_cksel_core();
	s->ckdiv_core     = sys_ll_get_cpu_clk_div_mode1_ckdiv_core();
	s->vdddig         = sys_hal_vdddig_h_vol_get();
	s->ana16          = ana_get(16U);
	s->ap_clk         = ap_syscfg_read(0x8U);
	for (uint32_t i = 0U; i < 4U; i++) {
		s->ema[i] = ap_syscfg_read(0x50U + i);
	}
}

static void restore_state(const ap_saved_t *s)
{
	uint32_t v;

	/* AON selector first, then the short switches, in one latch window. */
	v = ana_get(10U) | (0x1U << 9);
	ana_set(10U, v);

	v = ana_get(9U);
	v &= ~(0x7U << 16);
	v |= ((uint32_t)s->aon_sel) << 16;
	ana_set(9U, v);

	v = ana_get(11U);
	v &= ~((0x1U << 11) | (0x1U << 12));
	if (s->reg11_corepsw) {
		v |= (0x1U << 11);
	}
	if (s->reg11_alopsw) {
		v |= (0x1U << 12);
	}
	ana_set(11U, v);

	v = ana_get(14U);
	v &= ~((0x1U << 0) | (0x1U << 31));
	if (s->reg14_alo2core) {
		v |= (0x1U << 0);
	}
	if (s->reg14_psram_en) {
		v |= (0x1U << 31);
	}
	ana_set(14U, v);

	/* AUX LDO enable bits, committed in the same latch window. */
	v = ana_get(41U);
	v = (v & ~(0xFU << 28)) | s->reg41_aux;
	ana_set(41U, v);

	v = ana_get(10U) & ~(0x1U << 9);
	ana_set(10U, v);

#if CONFIG_SPE
	AP_PPRO_CFG_BASE[0xFU] = s->ppro_f;
#endif

	/* CP operating point: raise VDDDIG before the clock when going up. */
	if (s->vdddig > sys_hal_vdddig_h_vol_get()) {
		(void)sys_hal_ctrl_vdddig_h_vol(s->vdddig);
		(void)sys_hal_core_bus_clock_ctrl(s->cksel_core, s->ckdiv_core, 0U, 0U, 0U);
	} else {
		(void)sys_hal_core_bus_clock_ctrl(s->cksel_core, s->ckdiv_core, 0U, 0U, 0U);
		(void)sys_hal_ctrl_vdddig_h_vol(s->vdddig);
	}

	/* AP operating point: the sweep leaves the last combo voltage and clock
	 * applied. Restore the HS LDO level and the AP clock in the same DVFS order
	 * as arm_one(). The HS Buck is deliberately left at the value the AP boot
	 * path expects: the sweep locks it before the first combo, and
	 * sys_hal_ap_clock_power_ctrl() only programs the LDO, so restoring the
	 * pre-test Buck level would drop the rail below the LDO headroom and the AP
	 * could not start. The cores are in reset here, but keeping the order makes
	 * an in-place caller safe. */
	{
		const uint32_t hs_mask = 0xFU << 11;   /* vcorehssel only */
		uint32_t cur16 = ana_get(16U);
		uint32_t target = s->ana16 & hs_mask;

		if (target >= (cur16 & hs_mask)) {
			v = ana_get(10U) | (0x1U << 9);
			ana_set(10U, v);
			ana_set(16U, (cur16 & ~hs_mask) | target);
			v = ana_get(10U) & ~(0x1U << 9);
			ana_set(10U, v);
			bk_delay_us(200);
			ap_syscfg_write(0x8U, s->ap_clk);
		} else {
			ap_syscfg_write(0x8U, s->ap_clk);
			bk_delay_us(20);
			v = ana_get(10U) | (0x1U << 9);
			ana_set(10U, v);
			ana_set(16U, (cur16 & ~hs_mask) | target);
			v = ana_get(10U) & ~(0x1U << 9);
			ana_set(10U, v);
		}
	}

	/* Restore the EMA margins to the pre-sweep values so the test-only timing
	 * settings cannot leak into normal AP operation. Use the same key-locked
	 * two-write protocol as ap_program_ema(): the first write re-arms the latch
	 * with the 0x5A key, the second write commits the saved 0xA5-keyed value. */
	for (uint32_t i = 0U; i < 4U; i++) {
		ap_syscfg_write(0x50U + i, (s->ema[i] & 0x00FFFFFFU) | (0x5AU << 24));
		ap_syscfg_write(0x50U + i, s->ema[i]);
	}
}

/* Fully power down the AP subsystem after the sweep. Follow the SDK power-off
 * order for the cluster, then reverse the ap_init_pwo() SRAM/cache stairway.
 * The normal AP cold-boot path powers all these domains back on. */
static void ap_power_off(void)
{
	aon_pmu_ll_set_r2_m55_clk_en(0);
	bk_delay_us(1);
	aon_pmu_ll_set_r2_m55_iso_en(1);
	bk_delay_us(1);
	hold_ap_in_reset();
	bk_delay_us(1);
	aon_pmu_ll_set_r2_m55_mem_ret(0);
	bk_delay_us(1);

	/* Reverse of 0x1F -> 0x1E -> 0x1C -> 0x18 -> 0x10 -> 0x00,
	 * followed by mem3 (bit19), which ap_init_pwo() powers first. */
	aon_pmu_ll_set_r2_m55_cpu3_cache_pwd(1);
	bk_delay_us(20);
	aon_pmu_ll_set_r2_m55_cpu2_cache_pwd(1);
	bk_delay_us(20);
	aon_pmu_ll_set_r2_m55_mem6_pwd(1);
	bk_delay_us(20);
	aon_pmu_ll_set_r2_m55_mem5_pwd(1);
	bk_delay_us(20);
	aon_pmu_ll_set_r2_m55_mem4_pwd(1);
	bk_delay_us(20);
	aon_pmu_ll_set_r2_m55_mem3_pwd(1);
	bk_delay_us(20);

	sys_ahbp_ll_set_rege_pwd_m55(1);
	bk_delay_us(1);

	/* Analog rail shutdown, committed on the SPI latch falling edge. */
	sys_ll_set_ana_reg10_spi_latch1v(1);
	sys_ll_set_ana_reg9_hsldo_hp(0);
	bk_delay_us(10);
	sys_ll_set_ana_reg9_enfast_hsldo(0);
	bk_delay_us(10);
	sys_ll_set_ana_reg16_enhspw(0);
	bk_delay_us(10);
	sys_ll_set_ana_reg9_pwd_hsldo(1);
	sys_ll_set_ana_reg10_spi_latch1v(0);
#if CONFIG_TFM_AP_BOOT_NSC
	/* The AP-side PPHS was reset with the domain. Clear the Secure world's
	 * "AP SYS is Non-Secure" latch now that the domain is actually down so
	 * the teardown power-on opens the window through the Secure alias. */
	if (psa_ap_secure_sys_close() != 0) {
		BK_LOGE("ap_mbist", "ap secure sys close failed\r\n");
	}
#endif
}

/* Common teardown: stop the MCHK engine, restore the CP/shared configuration
 * and run a full AP power cycle. Runs once at the end of every sweep, so every
 * step is idempotent and only executes after ap_init_pwo() completed. A retry
 * must re-run init_pwo(). */
static void ap_mbist_teardown(void)
{
	if (s_ap_booted) {
		mchk_sw_reset_hold();
		restore_state(&s_saved);
		ap_power_off();
		/* driver_init() originally powered the AP domain, while
		 * bk_start_ap_system() only releases the cores. Hand the domain back in
		 * the powered/reset state that this startup contract expects. */
		(void)sys_hal_ap_clock_power_ctrl(POWER_MODULE_STATE_ON);
		s_ap_booted = false;
	}
	/* Return the low-voltage blocking vote only if this run took it. An
	 * aborted run that never reached the vote must not release it, otherwise PM
	 * could enter low-voltage and deinit the shared PSRAM while the AP still
	 * expects it. */
	if (s_pm_vote_held) {
		(void)bk_pm_module_vote_sleep_ctrl(PM_SLEEP_MODULE_NAME_APP1, 1, 0);
		s_pm_vote_held = false;
	}
}

/* ------------------------------------------------------------------------ */
/* AP power-on                                                              */
/* ------------------------------------------------------------------------ */
/* Bench AP power-on sequence PHASE A + PHASE B. The AUX LDOs are staged
 * one rail at a time: enabling all four in one latch edge browns out CP_RAM on
 * this SoC (the ATE history is in command_ate.c). */
static void ap_init_pwo(void)
{
	uint32_t v;

	if (s_ap_booted) {
		return;
	}

	/* PHASE A: analog bring-up under the SPI latch. */
	v = ana_get(10U) | (0x1U << 9);
	ana_set(10U, v);

	/* Power on the HS LDO: pulse ana_reg9.pwd_hsldo (bit13) 1 -> 0. */
	v = ana_get(9U) | (0x1U << 13);
	ana_set(9U, v);
	bk_delay_us(20);

	v = ana_get(9U);
	v &= ~(0x1U << 13);
	v |= (0x1U << 12) | (0x1U << 14);   /* hsldo_hp | enfast_hsldo */
	ana_set(9U, v);
	bk_delay_us(200);

	/* Enable HS power: ana_reg16.enhspw (bit19). */
	v = ana_get(16U) | (0x1U << 19);
	ana_set(16U, v);
	bk_delay_us(200);

	/* HS LDO idle level: vcorehssel = 0x6 (0.850 V); swept per combo later. */
	v = ana_get(16U);
	v &= ~(0xFU << 11);
	v |= (0x6U << 11);
	ana_set(16U, v);
	bk_delay_us(200);

	/* Commit HS LDO / HS power / voltage on the latch falling edge. */
	v = ana_get(10U) & ~(0x1U << 9);
	ana_set(10U, v);

	/* AUX LDOs (ana_reg41[31:28]), one rail per latch cycle. */
	for (uint32_t i = 0U; i < 4U; i++) {
		v = ana_get(10U) | (0x1U << 9);
		ana_set(10U, v);

		v = ana_get(41U) | (0x1U << (28U + i));
		ana_set(41U, v);

		v = ana_get(10U) & ~(0x1U << 9);
		ana_set(10U, v);

		bk_delay_us(AP_AUX_LDO_SETTLE_US);
	}

	/* PHASE B: release the AP memory domains, bits[25:21] 0x1F -> 0x00. */
	v = AP_PMU_CFG_BASE[0x2];
	v &= ~((0x1FU << 21) | (0x1U << 19));
	v |= ((0x1FU << 21) | (0x0U << 19));
	AP_PMU_CFG_BASE[0x2] = v;

	v &= ~((0x1FU << 21) | (0x1U << 19));
	v |= ((0x1EU << 21) | (0x0U << 19));
	AP_PMU_CFG_BASE[0x2] = v;

	v &= ~((0x1FU << 21) | (0x1U << 19));
	v |= ((0x1CU << 21) | (0x0U << 19));
	AP_PMU_CFG_BASE[0x2] = v;

	v &= ~((0x1FU << 21) | (0x1U << 19));
	v |= ((0x18U << 21) | (0x0U << 19));
	AP_PMU_CFG_BASE[0x2] = v;

	v &= ~((0x1FU << 21) | (0x1U << 19));
	v |= ((0x10U << 21) | (0x0U << 19));
	AP_PMU_CFG_BASE[0x2] = v;

	v &= ~((0x1FU << 21) | (0x1U << 19));
	v |= ((0x00U << 21) | (0x0U << 19));
	AP_PMU_CFG_BASE[0x2] = v;

	/* AP access: bench clears PPRO_CFG[0xF] bits 3:2 so the M52 master can
	 * reach the AP subsystem. The original value is restored after the test.
	 * PPRO is Secure Only, so the TF-M build leaves it to the secure world; the
	 * sweep runs before the AP PPHS, while the master is still Secure. */
#if CONFIG_SPE
	AP_PPRO_CFG_BASE[0xFU] &= ~((0x1U << 3) | (0x1U << 2));
#endif

	/* PSRAM enable: ana_reg14 bit31 (read-modify-write, no-op if already on). */
	v = ana_get(14U) | (0x1U << 31);
	ana_set(14U, v);

	s_ap_booted = true;
}

/* Stage the bare-metal stubs into CP SRAM. Called before the first boot and
 * again after every AP big reset, so a repeated boot never runs a modified
 * copy. Both windows are written through the non-cacheable 0x2C CPU alias the
 * AP fetches from. */
static void stage_stubs(void)
{
	os_memcpy((void *)(uintptr_t)AP_STUB_CPU0_ADDR,
		  (const void *)ap_mbist_cpu0_bin, (size_t)ap_mbist_cpu0_bin_len);
	os_memcpy((void *)(uintptr_t)AP_STUB_CPU1_ADDR,
		  (const void *)ap_mbist_cpu1_bin, (size_t)ap_mbist_cpu1_bin_len);
#if CONFIG_DCACHE
	(void)arch_dcache_flush_range((void *)(uintptr_t)AP_STUB_CPU0_ADDR,
				      (size_t)AP_STUB_CPU0_SIZE);
	(void)arch_dcache_flush_range((void *)(uintptr_t)AP_STUB_CPU1_ADDR,
				      (size_t)AP_STUB_CPU1_SIZE);
#endif
	ap_dsb();
}

/* ------------------------------------------------------------------------ */
/* Stub window ownership                                                     */
/* ------------------------------------------------------------------------ */
/* The stubs run from the dedicated window reserved by the linker, so the CP
 * .swap data (.shared_memory and .swap_data) is never touched and no snapshot
 * is needed. The window is outside the heap and only written through the
 * non-cacheable 0x2C alias, so no CP cache line can cover it. */

/* Power the AP subsystem, stage both stubs and release the PMU reset. The
 * cores stay in reset until ap_boot_cores(). Returns 0 on success, -1 if the
 * embedded stubs do not fit the reserved SRAM slots. */
static int ap_power_on(void)
{
	uint32_t v;

	if ((ap_mbist_cpu0_bin_len > AP_STUB_CPU0_SIZE) ||
	    (ap_mbist_cpu1_bin_len > AP_STUB_CPU1_SIZE)) {
		ATP_LOG("stub payload too large (ap0=%u ap1=%u)",
			ap_mbist_cpu0_bin_len, ap_mbist_cpu1_bin_len);
		return -1;
	}

	s_pmu2_before = AP_PMU_CFG_BASE[0x2];

	ap_init_pwo();

	/* Stage both stubs in CP SRAM. The CP MPU maps the 0x2C window
	 * read-write, so the copy needs no MPU change. ap0 also performs the PL310
	 * init and L2 active pass; ap1 performs the AP memory active sequence. */
	stage_stubs();

	/* PMU AP release, strict bench order:
	 * memret off -> clock on -> rstn on -> wait HS LDO ready -> iso off. */
	v = AP_PMU_CFG_BASE[0x2];
	v |= (0x1U << 18);
	AP_PMU_CFG_BASE[0x2] = v;

	v = AP_PMU_CFG_BASE[0x2];
	v |= (0x1U << 20);
	AP_PMU_CFG_BASE[0x2] = v;

	v = AP_PMU_CFG_BASE[0x2];
	v |= (0x1U << 17);
	AP_PMU_CFG_BASE[0x2] = v;

	{
		uint32_t waited_us = 0U;

		while (AP_PMU_CFG_BASE[0x74] == 0U) {
			if (waited_us >= AP_LDO_READY_TIMEOUT_US) {
				break;
			}
			bk_delay_us(100);
			waited_us += 100U;
		}
	}

	v = AP_PMU_CFG_BASE[0x2] & ~(0x1U << 16);
	AP_PMU_CFG_BASE[0x2] = v;

	/* Cluster bus / CPU0 / CPU1 clocks. */
	ap_syscfg_write(0xAU, ap_syscfg_read(0xAU) |
			((0x1U << 21) | (0x1U << 20) | (0x1U << 0)));

	return 0;
}

/* Release both AP cores to the staged vectors and wait for both to reach
 * WFI. Returns 0 on success, -1 on timeout (dbg is filled for the caller). */
static int ap_boot_cores(ap_dbg_t *dbg)
{
	uint32_t sys4_before = ap_syscfg_read(0x4U);
	uint32_t sys4_after;
	uint32_t waited_us = 0U;
	uint32_t sys3 = 0U;

	/* Clean reset edge: SYS_CFG[4]/[5] only latch a vector for the *next*
	 * reset, so the already-running AP cores must be held in reset first. */
	ap_syscfg_write(0x4U, ap_syscfg_read(0x4U) & ~0x3U);
	ap_syscfg_write(0x5U, ap_syscfg_read(0x5U) & ~0x3U);
	*stub_status(AP_STUB_STATUS_CPU0) = 0U;
	*stub_status(AP_STUB_STATUS_CPU1) = 0U;
	bk_delay_us(200);
	ap_dsb();

	ap_syscfg_write(0x4U, AP_STUB_CPU0_VEC | 0x3U);
	ap_syscfg_write(0x5U, AP_STUB_CPU1_VEC | 0x3U);
	sys4_after = ap_syscfg_read(0x4U);

	for (;;) {
		sys3 = ap_syscfg_read(0x3U);
		if ((sys3 & 0x5U) == 0x5U) {
			break;
		}
		if (ap_mbist_aborted()) {
			return -1;
		}
		if (waited_us >= (AP_WFI_TIMEOUT_MS * 1000U)) {
			if (dbg != NULL) {
				dbg->pmu2_before = s_pmu2_before;
				dbg->pmu2_after  = AP_PMU_CFG_BASE[0x2];
				dbg->pmu74       = AP_PMU_CFG_BASE[0x74];
				dbg->sys3        = sys3;
				dbg->sys4_before = sys4_before;
				dbg->sys4_after  = sys4_after;
			}
			return -1;
		}
		bk_delay_us(100);
		waited_us += 100U;
	}

	bk_delay_us(10);

	if ((*stub_status(AP_STUB_STATUS_CPU0) != AP_STUB_DONE_CPU0) ||
	    (*stub_status(AP_STUB_STATUS_CPU1) != AP_STUB_DONE_CPU1)) {
		if (dbg != NULL) {
			dbg->pmu2_before = s_pmu2_before;
			dbg->pmu2_after  = AP_PMU_CFG_BASE[0x2];
			dbg->pmu74       = AP_PMU_CFG_BASE[0x74];
			dbg->sys3        = ap_syscfg_read(0x3U);
			dbg->sys4_before = sys4_before;
			dbg->sys4_after  = sys4_after;
		}
		ATP_LOG("stub did not complete: cpu0=0x%x cpu1=0x%x",
			(unsigned)*stub_status(AP_STUB_STATUS_CPU0),
			(unsigned)*stub_status(AP_STUB_STATUS_CPU1));
		return -1;
	}
	return 0;
}

/* AP subsystem reset between combos: pulse PMU ap_rstn and release it again
 * before the EMA/vector writes. AP_SYS_CFG writes are dropped while the
 * subsystem is held in reset; after the PMU reset the per-core sw_rstn bits
 * are 0, so the cores stay held until ap_reboot_cores() sets them. */
static void ap_pmu_big_reset(void)
{
	uint32_t v;

	v = AP_PMU_CFG_BASE[0x2] & ~(0x1U << 17);
	AP_PMU_CFG_BASE[0x2] = v;
	bk_delay_us(100);

	v = AP_PMU_CFG_BASE[0x2] | (0x1U << 17);
	AP_PMU_CFG_BASE[0x2] = v;

	/* The cluster CPU/bus clocks are cleared across PMU rstn. */
	ap_syscfg_write(0xAU, ap_syscfg_read(0xAU) |
			((0x1U << 21) | (0x1U << 20) | (0x1U << 0)));
}

static int ap_reboot_cores(void)
{
	uint32_t waited_us = 0U;

	ap_dsb();
	*stub_status(AP_STUB_STATUS_CPU0) = 0U;
	*stub_status(AP_STUB_STATUS_CPU1) = 0U;
	/* Clean reset edge like ap_boot_cores(): hold both cores, let the sw_rstn
	 * clear take effect, then release them to the staged vectors. */
	ap_syscfg_write(0x4U, ap_syscfg_read(0x4U) & ~0x3U);
	ap_syscfg_write(0x5U, ap_syscfg_read(0x5U) & ~0x3U);
	bk_delay_us(200);
	ap_syscfg_write(0x4U, AP_STUB_CPU0_VEC | 0x3U);
	ap_syscfg_write(0x5U, AP_STUB_CPU1_VEC | 0x3U);
	ap_dsb();

	/* Do not touch SYS_CFG[0xA] here. ap_pmu_big_reset() already enabled the
	 * cluster/CPU clocks before the cores were released, and the CPU1 stub
	 * writes 0xFFFFFFFF to the same register as its first action. A
	 * read-modify-write in this window races with that stub write: the CP can
	 * read the pre-stub value, the stub then sets all clocks, and the CP write
	 * restores the stale value, clearing the clocks the stub needs and hanging
	 * CPU1 in its PHY wait. ap_boot_cores() has no such write either. */

	for (;;) {
		uint32_t sys3 = ap_syscfg_read(0x3U);

		if ((sys3 & 0x5U) == 0x5U) {
			break;
		}
		if (ap_mbist_aborted()) {
			return -1;
		}
		if (waited_us >= (AP_WFI_TIMEOUT_MS * 1000U)) {
			ATP_LOG("reboot: timeout sys3=0x%x sys4=0x%x sys5=0x%x "
				"pmu2=0x%08x pmu74=0x%08x",
				(unsigned)ap_syscfg_read(0x3U),
				(unsigned)ap_syscfg_read(0x4U),
				(unsigned)ap_syscfg_read(0x5U),
				(unsigned)AP_PMU_CFG_BASE[0x2],
				(unsigned)AP_PMU_CFG_BASE[0x74]);
			return -1;
		}
		bk_delay_us(100);
		waited_us += 100U;
	}

	bk_delay_us(10);
	if ((*stub_status(AP_STUB_STATUS_CPU0) != AP_STUB_DONE_CPU0) ||
	    (*stub_status(AP_STUB_STATUS_CPU1) != AP_STUB_DONE_CPU1)) {
		ATP_LOG("stub did not complete: cpu0=0x%x cpu1=0x%x",
			(unsigned)*stub_status(AP_STUB_STATUS_CPU0),
			(unsigned)*stub_status(AP_STUB_STATUS_CPU1));
		return -1;
	}
	return 0;
}

/* Key-locked two-write protocol for the AP SRAM EMA margins. */
static void ap_program_ema(uint32_t ema_h, uint32_t ema_l)
{
	uint32_t eh = ema_h & 0x7U;
	uint32_t el = ema_l & 0x7U;

	ap_syscfg_write(0x50U, (0x5AU << 24) | ((0x440U | eh) << 10) | (0x240U | eh));
	ap_syscfg_write(0x50U, (0xA5U << 24) | ((0x440U | eh) << 10) | (0x240U | eh));
	ap_syscfg_write(0x51U, (0x5AU << 24) | (0x900U | eh));
	ap_syscfg_write(0x51U, (0xA5U << 24) | (0x900U | eh));
	ap_syscfg_write(0x52U, (0x5AU << 24) | ((0x440U | el) << 10) | (0x240U | el));
	ap_syscfg_write(0x52U, (0xA5U << 24) | ((0x440U | el) << 10) | (0x240U | el));
	ap_syscfg_write(0x53U, (0x5AU << 24) | (0x900U | el));
	ap_syscfg_write(0x53U, (0xA5U << 24) | (0x900U | el));
}

static void ap_resolve_ema(uint8_t clk_cfg, uint32_t *h, uint32_t *l)
{
	if (clk_cfg == 3U) {
		*h = 1U;
		*l = 3U;
	} else if (clk_cfg == 2U) {
		*h = 2U;
		*l = 3U;
	} else {
		*h = 1U;
		*l = 3U;
	}
}

/* Also used by the production result line (total time covers the OTP commit),
 * so it must stay outside the debug guard. */
static uint32_t tick_delta_ms(uint64_t start)
{
	uint64_t hz = bk_get_ticks_per_second();

	if (hz == 0U) {
		hz = 1U;
	}
	return (uint32_t)(((bk_get_tick() - start) * 1000ULL) / hz);
}

#if CONFIG_AP_MBIST_DEBUG
static const char *aon_voltage_name(uint32_t sel)
{
	switch (sel) {
	case 0U: return "0.60V";
	case 4U: return "0.80V";
	case 5U: return "0.85V";
	case 6U: return "0.90V";
	case 7U: return "0.95V";
	default: return "?";
	}
}

static const char *hs_voltage_name(uint32_t ldo)
{
	switch (ldo) {
	case 0x5U: return "0.825V";
	case 0x6U: return "0.850V";
	case 0x8U: return "0.900V";
	case 0xAU: return "0.950V";
	default:   return "?";
	}
}

/* Printed after arm_one() and before the first MCHK trigger of this combo,
 * while both AP cores are already in WFI. Compare these values with the FT
 * log to catch a missing or overwritten configuration. */
static void ap_mbist_dbg_snapshot(uint32_t combo, uint8_t vol, uint8_t clk,
				  uint8_t vdddig)
{
	uint32_t ana9 = ana_get(9U);
	uint32_t ana16 = ana_get(16U);
	uint32_t aon = (ana9 >> 16) & 0x7U;
	uint32_t hs = (ana16 >> 11) & 0xFU;
	uint32_t s50 = ap_syscfg_read(0x50U);
	uint32_t s51 = ap_syscfg_read(0x51U);
	uint32_t s52 = ap_syscfg_read(0x52U);
	uint32_t s53 = ap_syscfg_read(0x53U);
	uint32_t ema_h = (s50 >> 10) & 0x7U;
	uint32_t ema_l = (s52 >> 10) & 0x7U;

	ATP_LOG("[dbg] combo[%u] cfg ema=%u/%u sys50..53=%08x %08x %08x %08x "
		"hsldo_hp=%u hsldo_fast=%u", (unsigned)combo,
		(unsigned)ema_h, (unsigned)ema_l, (unsigned)s50, (unsigned)s51,
		(unsigned)s52, (unsigned)s53,
		(unsigned)((ana9 >> 12) & 0x1U), (unsigned)((ana9 >> 14) & 0x1U));
	ATP_LOG("[dbg] combo[%u] vol=0x%02x clk=%u vdddig=0x%02x aon=0x%x (%s) "
		"vdddig_hs=0x%x (%s)", (unsigned)combo, (unsigned)vol,
		(unsigned)clk, (unsigned)vdddig, (unsigned)aon,
		aon_voltage_name(aon), (unsigned)hs, hs_voltage_name(hs));
}
#endif

/* ------------------------------------------------------------------------ */
/* Voltage / AON / clock                                                     */
/* ------------------------------------------------------------------------ */
/* vol_value packs Buck [7:4] and LDO [3:0]. Buck is written first and given
 * 100 us to settle, then the LDO, to avoid the deep VDDHS undershoot seen
 * when both fields latch on one edge. */
static void set_volt_ap(uint8_t vol_value)
{
	uint32_t buck = (uint32_t)((vol_value >> 4) & 0xFU);
	uint32_t ldo = (uint32_t)(vol_value & 0xFU);
	uint32_t v;

	v = ana_get(10U) | (0x1U << 9);
	ana_set(10U, v);

	v = ana_get(16U);
	v &= ~(0x7U << 15);
	v |= (buck << 15);
	ana_set(16U, v);

	v = ana_get(10U) & ~(0x1U << 9);
	ana_set(10U, v);
	bk_delay_us(100);

	v = ana_get(10U) | (0x1U << 9);
	ana_set(10U, v);

	v = ana_get(16U);
	v &= ~(0xFU << 11);
	v |= (ldo << 11);
	ana_set(16U, v);

	v = ana_get(10U) & ~(0x1U << 9);
	ana_set(10U, v);
}

/* Map the AP HS voltage to the AON LDO selector (ana_reg9[18:16]).
 * Datasheet: 0=0.60, 4=0.80, 5=0.85, 6=0.90, 7=0.95 V. */
static uint8_t aon_sel_for_vol(uint8_t vol_value)
{
	switch (vol_value) {
	case 0x75U:
		return 0x4U;
	case 0x78U:
		return 0x6U;
	case 0x7AU:
		return 0x7U;
	default:
		break;
	}

	{
		uint8_t ldo = (uint8_t)(vol_value & 0xFU);

		if (ldo <= 0x6U) {
			return 0x4U;
		}
		if (ldo <= 0x9U) {
			return 0x6U;
		}
		return 0x7U;
	}
}

static void patch_ana_reg9_aon(uint8_t aon_sel)
{
	uint32_t v = ana_get(9U);

	v &= ~(0x7U << 16);
	v |= ((uint32_t)(aon_sel & 0x7U)) << 16;
	v |= (0x1U << 12) | (0x1U << 14);   /* hsldo_hp | enfast_hsldo */
	ana_set(9U, v);
}

/* Route VDDAON to the AP vdd_hs rail for MBIST and set the AON selector.
 * VDDAON <-> VDDDIG must stay disconnected (ana_reg14 bit0 = 0). */
static void route_aon_for_mbist(uint8_t aon_sel)
{
	uint32_t v;

	v = ana_get(10U) | (0x1U << 9);
	ana_set(10U, v);

	v = ana_get(14U) & ~(0x1U << 0);
	ana_set(14U, v);

	v = ana_get(11U) & ~(0x1U << 11);
	v |= (0x1U << 12);                  /* AonLDO -> HSLDO short */
	ana_set(11U, v);

	patch_ana_reg9_aon(aon_sel);

	v = ana_get(10U) & ~(0x1U << 9);
	ana_set(10U, v);
}

/* Per combo: pin the CP at 120 MHz so a marginal die cannot go unstable while
 * its VDDDIG is being lowered, and apply the combo VDDDIG with DVFS order. */
static void apply_m52_freq_vdddig(uint8_t vdddig)
{
	const uint32_t cksel_core = 0x3U;   /* 480M PLL */
	const uint32_t ckdiv_core = 0x3U;   /* /4 -> 120 MHz */
	uint32_t target = (uint32_t)(vdddig & 0xFU);
	uint32_t now = sys_hal_vdddig_h_vol_get();

	if (target > now) {
		(void)sys_hal_ctrl_vdddig_h_vol(target);
		(void)sys_hal_core_bus_clock_ctrl(cksel_core, ckdiv_core, 0U, 0U, 0U);
	} else {
		(void)sys_hal_core_bus_clock_ctrl(cksel_core, ckdiv_core, 0U, 0U, 0U);
		(void)sys_hal_ctrl_vdddig_h_vol(target);
	}
}

/* ------------------------------------------------------------------------ */
/* MCHK result decoding                                                      */
/* ------------------------------------------------------------------------ */
static void dump_block_fails(uint8_t vol, uint8_t clk, uint8_t vdddig,
			     ap_rc_t rc, uint8_t *out_mb, uint16_t *out_mc)
{
	/* Only printed when AP_MBIST_DEBUG is on; keep the read for -Werror. */
	uint32_t mchk2 __attribute__((unused)) = ap_mchk_read(2U);
	uint32_t mchk3 __attribute__((unused)) = ap_mchk_read(3U);
	uint32_t mchk4 = ap_mchk_read(4U);
	uint32_t mchk5 = ap_mchk_read(5U);

	if (out_mb != NULL) {
		*out_mb = (uint8_t)((mchk4 >> 16) & 0x3FU);
	}
	if (out_mc != NULL) {
		*out_mc = (uint16_t)((mchk5 >> 12) & 0x3FFU);
	}

	ATP_LOG("combo fail vol=0x%02x clk=%u vdddig=0x%02x rc=%u "
		"MCHK[2]=0x%08x MCHK[3]=0x%08x MCHK[4]=0x%08x MCHK[5]=0x%08x",
		vol, clk, vdddig, (unsigned)rc,
		(unsigned)mchk2, (unsigned)mchk3,
		(unsigned)mchk4, (unsigned)mchk5);

	if (mchk4 & (0x1U << 16)) ATP_LOG("  mbist cpu  fail");
	if (mchk4 & (0x1U << 17)) ATP_LOG("  mbist ahbp fail");
	if (mchk4 & (0x1U << 18)) ATP_LOG("  mbist h26e fail");
	if (mchk4 & (0x1U << 19)) ATP_LOG("  mbist isp  fail");
	if (mchk4 & (0x1U << 20)) ATP_LOG("  mbist vidp fail");
	if (mchk4 & (0x1U << 21)) ATP_LOG("  mbist npu  fail");
	if (mchk5 & (0x1U << 12)) ATP_LOG("  mchk cpu   fail");
	if (mchk5 & (0x1U << 13)) ATP_LOG("  mchk ahbp  fail");
	if (mchk5 & (0x1U << 14)) ATP_LOG("  mchk sram3 fail");
	if (mchk5 & (0x1U << 15)) ATP_LOG("  mchk sram4 fail");
	if (mchk5 & (0x1U << 16)) ATP_LOG("  mchk sram5 fail");
	if (mchk5 & (0x1U << 17)) ATP_LOG("  mchk sram6 fail");
	if (mchk5 & (0x1U << 18)) ATP_LOG("  mchk h26e  fail");
	if (mchk5 & (0x1U << 19)) ATP_LOG("  mchk isp   fail");
	if (mchk5 & (0x1U << 20)) ATP_LOG("  mchk vidp  fail");
	if (mchk5 & (0x1U << 21)) ATP_LOG("  mchk npu   fail");
}

/* Arm one combo: CP DVFS, AP HS voltage, AON routing, AP clock. */
static void arm_one(uint8_t vol, uint8_t clk, uint8_t vdddig)
{
	const uint32_t clk_mask = (0x1U << 23) | (0x1U << 4) |
				  (0x3U << 2) | (0x3U << 0);
	uint32_t v;

	apply_m52_freq_vdddig(vdddig);
	set_volt_ap(vol);
	bk_delay_us(300);
	route_aon_for_mbist(aon_sel_for_vol(vol));

	v = ap_syscfg_read(0x8U) & ~clk_mask;
	if (clk == 1U) {
		v |= (0x1U << 23);
	} else if (clk == 2U) {
		v |= (0x1U << 4) | (0x1U << 2) | (0x2U << 0);
	} else if (clk == 3U) {
		v |= (0x1U << 23) | (0x1U << 4) | (0x0U << 2) | (0x1U << 0);
	}
	ap_syscfg_write(0x8U, v);

	bk_delay_us(100);
}

static ap_rc_t fire_one(uint8_t vol, uint8_t clk, uint8_t vdddig,
			 uint8_t *out_mb, uint16_t *out_mc)
{
	uint32_t waited_us = 0U;
	uint32_t done = 0U;
	uint32_t status;

	ap_mchk_write(0x2U, AP_MCHK_TRIGGER_CFG);

	do {
		done = ap_mchk_read(3U) & 0x11U;
		if (done == 0x11U) {
			break;
		}
		if (ap_mbist_aborted()) {
			ATP_LOG("combo aborted by the sweep deadline");
			return AP_RC_POLL_TIMEOUT;
		}
		/* Yield to the idle task and feed the task watchdog every 50 ms. The
		 * poll below busy-waits on the boot thread, which never reaches the
		 * idle hook while it waits. */
		if ((waited_us != 0U) && ((waited_us % 50000U) == 0U)) {
			rtos_delay_milliseconds(1U);
#if CONFIG_TASK_WDT
			bk_task_wdt_feed();
#endif
		}
		bk_delay_us(100);
		waited_us += 100U;
	} while (waited_us < (AP_POLL_TIMEOUT_MS * 1000U));

	if (done != 0x11U) {
		dump_block_fails(vol, clk, vdddig, AP_RC_POLL_TIMEOUT, out_mb, out_mc);
		return AP_RC_POLL_TIMEOUT;
	}

	status = ap_mchk_read(3U);
	/* bit2 latches an MBIST block failure, bit5 a MCHECK failure; both are
	 * real BIST verdicts (see the ATE 55 65 fix), while bit1 alone is PASS. */
	if ((status & ((0x1U << 2) | (0x1U << 5))) != 0U) {
		uint8_t mb = 0U;
		uint16_t mc = 0U;

		dump_block_fails(vol, clk, vdddig, AP_RC_FAIL_BIT_SET, &mb, &mc);
		if (out_mb != NULL) {
			*out_mb = mb;
		}
		if (out_mc != NULL) {
			*out_mc = mc;
		}

		/* Production tolerance: at 480 MHz an AHBPERI-only failure is
		 * accepted; any other block (or AHBPERI at another clock) fails.
		 * A fail bit with both masks empty names no failing block: that is
		 * not a BIST verdict, so it must not burn the permanent FAIL flag. */
		if (clk == 3U) {
			uint8_t mb_other = (uint8_t)(mb & ~0x02U);
			uint16_t mc_other = (uint16_t)(mc & ~0x0002U);

			if (((mb | mc) != 0U) && (mb_other == 0U) && (mc_other == 0U)) {
				ATP_LOG("clk=3 ahbperi fail tolerated");
				return AP_RC_OK;
			}
		}
		if ((mb | mc) == 0U) {
			ATP_LOG("fail bit without block mask: no BIST verdict");
			return AP_RC_FAIL_NO_MASK;
		}
		return AP_RC_FAIL_BIT_SET;
	}

	if ((status & (0x1U << 1)) == 0U) {
		dump_block_fails(vol, clk, vdddig, AP_RC_PASS_BIT_MISS, out_mb, out_mc);
		return AP_RC_PASS_BIT_MISS;
	}

	return AP_RC_OK;
}

/* ------------------------------------------------------------------------ */
/* Repair scan                                                               */
/* ------------------------------------------------------------------------ */
/* Parse MCHK_CFG[8 + slot][31:16]: the top bit is the hardware valid bit and
 * the low bits carry the repair address. 0 means "no valid entry". */
static uint32_t parse_repair_field(uint32_t raw_field, uint8_t addr_bits)
{
	uint32_t valid_bit = 1U << (addr_bits - 1U);
	uint32_t field_mask = (addr_bits >= 16U) ? 0xFFFFU : ((1U << addr_bits) - 1U);

	raw_field &= field_mask;
	if ((raw_field & valid_bit) == 0U) {
		return 0U;
	}
	return raw_field;
}

static uint32_t scan_repair(void)
{
	uint32_t raw_cnt = 0U;

	for (uint32_t s = 0U; s < sizeof(s_repair_sections) / sizeof(s_repair_sections[0]); s++) {
		const ap_repair_section_t *section = &s_repair_sections[s];

		for (uint32_t r = 0U; r < section->slot_count; r++) {
			uint32_t slot = (uint32_t)section->start_slot + r;
			uint32_t raw_field = ap_mchk_read(8U + slot) >> 16;
			uint32_t field = parse_repair_field(raw_field, section->addr_bits);
			uint32_t addr_mask = (section->addr_bits >= 16U) ?
					     0x7FFFU : ((1U << (section->addr_bits - 1U)) - 1U);
			uint32_t addr;
			uint32_t entry;
			bool duplicate = false;
			uint32_t first_empty = section->slot_count;

			if (field == 0U) {
				continue;
			}
			addr = field & addr_mask;
			raw_cnt++;

			/* Deduplicate only inside this memory instance: equal
			 * addresses in different sections are different targets. */
			for (uint32_t j = 0U; j < section->slot_count; j++) {
				uint32_t out_slot = (uint32_t)section->start_slot + j;

				if (((s_repair_acc[out_slot] & 0x80000000U) != 0U) &&
				    ((s_repair_acc[out_slot] & addr_mask) == addr)) {
					duplicate = true;
					break;
				}
				if ((s_repair_acc[out_slot] == 0U) &&
				    (first_empty == section->slot_count)) {
					first_empty = j;
				}
			}
			if (duplicate) {
				continue;
			}
			if (first_empty >= section->slot_count) {
				s_repair_overflow = true;
				ATP_LOG("%s repair section overflow addr=0x%04x cap=%u",
					section->name, (unsigned)addr,
					(unsigned)section->slot_count);
				continue;
			}

			/* Final OTP word layout:
			 *   bit31      = valid
			 *   bit[22:16] = slot index
			 *   bit[15:0]  = raw repair field (valid + address) */
			entry = 0x80000000U |
				(((uint32_t)section->start_slot + first_empty) << 16) |
				field;
			s_repair_acc[(uint32_t)section->start_slot + first_empty] = entry;
		}
	}

	return raw_cnt;
}

static uint32_t repair_union_count(void)
{
	uint32_t cnt = 0U;

	for (uint32_t i = 0U; i < 128U; i++) {
		if ((s_repair_acc[i] & 0x80000000U) != 0U) {
			cnt++;
		}
	}
	return cnt;
}

/* ------------------------------------------------------------------------ */
/* Sweep                                                                     */
/* ------------------------------------------------------------------------ */
/* Production runs one pass over the three combos. Bring-up images may raise
 * this to repeat the sequence and increase the reproduction rate of an
 * intermittent fault. */
#ifndef AP_MBIST_SWEEP_ROUNDS
#define AP_MBIST_SWEEP_ROUNDS 1
#endif

static ap_result_t ap_sweep(void)
{
	ap_result_t res;
	uint32_t ema_h;
	uint32_t ema_l;
	uint32_t raw_total = 0U;

	memset(&res, 0, sizeof(res));

	if (ap_mbist_aborted()) {
		res.stage = AP_STAGE_BRINGUP;
		return res;
	}

	if (ap_power_on() != 0) {
		res.stage = 1U;
		return res;
	}

	/* Latch combo0 EMA before the first boot so ISP/NPU sample the right pair. */
	ap_resolve_ema(s_combos[0][1], &ema_h, &ema_l);
	ap_program_ema(ema_h, ema_l);
#if !CONFIG_SPE
	/* A rejected NSC gateway call means the EMA margin or the AP clock state was
	 * not programmed; the sweep would run on the wrong corner, so report no
	 * verdict and leave OTP untouched (the boot retries). */
	if (s_ns_gateway_fault) {
		ATP_LOG("AP MBIST: Secure gateway rejected a register access, no verdict");
		res.stage = AP_STAGE_NO_VERDICT;
		return res;
	}
#endif

	if (ap_boot_cores(&res.dbg) != 0) {
		ATP_LOG("sweep: boot cores failed sys3=0x%x sys4=0x%x",
			(unsigned)res.dbg.sys3, (unsigned)res.dbg.sys4_after);
		res.stage = 1U;
		return res;
	}
	ATP_LOG("boot ok: sys4=0x%x sys5=0x%x sys3=0x%x",
		(unsigned)ap_syscfg_read(0x4U), (unsigned)ap_syscfg_read(0x5U),
		(unsigned)ap_syscfg_read(0x3U));

	/* s_repair_acc already holds valid OTP records preloaded by
	 * ap_mbist_prepare(); scan_repair() only fills the remaining per-RAM
	 * slots, so the section limit also caps the merged result. */
	s_repair_overflow = false;
	ap_mchk_write(0x2U, AP_MCHK_READY_CFG);

	{
#if CONFIG_AP_MBIST_DEBUG
		uint64_t t_sweep_start = bk_get_tick();
#endif

	for (uint32_t step = 0U; step < (AP_COMBO_COUNT * AP_MBIST_SWEEP_ROUNDS);
	     step++) {
		uint32_t i = step % AP_COMBO_COUNT;
		uint8_t vol = s_combos[i][0];
		uint8_t clk = s_combos[i][1];
		uint8_t vdddig = s_combos[i][2];
		uint8_t mb = 0U;
		uint16_t mc = 0U;
		ap_rc_t rc;
#if CONFIG_AP_MBIST_DEBUG
		uint64_t t_combo_start;
#endif

		/* Later combos (and every extra round) need a full AP system reset so
		 * ISP/NPU re-sample the new EMA margins; EMA is programmed after the
		 * reset and before the cores are released. */
		if (step > 0U) {
			ap_pmu_big_reset();
			stage_stubs();
			ap_resolve_ema(clk, &ema_h, &ema_l);
			ap_program_ema(ema_h, ema_l);
			if (ap_reboot_cores() != 0) {
				res.stage = 1U;
				res.combo_idx = (uint8_t)i;
				res.dbg.sys3 = ap_syscfg_read(0x3U);
				res.dbg.sys4_after = ap_syscfg_read(0x4U);
				return res;
			}
		}

		arm_one(vol, clk, vdddig);
#if CONFIG_AP_MBIST_DEBUG
		ap_mbist_dbg_snapshot(i, vol, clk, vdddig);
		t_combo_start = bk_get_tick();
#endif

		rc = fire_one(vol, clk, vdddig, &mb, &mc);
		if (rc != AP_RC_OK) {
			/* A fail bit with a non-empty block mask is a BIST verdict:
			 * still scan the repair slots and write the maximum repair
			 * set (stage 2). A poll timeout, a missing pass bit or a
			 * fail bit with both masks empty is a test infrastructure
			 * problem and must stay retryable (stage 4). */
			if (rc == AP_RC_FAIL_BIT_SET) {
				uint32_t this_cnt __attribute__((unused)) = scan_repair();

				res.repair_total = (uint16_t)repair_union_count();
				ATP_LOG("combo[%u] BIST FAIL vol=0x%02x clk=%u vdddig=0x%02x "
					"repair_raw=%u repair_dedup=%u",
					(unsigned)i, vol, clk, vdddig, (unsigned)this_cnt,
					(unsigned)res.repair_total);
			}
			/* After an abort the autostart already held the engine in reset;
			 * do not release it again on the way out. */
			if (!ap_mbist_aborted()) {
				mchk_reset_ready();
			}
			res.stage = (rc == AP_RC_FAIL_BIT_SET) ?
				    AP_STAGE_BIST_FAIL : AP_STAGE_NO_VERDICT;
#if !CONFIG_SPE
			/* stage 2 also burns OTP (save_repair_otp). A rejected gateway
			 * call makes the FAIL verdict untrustworthy (wrong corner or stale
			 * status), so downgrade it to no-verdict before it can write. */
			if (s_ns_gateway_fault) {
				res.stage = AP_STAGE_NO_VERDICT;
			}
#endif
			res.combo_idx = (uint8_t)i;
			res.rc = (uint8_t)rc;
			res.mbist_mask = mb;
			res.mchk_mask = mc;
			return res;
		}

		{
			uint32_t this_cnt;
			uint32_t dedup __attribute__((unused));

			this_cnt = scan_repair();
			dedup = repair_union_count();

			raw_total += this_cnt;
			ATP_LOG("combo[%u] PASS vol=0x%02x clk=%u vdddig=0x%02x "
				"repair_raw=%u repair_dedup=%u raw_total=%u",
				(unsigned)i, vol, clk, vdddig,
				(unsigned)this_cnt, (unsigned)dedup,
				(unsigned)raw_total);
#if CONFIG_AP_MBIST_DEBUG
			ATP_LOG("[dbg] combo[%u] time=%u ms", (unsigned)i,
				(unsigned)tick_delta_ms(t_combo_start));
#endif
		}

		/* A 0x06 reset clears MCHK_CFG[8..135]; only reset after the scan. */
		mchk_reset_ready();
	}

#if CONFIG_AP_MBIST_DEBUG
	ATP_LOG("[dbg] scan time=%u ms (first trigger -> last repair scan, excludes power-on/OTP)",
		(unsigned)tick_delta_ms(t_sweep_start));
#endif
	}

	res.repair_total = (uint16_t)repair_union_count();
#if !CONFIG_SPE
	/* A gateway rejection during a later combo (EMA re-program / clock setup)
	 * also invalidates the verdict even if every fire_one() looked clean. */
	if (s_ns_gateway_fault) {
		ATP_LOG("AP MBIST: Secure gateway rejected a register access, no verdict");
		res.stage = AP_STAGE_NO_VERDICT;
		return res;
	}
#endif
	if (s_repair_overflow || (res.repair_total > AP_OTP_REPAIR_LIMIT)) {
		ATP_LOG("repair overflow: total=%u limit=%u",
			(unsigned)res.repair_total, (unsigned)AP_OTP_REPAIR_LIMIT);
		res.stage = 3U;
	}

	return res;
}

/* ------------------------------------------------------------------------ */
/* OTP                                                                       */
/* ------------------------------------------------------------------------ */
static uint32_t rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

#if CONFIG_AP_MBIST_SELFTEST
static uint8_t s_selftest_otp[AP_OTP_ITEM_SIZE];

/* Read by the self-test stub of hal_ap_mem_check_restore_from_otp() so the AP
 * boot path can be validated without programming OTP_M55SUB_MEMCHECK. */
const uint8_t *ap_mbist_selftest_blob(void)
{
	return s_selftest_otp;
}
#endif

/* ------------------------------------------------------------------------ */
/* MEMCHK completion (58 lock fields) and OTP merge                          */
/* ------------------------------------------------------------------------ */
/* One-shot completion check. bk_otp_apb_write_permission() locks the 58 words in
 * ascending order, so the LAST word is the completion marker: it stays
 * read-write until every word before it has been locked. Reading only the first
 * word would accept an item whose lock was interrupted by a power loss and leave
 * the remaining 57 words writable forever.
 *
 * A lock interrupted after a prefix of the words was locked cannot be completed
 * with data (bk_otp_apb_update() itself checks the first word), so the partial
 * case finishes the lock instead of re-running a sweep whose result could never
 * be burned. Two words are read per boot, then the answer is cached. */

/* OTP_M55SUB_MEMCHECK access. The Secure CP drives the OTP driver directly;
 * the TF-M Non-Secure CP reaches the same item through the OTP NSC gateways
 * (CONFIG_TFM_OTP_NSC). The word permission helper stays item-relative so the
 * NS side never passes an absolute OTP location. */
#if CONFIG_SPE
static otp_privilege_t ap_otp_word_permission(uint32_t word_index)
{
	return bk_otp_apb_read_permission_by_location(AP_OTP_ITEM_FIRST_WORD + word_index);
}

static bk_err_t ap_otp_write_permission(otp_privilege_t permission)
{
	return bk_otp_apb_write_permission(OTP_M55SUB_MEMCHECK, permission);
}

static bk_err_t ap_otp_read(uint8_t *buf, uint32_t size)
{
	return bk_otp_apb_read(OTP_M55SUB_MEMCHECK, buf, size);
}

static bk_err_t ap_otp_update(const uint8_t *buf, uint32_t size)
{
	return bk_otp_apb_update(OTP_M55SUB_MEMCHECK, (uint8_t *)(uintptr_t)buf, size);
}
#else
static otp_privilege_t ap_otp_word_permission(uint32_t word_index)
{
	uint32_t permission = 0U;
	bk_err_t rc;

	rc = bk_otp_read_word_permission_nsc(OTP_NSC_MAP_APB,
					     (uint32_t)OTP_M55SUB_MEMCHECK,
					     word_index, &permission);
	/* An NSC failure must not look like a locked item: OTP_NO_ACCESS is a
	 * known permission and would silently skip the sweep. 0xFF is rejected by
	 * otp_permission_known() so the boot retries and the result line reports it. */
	return (rc == BK_OK) ? (otp_privilege_t)permission : (otp_privilege_t)0xFFU;
}

static bk_err_t ap_otp_write_permission(otp_privilege_t permission)
{
	return bk_otp_write_permission_nsc(OTP_NSC_MAP_APB,
					   (uint32_t)OTP_M55SUB_MEMCHECK,
					   (uint32_t)permission);
}

static bk_err_t ap_otp_read(uint8_t *buf, uint32_t size)
{
	return bk_otp_read_nsc(OTP_NSC_MAP_APB, (uint32_t)OTP_M55SUB_MEMCHECK,
			       buf, size);
}

static bk_err_t ap_otp_update(const uint8_t *buf, uint32_t size)
{
	return bk_otp_update_nsc(OTP_NSC_MAP_APB, (uint32_t)OTP_M55SUB_MEMCHECK,
				 buf, size);
}
#endif

static int memchk_lock_all(void)
{
#if CONFIG_AP_MBIST_SELFTEST
	return 0;
#else
	if (ap_otp_write_permission(OTP_READ_ONLY) != BK_OK) {
		ATP_LOG("lock OTP_M55SUB_MEMCHECK read-only failed");
		return -1;
	}
	/* Read back the first and last lock words: the last word is the one-shot
	 * completion marker, and a lock that reported success but did not take must
	 * not be trusted. A failed read-back leaves the item retryable. */
	if (((uint32_t)ap_otp_word_permission(0U) != (uint32_t)OTP_READ_ONLY) ||
	    ((uint32_t)ap_otp_word_permission(AP_OTP_ITEM_WORDS - 1U) != (uint32_t)OTP_READ_ONLY)) {
		ATP_LOG("lock OTP_M55SUB_MEMCHECK verify failed, item stays retryable");
		return -1;
	}
	return 0;
#endif
}

#if !CONFIG_AP_MBIST_SELFTEST
static bool otp_permission_known(uint32_t value)
{
	return (value == (uint32_t)OTP_NO_ACCESS) ||
	       (value == (uint32_t)OTP_READ_ONLY) ||
	       (value == (uint32_t)OTP_READ_WRITE);
}
#endif

static int memchk_lock_scan(bool *locked)
{
	*locked = false;
#if CONFIG_AP_MBIST_SELFTEST
	return 0;
#else
	uint32_t first_permission;
	uint32_t last_permission;

	if (s_memchk_locked_cached) {
		*locked = true;
		return 0;
	}

	last_permission = (uint32_t)
		ap_otp_word_permission(AP_OTP_ITEM_WORDS - 1U);
	if (!otp_permission_known(last_permission)) {
		/* OTP access error: lock nothing, retry on the next boot. */
		ATP_LOG("MEMCHK lock read failed, skip test");
		return -1;
	}

	if (last_permission == (uint32_t)OTP_READ_WRITE) {
		first_permission = (uint32_t)
			ap_otp_word_permission(0U);
		if (!otp_permission_known(first_permission)) {
			ATP_LOG("MEMCHK lock read failed, skip test");
			return -1;
		}
		if (first_permission == (uint32_t)OTP_READ_WRITE) {
			return 0;   /* untouched: run the sweep */
		}
		/* Interrupted lock: finish it, the data write is already impossible. */
		if (memchk_lock_all() != 0) {
			/* The read-back verify failed, so the item is neither fully
			 * locked nor writable: do not treat it as complete (0 rows). */
			ATP_LOG("MEMCHK partial lock: re-lock failed, skip test");
			return -1;
		}
	}

	*locked = true;
	s_memchk_locked_cached = true;
	return 0;
#endif
}

static uint32_t repair_otp_count(void)
{
#if CONFIG_AP_MBIST_SELFTEST
	return repair_union_count();
#else
	uint8_t buf[AP_OTP_ITEM_SIZE];
	uint32_t count = 0U;

	if (ap_otp_read(buf, sizeof(buf)) != BK_OK) {
		return 0U;
	}
	for (uint32_t off = 0U; off < sizeof(buf); off += 4U) {
		if ((rd_le32(&buf[off]) & 0x80000000U) != 0U) {
			count++;
		}
	}
	return count;
#endif
}

/* Burn the merged repair set into OTP_M55SUB_MEMCHECK and lock all 58 words
 * read-only. Existing OTP words keep their positions, so the update only adds
 * bits; new records fill empty words in ascending slot order. Per-RAM
 * slot_count is checked before every new record, then the global 20-word
 * budget. Returns 0 on success, negative on OTP failure. */
static int save_repair_otp(void)
{
	uint32_t total = 0U;

#if CONFIG_AP_MBIST_SELFTEST
	/* Self-test: print the exact records that would be burned and hand them
	 * to the AP boot path through the RAM stub instead of OTP. */
	memset(s_selftest_otp, 0, sizeof(s_selftest_otp));
	for (uint32_t slot = 0U; slot < 128U; slot++) {
		if ((s_repair_acc[slot] & 0x80000000U) == 0U) {
			continue;
		}
		if (total >= AP_OTP_REPAIR_LIMIT) {
			s_repair_overflow = true;
			ATP_LOG("selftest: repair union > %u, truncate",
				(unsigned)AP_OTP_REPAIR_LIMIT);
			break;
		}
		wr_le32(&s_selftest_otp[total * 4U], s_repair_acc[slot]);
		total++;
	}
	ATP_LOG("selftest: %u repair words kept in RAM (OTP not written)",
		(unsigned)total);
	for (uint32_t i = 0U; i < total; i++) {
		ATP_LOG("  repair[%u]=0x%08x", (unsigned)i,
			(unsigned)rd_le32(&s_selftest_otp[i * 4U]));
	}
	return 0;
#else
	uint8_t want[AP_OTP_ITEM_SIZE];
	uint8_t verify[AP_OTP_ITEM_SIZE];
	uint32_t existing_used = 0U;
	uint32_t added = 0U;
	bool need_write = false;

	if (!s_existing_loaded) {
		ATP_LOG("existing OTP snapshot missing, abort repair write");
		return -1;
	}

	/* Keep every existing OTP word at its original position: OTP can only
	 * add bits, so an existing record must not move to another word. */
	memcpy(want, s_existing_otp, sizeof(want));
	for (uint32_t w = 0U; w < AP_OTP_ITEM_WORDS; w++) {
		if (rd_le32(&want[w * 4U]) != 0U) {
			existing_used++;
		}
	}
	total = existing_used;

	for (uint32_t slot = 0U; slot < 128U; slot++) {
		const ap_repair_section_t *section;
		uint32_t entry = s_repair_acc[slot];
		uint32_t used_in_section = 0U;
		uint32_t free_word = AP_OTP_ITEM_WORDS;
		bool slot_present = false;

		if ((entry & 0x80000000U) == 0U) {
			continue;
		}
		if (s_existing_present[slot]) {
			continue;   /* already preserved in s_existing_otp */
		}

		section = repair_section_for_slot(slot);
		if (section == NULL) {
			ATP_LOG("merge: slot 0x%x has no section, drop", (unsigned)slot);
			continue;
		}

		/* One pass over the target word list: count this section, detect
		 * a record already using the same slot (existing wins), and
		 * remember the first empty word. */
		for (uint32_t w = 0U; w < AP_OTP_ITEM_WORDS; w++) {
			uint32_t word = rd_le32(&want[w * 4U]);
			uint32_t wslot;

			if (word == 0U) {
				if (free_word == AP_OTP_ITEM_WORDS) {
					free_word = w;
				}
				continue;
			}
			wslot = (word >> 16) & 0x7FU;
			if (wslot == slot) {
				slot_present = true;
			}
			if ((wslot >= section->start_slot) &&
			    (wslot < (uint32_t)section->start_slot + section->slot_count)) {
				used_in_section++;
			}
		}

		if (slot_present) {
			ATP_LOG("merge: slot 0x%x already programmed, keep existing",
				(unsigned)slot);
			continue;
		}
		if (used_in_section >= section->slot_count) {
			s_repair_overflow = true;
			ATP_LOG("%s repair section full addr=0x%04x cap=%u, drop",
				section->name, (unsigned)(entry & 0xFFFFU),
				(unsigned)section->slot_count);
			continue;
		}
		if (total >= AP_OTP_REPAIR_LIMIT) {
			s_repair_overflow = true;
			ATP_LOG("merge: OTP budget full existing=%u limit=%u, drop slot=0x%x",
				(unsigned)existing_used, (unsigned)AP_OTP_REPAIR_LIMIT,
				(unsigned)slot);
			break;
		}
		if (free_word >= AP_OTP_ITEM_WORDS) {
			s_repair_overflow = true;
			ATP_LOG("merge: no empty OTP word, drop slot=0x%x",
				(unsigned)slot);
			break;
		}

		wr_le32(&want[free_word * 4U], entry);
		total++;
		added++;
		need_write = true;
	}

#if CONFIG_AP_MBIST_DEBUG
	uint32_t otp_update_ms = 0U;
	uint32_t otp_lock_ms = 0U;
	uint64_t t_otp = bk_get_tick();
#endif

	if (need_write) {
		if (ap_otp_update(want, sizeof(want)) != BK_OK) {
			ATP_LOG("write OTP_M55SUB_MEMCHECK failed existing=%u new=%u",
				(unsigned)existing_used, (unsigned)added);
			return -1;
		}

		/* Verify before locking: a brown-out during the burn can leave a
		 * word partially programmed even though the driver reported success. */
		memset(verify, 0, sizeof(verify));
		if (ap_otp_read(verify, sizeof(verify)) != BK_OK) {
			ATP_LOG("verify read OTP_M55SUB_MEMCHECK failed");
			return -1;
		}
		for (uint32_t w = 0U; w < AP_OTP_ITEM_WORDS; w++) {
			uint32_t got = rd_le32(&verify[w * 4U]);
			uint32_t exp = rd_le32(&want[w * 4U]);

			if (got != exp) {
				ATP_LOG("verify word[%u] mismatch: 0x%08x != 0x%08x",
					(unsigned)w, (unsigned)got, (unsigned)exp);
				return -1;
			}
		}
	}

#if CONFIG_AP_MBIST_DEBUG
	otp_update_ms = tick_delta_ms(t_otp);
	t_otp = bk_get_tick();
#endif

	/* All-zero item without new records is still locked: that is the
	 * one-shot completion marker. A failed lock leaves the item retryable, so
	 * report failure instead of printing a PASS for an unprotected item. */
	if (memchk_lock_all() != 0) {
		ATP_LOG("lock OTP_M55SUB_MEMCHECK failed, item stays retryable");
		return -1;
	}
#if CONFIG_AP_MBIST_DEBUG
	otp_lock_ms = tick_delta_ms(t_otp);
	ATP_LOG("[dbg] otp commit: update+verify=%u ms, lock=%u ms",
		(unsigned)otp_update_ms, (unsigned)otp_lock_ms);
#endif
	s_memchk_locked_cached = true;
	ATP_LOG("OTP_M55SUB_MEMCHECK merged: existing=%u new=%u total=%u, locked RO",
		(unsigned)existing_used, (unsigned)added, (unsigned)total);
	for (uint32_t w = 0U; w < AP_OTP_ITEM_WORDS; w++) {
		uint32_t word = rd_le32(&want[w * 4U]);

		if (word != 0U) {
			ATP_LOG("  repair[%u]=0x%08x", (unsigned)w, (unsigned)word);
		}
	}
	return 0;
#endif
}

static const ap_repair_section_t *repair_section_for_slot(uint32_t slot)
{
	for (uint32_t i = 0U; i < sizeof(s_repair_sections) / sizeof(s_repair_sections[0]); i++) {
		const ap_repair_section_t *section = &s_repair_sections[i];

		if ((slot >= section->start_slot) &&
		    (slot < (uint32_t)section->start_slot + section->slot_count)) {
			return section;
		}
	}
	return NULL;
}

/* Read the OTP repair snapshot, validate every record against its section and
 * preload it into s_repair_acc[]. Preloading before scan_repair() makes the
 * existing records occupy their original slots, so the section slot_count and
 * the address deduplication cover the merged set, not only the new sweep. */
static int load_existing_repair(void)
{
	memset(s_existing_otp, 0, sizeof(s_existing_otp));
	memset(s_existing_present, 0, sizeof(s_existing_present));
	s_existing_loaded = false;

#if CONFIG_AP_MBIST_SELFTEST
	return 0;
#else
	if (ap_otp_read(s_existing_otp, sizeof(s_existing_otp)) != BK_OK) {
		ATP_LOG("read OTP_M55SUB_MEMCHECK failed");
		return -1;
	}

	for (uint32_t off = 0U; off < sizeof(s_existing_otp); off += 4U) {
		uint32_t word = rd_le32(&s_existing_otp[off]);
		uint32_t slot;
		uint32_t field;
		const ap_repair_section_t *section;

		if ((word & 0x80000000U) == 0U) {
			continue;
		}
		slot = (word >> 16) & 0x7FU;
		section = repair_section_for_slot(slot);
		if (section == NULL) {
			ATP_LOG("existing repair slot 0x%x has no section, keep raw",
				(unsigned)slot);
			continue;
		}
		field = parse_repair_field(word & 0xFFFFU, section->addr_bits);
		if (field == 0U) {
			ATP_LOG("existing repair slot 0x%x field invalid, keep raw",
				(unsigned)slot);
			continue;
		}
		if (s_repair_acc[slot] != 0U) {
			ATP_LOG("existing repair duplicates slot 0x%x, keep first",
				(unsigned)slot);
			continue;
		}
		s_repair_acc[slot] = 0x80000000U | (slot << 16) | field;
		s_existing_present[slot] = true;
	}

	s_existing_loaded = true;
	ATP_LOG("existing repair loaded");
	return 0;
#endif
}

/* One-time table check: 56 sections must start at 0, be contiguous, use 2 or 4
 * slots and cover exactly 128 slots. A typo here would silently skip a memory
 * instance and still report PASS. */
static bool repair_sections_valid(void)
{
	uint32_t next_slot = 0U;

	for (uint32_t i = 0U; i < sizeof(s_repair_sections) / sizeof(s_repair_sections[0]); i++) {
		const ap_repair_section_t *section = &s_repair_sections[i];

		if ((section->start_slot != next_slot) ||
		    ((section->slot_count != 2U) && (section->slot_count != 4U)) ||
		    (section->addr_bits == 0U) || (section->addr_bits > 16U)) {
			ATP_LOG("repair table invalid: %s start=%u expect=%u count=%u bits=%u",
				section->name, (unsigned)section->start_slot,
				(unsigned)next_slot, (unsigned)section->slot_count,
				(unsigned)section->addr_bits);
			return false;
		}
		next_slot += section->slot_count;
	}

	if (next_slot != 128U) {
		ATP_LOG("repair table invalid: covers %u slots, expect 128",
			(unsigned)next_slot);
		return false;
	}
	return true;
}

/* ------------------------------------------------------------------------ */
/* Sweep run                                                                 */
/* ------------------------------------------------------------------------ */
/* Run the sweep and the one-shot OTP commit. Called synchronously from
 * driver_init(), so the boot is blocked for the sweep budget (and, on a blank
 * part, for the one-shot OTP commit); the long poll loop feeds the task
 * watchdog while it waits. */
static void ap_mbist_run(void)
{
	ap_result_t res;
	bool otp_ok = true;
	uint64_t t_total;
	uint32_t total_ms = 0U;

	/* Arm the production budget before the first hardware access. */
	{
		uint64_t hz = bk_get_ticks_per_second();

		if (hz == 0U) {
			hz = 1U;
		}
		s_deadline_tick = bk_get_tick() +
				  ((uint64_t)AP_AUTOSTART_TIMEOUT_MS * hz) / 1000U;
	}

	save_state(&s_saved);

	/* The AP is reset during the sweep; block CP low-voltage entry so the PM
	 * state machine cannot power the AP domain down mid-test. APP1 is a spare
	 * application vote and does not clobber the main APP policy. Record that
	 * the vote is held so teardown returns exactly this vote. */
	if (!s_pm_vote_held) {
		(void)bk_pm_module_vote_sleep_ctrl(PM_SLEEP_MODULE_NAME_APP1, 0, 0);
		s_pm_vote_held = true;
	}

	/* The sweep resets the AP cores; tell the CP heartbeat monitor the AP is
	 * intentionally powered off so it does not assert after the heartbeats
	 * stop. */
	mb_ipc_reset_notify(CONFIG_AP_SYS_MASTER_CPU_ID, 0);

	ATP_LOG("AP MBIST/MCHECK sweep start, AP cores will be reset");

	/* Full test time: AP power-on and core boot, the three combos with their
	 * repair scans, and the OTP merge/burn/lock. This is the number to compare
	 * with the FT sweep time. */
	t_total = bk_get_tick();
	res = ap_sweep();

	/* Quiesce the MCHK engine and return the CP to its pre-test state even
	 * on failure. */
	ap_mbist_teardown();

	if (ap_mbist_aborted()) {
		/* The budget expired mid-sweep: leave OTP untouched so the next boot
		 * retries. */
		total_ms = tick_delta_ms(t_total);
		ATP_LOG("sweep deadline expired, no OTP write");
		ATP_RESULT_LOG(1U, 0U, total_ms);
		return;
	}

	switch (res.stage) {
	case AP_STAGE_PASS:
	case AP_STAGE_BIST_FAIL:
	case AP_STAGE_OVERFLOW:
		/* A BIST verdict: write the maximum repair set and lock the item. */
		if (save_repair_otp() != 0) {
			otp_ok = false;
			ATP_LOG("OTP repair merge/write failed, AP starts without the new repair words");
		}
		break;

	case AP_STAGE_BRINGUP:
	case AP_STAGE_NO_VERDICT:
	default:
		/* No BIST verdict: leave OTP untouched so the next boot retries. */
		break;
	}

	/* t_total is set right before the sweep; the OTP commit above is part of
	 * the measured window. */
	total_ms = tick_delta_ms(t_total);
	ATP_LOG("[dbg] total time=%u ms (AP power-on -> OTP commit)",
		(unsigned)total_ms);
	ATP_RESULT_LOG(((res.stage == AP_STAGE_PASS) && otp_ok) ? 0U : 1U,
		       repair_otp_count(), total_ms);
}

/* ------------------------------------------------------------------------ */
/* Boot autostart                                                            */
/* ------------------------------------------------------------------------ */
/* Returns 0 when the sweep must run, 1 when the test is already complete
 * (silent skip), -1 when the test cannot run this boot. */
static int ap_mbist_prepare(void)
{
	bool sections_valid;

	/* The self-test build never touches OTP, so it must re-run the sweep even
	 * on a sample whose MEMCHK item is already locked. */
#if !CONFIG_AP_MBIST_SELFTEST
	bool locked = false;

	if (memchk_lock_scan(&locked) != 0) {
		ATP_LOG("autostart: MEMCHK lock read failed, skip test");
		return -1;
	}
	if (locked) {
		return 1;
	}
#endif

	sections_valid = repair_sections_valid();
	if (!sections_valid) {
		ATP_LOG("autostart: repair section table invalid, skip test");
		return -1;
	}

	memset(s_repair_acc, 0, sizeof(s_repair_acc));
	s_repair_overflow = false;
	if (load_existing_repair() != 0) {
		ATP_LOG("autostart: existing OTP read failed, skip test");
		return -1;
	}
	return 0;
}

#if !CONFIG_SPE && CONFIG_AP_MBIST_ENABLE && CONFIG_AP_MBIST_DEBUG
/* One-shot negative self-test for the NSC gateways. It only needs the debug
 * switch: an out-of-range index (or, after the range check, a Secure pointer)
 * must be rejected with the documented error before the sweep can burn OTP.
 * Any unexpected result skips the sweep so a broken boundary cannot program
 * OTP_M55SUB_MEMCHECK. */
static int ap_mbist_nsc_selftest(void)
{
	uint32_t value = 0U;
	uint32_t permission = 0U;
	int rc = 0;

	/* Failure lines use BK_LOGE: ATP_LOG is compiled out when
	 * CONFIG_RELEASE_VERSION is set, and a silently skipped sweep would hide
	 * exactly the boundary failure this probe exists to catch. */
	if (psa_ap_mchk_read(0x100U, &value) != BK_ERR_PARAM) {
		BK_LOGE("ap_mbist", "nsc selftest FAIL: mchk read index accepted\r\n");
		rc = -1;
	}
	/* Index 3 is a status register; only the control register may be written. */
	if (psa_ap_mchk_write(0x03U, 0U) != BK_ERR_PARAM) {
		BK_LOGE("ap_mbist", "nsc selftest FAIL: mchk write index accepted\r\n");
		rc = -1;
	}
	if (psa_ap_syscfg_read(0x09U, &value) != BK_ERR_PARAM) {
		BK_LOGE("ap_mbist", "nsc selftest FAIL: syscfg read index accepted\r\n");
		rc = -1;
	}
	/* Index 3 is read-only, so the write whitelist must reject it. */
	if (psa_ap_syscfg_write(0x03U, 0U) != BK_ERR_PARAM) {
		BK_LOGE("ap_mbist", "nsc selftest FAIL: syscfg write index accepted\r\n");
		rc = -1;
	}
	if (bk_otp_read_word_permission_nsc(OTP_NSC_MAP_APB, 0xFFFFU, 0U,
					    &permission) != BK_ERR_OTP_INDEX_WRONG) {
		BK_LOGE("ap_mbist", "nsc selftest FAIL: otp item accepted\r\n");
		rc = -1;
	}
	/* 0x48010008 is the Secure alias of the AP MEM_CHECK control register
	 * (index 0x02). If the gateway ever lost its range check, it would write
	 * the register value it just read back to that same register, so the probe
	 * cannot damage Secure SRAM even when the boundary is broken. */
	if (psa_ap_mchk_read(0x02U, (uint32_t *)(uintptr_t)0x48010008U) != BK_ERR_PARAM) {
		BK_LOGE("ap_mbist", "nsc selftest FAIL: Secure pointer accepted\r\n");
		rc = -1;
	}
	if (rc == 0) {
		ATP_LOG("nsc selftest PASS");
	}
	return rc;
}
#endif

/* Run the one-shot test when the MEMCHK item is still fully read-write. Called
 * from driver_init() before the shared PSRAM controller is initialized, so the
 * sweep and the OTP merge finish before any PSRAM access and before the CP
 * application starts. The AP itself is released later by bk_start_ap_system().
 *
 * The sweep runs synchronously on the caller's thread: the boot is blocked for
 * at most AP_AUTOSTART_TIMEOUT_MS, and every exit path leaves the AP in the
 * powered/reset state that the start path expects. A budget overrun leaves OTP
 * untouched and starts the AP without a verdict, because a chip that boots
 * without a completed memory check is better than one that never boots.
 *
 * Returns 0 when the caller may start the AP. */
int ap_mbist_autostart(void)
{
	int prepare_ret;

#if CONFIG_AP_MBIST_ENABLE
	/* Skip silently when the CP linker script did not reserve the window at the
	 * address the stub payloads were linked for; otherwise the heap could
	 * overwrite the staged stubs. This is a project build configuration (also
	 * caught by the linker ASSERT on a reserved layout), not a test result, so
	 * the driver must not brick the board and must not print anything. The
	 * symbol is weak so projects with their own reduced CP RAM layout still
	 * link and skip the sweep at run time. */
	extern uint8_t __ap_mbist_stub_start[] __attribute__((weak));

	if ((uint32_t)(uintptr_t)__ap_mbist_stub_start != AP_STUB_CPU0_ADDR) {
		return 0;
	}
#endif

#if !CONFIG_SPE && CONFIG_AP_MBIST_ENABLE && CONFIG_AP_MBIST_DEBUG
	if (ap_mbist_nsc_selftest() != 0) {
		/* The TrustZone boundary did not behave as documented: do not let the
		 * sweep run and program OTP from an unverified gateway. */
		return 0;
	}
#endif
	prepare_ret = ap_mbist_prepare();
	if (prepare_ret != 0) {
		if (prepare_ret < 0) {
			ATP_RESULT_LOG(1U, 0U, 0U);
		}
		return 0;
	}

	ap_mbist_run();
	return 0;
}

#else  /* !CONFIG_SOC_BK7259 */

int ap_mbist_autostart(void)
{
	return 0;
}

#endif /* CONFIG_SOC_BK7259 */


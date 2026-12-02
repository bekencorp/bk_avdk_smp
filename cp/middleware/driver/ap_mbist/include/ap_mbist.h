#pragma once

#include <stdint.h>

/*
 * AP MBIST/MCHECK one-shot production test (cp/middleware/driver/ap_mbist).
 *
 * The CP (M52) powers up the AP subsystem, boots two bare-metal stubs from the
 * dedicated 4 KB CP-SRAM window at the fixed physical address 0x2805_C000
 * (link 0x2C05_C000 for a Secure CP, 0x3C05_C000 for the Non-Secure TF-M CP),
 * below the CP stacks and outside the heap, sweeps the three
 * production voltage/frequency combos and collects the repair words from the
 * AP memory-check engine. Existing records
 * in OTP_M55SUB_MEMCHECK are preloaded before the sweep, then the merged set is
 * written under the per-RAM slot limit and the 20-word OTP budget, and all 58
 * lock fields are set to read-only.
 *
 * The 58 lock fields are the one-shot completion criterion. They are locked in
 * ascending order, so the last word decides: read-only on the last word means
 * every word is locked. There is no separate OTP flag item.
 *
 * PASS, BIST failure and repair overflow all write the maximum repair set and
 * lock the item. A bring-up failure or a sweep without a verdict leaves OTP
 * untouched and retries on the next boot. Every finished run, including a run
 * that overran the boot budget, releases the AP: a chip that boots without a
 * completed memory check is better than one that never boots.
 *
 * driver_init() calls this before the shared PSRAM controller is initialized;
 * the AP_MBIST_ENABLE switch only decides whether that call is made, the module
 * itself is always compiled and linked.
 */

/*
 * Run the one-shot test when the last MEMCHK lock word is still read-write.
 * The sweep runs synchronously on the caller's thread and the boot is blocked
 * for at most the 1 s production budget.
 *
 * Returns 0 when the caller may start the AP: the chip was already tested, a
 * partial lock was completed, the lock read failed, or the sweep finished (any
 * stage, including a budget overrun).
 */
int ap_mbist_autostart(void);

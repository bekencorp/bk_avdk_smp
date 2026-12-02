// Copyright 2023-2028 Beken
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

/* Non-secure prototypes for the AP MEM_CHECK window gateways implemented in
 * the secure world (ap_mbist_nsc.c).
 *
 * The AP MEM_CHECK block (SOC_AP_MEM_CHECK_REG_BASE) is Secure Only, so the
 * Non-Secure cpu0_app cannot drive the AP MBIST/MCHECK sweep directly. These
 * gateways forward single 32-bit register reads/writes to the secure world,
 * which keeps the window Secure while still letting the NS sweep sequence
 * trigger the check and read the repair slots. reg is the word index inside
 * the window (0..AP_MCHK_MAX_REG). */

#pragma once

#include <stdint.h>
#include <common/bk_err.h>

#ifdef __cplusplus
extern "C" {
#endif

bk_err_t psa_ap_mchk_read(uint32_t reg, uint32_t *value);
bk_err_t psa_ap_mchk_write(uint32_t reg, uint32_t value);

/* The MCHK read gateway covers word index 0..135; the write gateway accepts
 * only the control register (index 0x02). The SYS_CFG registers the sweep uses
 * (0x4800_0000 window) are word index 0x03, 0x04, 0x05, 0x08, 0x0A and
 * 0x50..0x53 (EMA); 0x03 is read-only. The secure world only exposes these
 * whitelists, so any other index returns BK_ERR_PARAM. An output pointer that
 * is not Non-Secure memory also returns BK_ERR_PARAM. These registers are
 * Secure Only in the TF-M build; the NS AP MBIST power/retry paths reach them
 * through the secure world. Both gateways return BK_ERR_NOT_SUPPORT once the
 * AP PPHS has been applied (the sweep must run first). */
bk_err_t psa_ap_syscfg_read(uint32_t reg, uint32_t *value);
bk_err_t psa_ap_syscfg_write(uint32_t reg, uint32_t value);

#ifdef __cplusplus
}
#endif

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

/* ap_mbist_nsc: ARMv8-M CMSE gateways for the Secure-only AP MEM_CHECK window.
 *
 * TF-M runs as the Secure world (SPE) and the cpu0_app as Non-Secure. The AP
 * MEM_CHECK block is Secure Only (PPHS reg4 bit1), so the NS AP MBIST sweep
 * reaches it through these single-register gateways instead of mapping the
 * whole window Non-Secure. The MCHK word index is range-checked and the
 * SYS_CFG index is checked against a fixed whitelist, so NS cannot use the
 * gateways to touch unrelated secure MMIO. Output pointers are validated
 * with cmse_check_address_range so a Secure address passed by NS is rejected
 * instead of turning the gateway into an arbitrary Secure write.
 * __tz_c_veneer emits the SG stubs into .gnu.sgstubs, exported through
 * libtfm_s_veneers.a. */

#include <common/bk_include.h>
#include "security_defs.h"
#include "cmsis.h"
#include "arm_cmse.h"

/* Signatures mirror tfm/interface/include/tfm_ap_mbist_nsc.h; the secure build
 * does not put that interface directory on its include path. */

/* The sweep uses MCHK_CFG[0..7] for control/status and MCHK_CFG[8..135] for
 * the 128 repair slots. */
#define AP_MCHK_BASE      SOC_AP_MEM_CHECK_REG_BASE
#define AP_MCHK_MAX_REG   135U
/* NS only writes the control register: the sweep drives MCHK_CFG[2] (reset,
 * ready, trigger). The repair slots 8..135 are written by the MBIST hardware
 * and replayed from OTP in the secure world, so the NS write gateway exposes
 * this single register while the read gateway covers the whole window. */
#define AP_MCHK_CTRL_REG  0x02U

/* AP SYS_CFG window: only the registers the sweep actually touches are exposed.
 * 0x03 sys3 status (read-only), 0x04/0x05 CPU boot vectors, 0x08 AP clock,
 * 0x0A cluster clocks, 0x50..0x53 the key-locked EMA margin words. The window
 * stays Secure until the AP PPHS is applied (see the lifecycle latch below), so
 * the gateway uses the Secure alias. */
#define AP_SYSCFG_BASE     SOC_SYS_AHBP_REG_BASE

/* The NS caller must not hand the secure world a pointer into Secure memory:
 * without this check the secure world would write through it on NS's behalf,
 * which is an arbitrary Secure write primitive. cmse_check_address_range walks
 * the whole [p, p+size) range against SAU/IDAU (and the NS MPU for the access
 * flags) and rejects any Secure or NSC byte. */
static int ns_out_ptr_ok(const void *p, uint32_t size)
{
	return (p != NULL) && (size != 0U) &&
	       (cmse_check_address_range((void *)(uintptr_t)p, size,
					 CMSE_NONSECURE | CMSE_MPU_READWRITE) != NULL);
}

static int ap_syscfg_reg_readable(uint32_t reg)
{
	switch (reg) {
	case 0x03U:
	case 0x04U:
	case 0x05U:
	case 0x08U:
	case 0x0AU:
	case 0x50U:
	case 0x51U:
	case 0x52U:
	case 0x53U:
		return 1;
	default:
		return 0;
	}
}

static int ap_syscfg_reg_writable(uint32_t reg)
{
	switch (reg) {
	case 0x04U:
	case 0x05U:
	case 0x08U:
	case 0x0AU:
	case 0x50U:
	case 0x51U:
	case 0x52U:
	case 0x53U:
		return 1;
	default:
		return 0;
	}
}

/* Lifecycle latch: closed once bk_ap_sys_secure_open() has applied the AP PPHS.
 * From then on the Secure alias for the AP SYS_CFG window is invalid (a bus
 * fault) and the sweep must not run again, so every gateway returns
 * BK_ERR_NOT_SUPPORT instead of touching the window. This turns "the sweep
 * runs before PPHS" from a comment into an enforced invariant. */
static volatile uint32_t s_gate_closed;

void ap_mbist_nsc_close(void)
{
	s_gate_closed = 1U;
}

/* Link anchor: referenced from tfm_hal_get_ns_entry_point() under
 * CONFIG_AP_MBIST_NSC so --gc-sections keeps this TU and its veneers. */
void psa_ap_mbist_nsc_stub(void)
{
	return;
}

__tz_c_veneer bk_err_t psa_ap_mchk_read(uint32_t reg, uint32_t *value)
{
	if (s_gate_closed != 0U) {
		return BK_ERR_NOT_SUPPORT;
	}
	if ((reg > AP_MCHK_MAX_REG) || (ns_out_ptr_ok(value, sizeof(*value)) == 0)) {
		return BK_ERR_PARAM;
	}
	*value = ((volatile uint32_t *)(uintptr_t)AP_MCHK_BASE)[reg];
	return BK_OK;
}

__tz_c_veneer bk_err_t psa_ap_mchk_write(uint32_t reg, uint32_t value)
{
	if (s_gate_closed != 0U) {
		return BK_ERR_NOT_SUPPORT;
	}
	if (reg != AP_MCHK_CTRL_REG) {
		return BK_ERR_PARAM;
	}
	((volatile uint32_t *)(uintptr_t)AP_MCHK_BASE)[reg] = value;
	return BK_OK;
}

__tz_c_veneer bk_err_t psa_ap_syscfg_read(uint32_t reg, uint32_t *value)
{
	if (s_gate_closed != 0U) {
		return BK_ERR_NOT_SUPPORT;
	}
	if ((ap_syscfg_reg_readable(reg) == 0) ||
	    (ns_out_ptr_ok(value, sizeof(*value)) == 0)) {
		return BK_ERR_PARAM;
	}
	*value = ((volatile uint32_t *)(uintptr_t)AP_SYSCFG_BASE)[reg];
	return BK_OK;
}

__tz_c_veneer bk_err_t psa_ap_syscfg_write(uint32_t reg, uint32_t value)
{
	if (s_gate_closed != 0U) {
		return BK_ERR_NOT_SUPPORT;
	}
	if (ap_syscfg_reg_writable(reg) == 0) {
		return BK_ERR_PARAM;
	}
	((volatile uint32_t *)(uintptr_t)AP_SYSCFG_BASE)[reg] = value;
	return BK_OK;
}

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

/* otp_nsc: ARMv8-M CMSE Non-Secure-Callable OTP access for the CP core.
 *
 * TF-M runs as the Secure world (SPE); the cpu0_app runs Non-Secure (NSPE).
 * OTP banks the Secure world owns (the OTP1 key/efuse bank, or any OTP2 region
 * marked secure by the MPC) read back as zero from the NS alias. These gateways
 * let the NS side reach them through the secure world.
 *
 * The gateway is item-based: the NS side passes the map id (1 = OTP1, 2 = OTP2)
 * and the item index (otp1_id_t / otp2_id_t); the secure driver (otp_s.c)
 * resolves the offset/size/permission from the generated OTP map. __tz_c_veneer
 * emits an SG stub into .gnu.sgstubs exported through libtfm_s_veneers.a. */

#include <common/bk_include.h>
#include "security_defs.h"
#include "otp_s.h"
#include "arm_cmse.h"

/* The NS caller must not hand the secure world a pointer into Secure memory:
 * without this check the secure world would read or write through it on NS's
 * behalf. cmse_check_address_range walks the whole [p, p+size) range against
 * SAU/IDAU (and the NS MPU for the access flags) and rejects any Secure or NSC
 * byte. NULL keeps the per-function error code the OTP driver already returns;
 * a zero size is an empty buffer and is left to the driver (no dereference). */
static bk_err_t otp_ns_buf_check(const void *buf, uint32_t size, int flags)
{
	if (buf == NULL) {
		return BK_ERR_OTP_READ_BUFFER_NULL;
	}
	if ((size != 0U) &&
	    (cmse_check_address_range((void *)(uintptr_t)buf, size,
				      CMSE_NONSECURE | flags) == NULL)) {
		return BK_ERR_PARAM;
	}
	return BK_OK;
}

/* Link anchor: referenced from tfm_hal_get_ns_entry_point() under CONFIG_OTP_NSC
 * so --gc-sections keeps this TU (and its gateway veneers) in tfm_s. */
void psa_otp_nsc_stub(void)
{
	return;
}

/* Access policy. The only Non-Secure consumer of these gateways is the AP
 * MBIST repair path, which touches exactly OTP_M55SUB_MEMCHECK in OTP1. Deny
 * every other map/item so the TrustZone boundary exposes one repair item
 * instead of the whole OTP bank; there is deliberately no "allow any" debug
 * escape here. */
static bk_err_t otp_nsc_allow(uint8_t map_id, uint32_t item)
{
	if ((map_id != OTP_MAP_APB) || (item != (uint32_t)OTP_M55SUB_MEMCHECK)) {
		return BK_ERR_OTP_INDEX_WRONG;
	}
	return BK_OK;
}

__tz_c_veneer bk_err_t bk_otp_read_nsc(uint8_t map_id, uint32_t item, uint8_t *buf, uint32_t size)
{
	bk_err_t rc = otp_nsc_allow(map_id, item);

	if (rc != BK_OK) {
		return rc;
	}
	/* The secure world writes up to size bytes into the NS buffer. */
	rc = otp_ns_buf_check(buf, size, CMSE_MPU_READWRITE);
	if (rc != BK_OK) {
		return rc;
	}
	return otp_read(map_id, item, buf, size);
}

__tz_c_veneer bk_err_t bk_otp_update_nsc(uint8_t map_id, uint32_t item, const uint8_t *buf, uint32_t size)
{
	bk_err_t rc = otp_nsc_allow(map_id, item);

	if (rc != BK_OK) {
		return rc;
	}
	/* The secure world reads size bytes from the NS buffer. */
	rc = otp_ns_buf_check(buf, size, CMSE_MPU_READ);
	if (rc != BK_OK) {
		return rc;
	}
	return otp_update(map_id, item, buf, size);
}

__tz_c_veneer bk_err_t bk_otp_read_permission_nsc(uint8_t map_id, uint32_t item, uint32_t *permission)
{
	bk_err_t rc = otp_nsc_allow(map_id, item);

	if (rc != BK_OK) {
		return rc;
	}
	rc = otp_ns_buf_check(permission, sizeof(*permission), CMSE_MPU_READWRITE);
	if (rc != BK_OK) {
		return rc;
	}
	*permission = (uint32_t)otp_read_permission(map_id, item);
	return BK_OK;
}

__tz_c_veneer bk_err_t bk_otp_read_word_permission_nsc(uint8_t map_id, uint32_t item,
						       uint32_t word_index, uint32_t *permission)
{
	otp_privilege_t priv;
	bk_err_t rc = otp_nsc_allow(map_id, item);

	if (rc != BK_OK) {
		return rc;
	}
	rc = otp_ns_buf_check(permission, sizeof(*permission), CMSE_MPU_READWRITE);
	if (rc != BK_OK) {
		return rc;
	}
	rc = otp_read_word_permission(map_id, item, word_index, &priv);
	if (rc != BK_OK) {
		/* Propagate the real failure so the NS caller does not mistake a busy
		 * timeout or a bad index for a locked (OTP_NO_ACCESS) item. */
		return rc;
	}
	*permission = (uint32_t)priv;
	return BK_OK;
}

__tz_c_veneer bk_err_t bk_otp_write_permission_nsc(uint8_t map_id, uint32_t item, uint32_t permission)
{
	bk_err_t rc = otp_nsc_allow(map_id, item);

	if (rc != BK_OK) {
		return rc;
	}
	return otp_write_permission(map_id, item, (otp_privilege_t)permission);
}

__tz_c_veneer bk_err_t bk_otp_write_mask_nsc(uint8_t map_id, uint32_t item, uint32_t permission)
{
	bk_err_t rc = otp_nsc_allow(map_id, item);

	if (rc != BK_OK) {
		return rc;
	}
	return otp_write_mask(map_id, item, (otp_privilege_t)permission);
}

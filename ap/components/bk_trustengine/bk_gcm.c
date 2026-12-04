// Copyright 2026 Beken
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

#include <string.h>

#include <soc/soc.h>
#include <os/os.h>

#include <driver/bk_gcm.h>
#include "dubhe_driver.h"
#include "dubhe_sca.h"
#include "dubhe_gcm.h"
#include "dubhe_otp.h"
#include "dubhe_trng.h"

#define BK_GCM_TAG_MIN_LEN   (4)
#define BK_GCM_TAG_MAX_LEN   (16)
#define BK_GCM_SHARE_LEN     (16)
#define BK_GCM_PACKET_OVERHEAD (BK_GCM_IV_LEN + BK_GCM_TAG_LEN)

/* Hardware key ladder only needs the key shares, the real key stays in OTP. */
static const uint8_t s_root_key_share[BK_GCM_SHARE_LEN] = {0};

static beken_mutex_t s_gcm_mutex = NULL;

int bk_gcm_init(void)
{
	int ret;
	uint32_t int_level;

	if (s_gcm_mutex == NULL) {
		int_level = rtos_enter_critical();
		if (s_gcm_mutex == NULL) {
			if (rtos_init_mutex(&s_gcm_mutex) != BK_OK) {
				s_gcm_mutex = NULL;
				rtos_exit_critical(int_level);
				return BK_GCM_ERR_NOT_INIT;
			}
		}
		rtos_exit_critical(int_level);
	}

	/*
	 * dubhe_driver_init() is idempotent: when the ENCP power domain is
	 * already on it only reads the power state and returns. When it was
	 * powered off (deep sleep wakeup, or power_clk_rf_init()), it re-runs
	 * the full initialization, including the SCA/OTP clocks.
	 */
	ret = dubhe_driver_init((unsigned long)SOC_SHANHAI_BASE);
	if (ret != 0) {
		return BK_GCM_ERR_NOT_INIT;
	}

	return BK_GCM_OK;
}

int bk_gcm_root_key_ready(void)
{
	arm_ce_otp_lock_t lock;
	int ret;

	if (bk_gcm_init() != BK_GCM_OK) {
		return 0;
	}

	ret = arm_ce_otp_get_lock(&lock);
	if (ret != 0) {
		return 0;
	}

	return (lock.locks.device_root_key != 0) ? 1 : 0;
}

/* Caller must hold s_gcm_mutex. */
static int bk_gcm_crypt_locked(int encrypt, int root_key,
                               const uint8_t *key, uint32_t key_len,
                               const uint8_t *iv, uint32_t iv_len,
                               const uint8_t *aad, uint32_t aad_len,
                               const uint8_t *in, uint32_t in_len,
                               uint8_t *out,
                               uint8_t *tag, uint32_t tag_len)
{
	arm_ce_gcm_ctx_t ctx;
	uint8_t calc_tag[BK_GCM_TAG_MAX_LEN] = {0};
	uint8_t diff = 0;
	uint32_t i;
	int ret;

	if ((iv == NULL) || (iv_len == 0) ||
	    (tag == NULL) ||
	    ((in_len > 0) && ((in == NULL) || (out == NULL))) ||
	    ((aad_len > 0) && (aad == NULL))) {
		return BK_GCM_ERR_PARAM;
	}

	if (!root_key &&
	    ((key == NULL) ||
	     ((key_len != BK_GCM_KEY_LEN_128) &&
	      (key_len != BK_GCM_KEY_LEN_192) &&
	      (key_len != BK_GCM_KEY_LEN_256)))) {
		return BK_GCM_ERR_PARAM;
	}

	ret = arm_ce_gcm_init(&ctx, ARM_CE_AES_GCM);
	if (ret != 0) {
		return BK_GCM_ERR_ENGINE;
	}

	if (root_key) {
		/* Only AES-128 is supported for the OTP device root key. */
		ret = arm_ce_gcm_set_derived_key(&ctx,
						 ARM_CE_SCA_DEVICE_ROOT_KEY,
						 s_root_key_share,
						 s_root_key_share,
						 s_root_key_share,
						 BK_GCM_KEY_LEN_128 * 8);
	} else {
		ret = arm_ce_gcm_set_key(&ctx, key, key_len * 8);
	}

	if (ret == 0) {
		ret = arm_ce_gcm_start(&ctx,
				       encrypt ? DBH_GCM_ENCRYPT : DBH_GCM_DECRYPT,
				       iv, (uint64_t)iv_len);
	}

	if ((ret == 0) && (aad_len > 0)) {
		ret = arm_ce_gcm_update_aad(&ctx, aad_len, aad);
	}

	/*
	 * arm_ce_gcm_update() must be called even when in_len is 0: in this
	 * driver version arm_ce_gcm_finish() does not flush the pending AAD,
	 * update(0) does it.
	 */
	if (ret == 0) {
		ret = arm_ce_gcm_update(&ctx, in_len, in, out);
	}

	if (ret == 0) {
		ret = arm_ce_gcm_finish(&ctx, calc_tag, tag_len);
	}

	(void)arm_ce_gcm_free(&ctx);

	if (ret != 0) {
		if ((in_len > 0) && (out != NULL)) {
			memset(out, 0, in_len);
		}
		return BK_GCM_ERR_ENGINE;
	}

	if (encrypt) {
		memcpy(tag, calc_tag, tag_len);
	} else {
		for (i = 0; i < tag_len; i++) {
			diff |= (uint8_t)(calc_tag[i] ^ tag[i]);
		}
		if (diff != 0) {
			if ((in_len > 0) && (out != NULL)) {
				memset(out, 0, in_len);
			}
			return BK_GCM_ERR_AUTH;
		}
	}

	return BK_GCM_OK;
}

static int bk_gcm_crypt(int encrypt, int root_key,
                        const uint8_t *key, uint32_t key_len,
                        const uint8_t *iv, uint32_t iv_len,
                        const uint8_t *aad, uint32_t aad_len,
                        const uint8_t *in, uint32_t in_len,
                        uint8_t *out,
                        uint8_t *tag, uint32_t tag_len)
{
	int ret;

	if (bk_gcm_init() != BK_GCM_OK) {
		return BK_GCM_ERR_NOT_INIT;
	}

	if (root_key && (bk_gcm_root_key_ready() != 1)) {
		return BK_GCM_ERR_ROOT_KEY;
	}

	rtos_lock_mutex(&s_gcm_mutex);
	ret = bk_gcm_crypt_locked(encrypt, root_key, key, key_len,
				  iv, iv_len, aad, aad_len, in, in_len,
				  out, tag, tag_len);
	rtos_unlock_mutex(&s_gcm_mutex);

	return ret;
}

static int bk_gcm_packet_encrypt(int root_key,
                                 const uint8_t *key, uint32_t key_len,
                                 const uint8_t *aad, uint32_t aad_len,
                                 const uint8_t *in, uint32_t in_len,
                                 uint8_t *out, uint32_t out_size,
                                 uint32_t *out_len)
{
	uint8_t iv[BK_GCM_IV_LEN];
	uint8_t *cipher;
	uint8_t *tag;
	uint32_t packet_len;
	int ret;

	if ((out == NULL) || (out_len == NULL)) {
		return BK_GCM_ERR_PARAM;
	}

	if (in_len > (0xFFFFFFFFu - BK_GCM_PACKET_OVERHEAD)) {
		return BK_GCM_ERR_PARAM;
	}

	packet_len = in_len + BK_GCM_PACKET_OVERHEAD;
	if (out_size < packet_len) {
		return BK_GCM_ERR_PARAM;
	}

	cipher = out + BK_GCM_IV_LEN;
	tag = cipher + in_len;

	if (bk_gcm_init() != BK_GCM_OK) {
		return BK_GCM_ERR_NOT_INIT;
	}

	if (root_key && (bk_gcm_root_key_ready() != 1)) {
		return BK_GCM_ERR_ROOT_KEY;
	}

	/*
	 * Generate the IV and run the engine under the same lock: bk_rand()
	 * starts and stops the TRNG and is not thread safe, so two concurrent
	 * encryptions could otherwise end up with the same IV.
	 */
	rtos_lock_mutex(&s_gcm_mutex);
	ret = bk_gcm_gen_nonce(iv, sizeof(iv));
	if (ret == BK_GCM_OK) {
		ret = bk_gcm_crypt_locked(1, root_key, key, key_len,
					  iv, sizeof(iv), aad, aad_len,
					  in, in_len, cipher, tag,
					  BK_GCM_TAG_LEN);
	}
	rtos_unlock_mutex(&s_gcm_mutex);

	if (ret != BK_GCM_OK) {
		memset(out, 0, packet_len);
		return ret;
	}

	memcpy(out, iv, BK_GCM_IV_LEN);
	*out_len = packet_len;
	return BK_GCM_OK;
}

static int bk_gcm_packet_decrypt(int root_key,
                                 const uint8_t *key, uint32_t key_len,
                                 const uint8_t *aad, uint32_t aad_len,
                                 const uint8_t *in, uint32_t in_len,
                                 uint8_t *out, uint32_t out_size,
                                 uint32_t *out_len)
{
	const uint8_t *iv;
	const uint8_t *cipher;
	const uint8_t *tag;
	uint32_t cipher_len;
	int ret;

	if ((in == NULL) || (out_len == NULL)) {
		return BK_GCM_ERR_PARAM;
	}

	if (in_len < BK_GCM_PACKET_OVERHEAD) {
		return BK_GCM_ERR_PARAM;
	}

	cipher_len = in_len - BK_GCM_PACKET_OVERHEAD;
	if ((cipher_len > 0) && (out == NULL)) {
		return BK_GCM_ERR_PARAM;
	}

	if (out_size < cipher_len) {
		return BK_GCM_ERR_PARAM;
	}

	iv = in;
	cipher = in + BK_GCM_IV_LEN;
	tag = cipher + cipher_len;

	ret = bk_gcm_crypt(0, root_key, key, key_len, iv, BK_GCM_IV_LEN,
			   aad, aad_len, cipher, cipher_len, out,
			   (uint8_t *)tag, BK_GCM_TAG_LEN);
	if (ret != BK_GCM_OK) {
		if ((cipher_len > 0) && (out != NULL)) {
			memset(out, 0, cipher_len);
		}
		return ret;
	}

	*out_len = cipher_len;
	return BK_GCM_OK;
}

int bk_gcm_encrypt(const uint8_t *key, uint32_t key_len,
                   const uint8_t *aad, uint32_t aad_len,
                   const uint8_t *in, uint32_t in_len,
                   uint8_t *out, uint32_t out_size,
                   uint32_t *out_len)
{
	return bk_gcm_packet_encrypt(0, key, key_len, aad, aad_len,
				     in, in_len, out, out_size, out_len);
}

int bk_gcm_decrypt(const uint8_t *key, uint32_t key_len,
                   const uint8_t *aad, uint32_t aad_len,
                   const uint8_t *in, uint32_t in_len,
                   uint8_t *out, uint32_t out_size,
                   uint32_t *out_len)
{
	return bk_gcm_packet_decrypt(0, key, key_len, aad, aad_len,
				     in, in_len, out, out_size, out_len);
}

int bk_gcm_encrypt_root_key(const uint8_t *aad, uint32_t aad_len,
                            const uint8_t *in, uint32_t in_len,
                            uint8_t *out, uint32_t out_size,
                            uint32_t *out_len)
{
	return bk_gcm_packet_encrypt(1, NULL, 0, aad, aad_len,
				     in, in_len, out, out_size, out_len);
}

int bk_gcm_decrypt_root_key(const uint8_t *aad, uint32_t aad_len,
                            const uint8_t *in, uint32_t in_len,
                            uint8_t *out, uint32_t out_size,
                            uint32_t *out_len)
{
	return bk_gcm_packet_decrypt(1, NULL, 0, aad, aad_len,
				     in, in_len, out, out_size, out_len);
}

int bk_gcm_gen_nonce(uint8_t *nonce, uint32_t len)
{
	if ((nonce == NULL) || (len == 0)) {
		return BK_GCM_ERR_PARAM;
	}

	if (bk_gcm_init() != BK_GCM_OK) {
		return BK_GCM_ERR_NOT_INIT;
	}

	/* arm_ce_seed_read() takes the TrustEngine TRNG mutex internally. */
	if (arm_ce_seed_read(nonce, len) != 0) {
		return BK_GCM_ERR_ENGINE;
	}

	return BK_GCM_OK;
}

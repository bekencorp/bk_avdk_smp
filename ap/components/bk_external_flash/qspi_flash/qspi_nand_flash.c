// Copyright 2024-2025 Beken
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

#include <soc/soc.h>
#include <driver/qspi.h>
#include <driver/qspi_flash.h>
#include <driver/int.h>
#include <os/mem.h>
#include "qspi_flash_log.h"
#include "qspi_nand_flash.h"
#include <driver/qspi_nand_dev.h>
#include <driver/aon_rtc.h>
#include "bk_misc.h"

#if CONFIG_QSPI_NAND_FLASH

#define QSPI_POLL_FAST_US          50
#define QSPI_POLL_FAST_PHASE_US    1000

/* CONFIG_QSPI_LINE_MODE is the single source of truth for the flash wire mode.
 * bk_qspi_flash_write/read dispatch through these aliases; NAND has no dual
 * mode, so anything other than 4-wire falls back to single-wire.
 * For QSPI NAND flash, CONFIG_QSPI_LINE_MODE must be at least 2 (not 1-wire). */
#if (CONFIG_QSPI_LINE_MODE == 4)
#define bk_qspi_flash_line_read     bk_qspi_flash_quad_read
#define bk_qspi_flash_line_program  bk_qspi_flash_quad_page_program
#else
#define bk_qspi_flash_line_read     bk_qspi_flash_single_read
#define bk_qspi_flash_line_program  bk_qspi_flash_single_page_program
#endif

static bk_err_t nand_wait_ready_internal(qspi_id_t id);
static bk_err_t nand_read_id_internal(qspi_id_t id, uint8_t *buf, uint32_t len);

static inline bk_err_t nand_check_id(qspi_id_t id)
{
	return (id < QSPI_ID_MAX) ? BK_OK : BK_ERR_PARAM;
}

/* Parameters used until Read ID selects a descriptor, and for boards that
 * register none: the command set the driver used before probing existed. The
 * fallback capacity comes from Kconfig (CONFIG_QSPI_NAND_FLASH_SIZE). */
static const qspi_nand_dev_t s_nand_dev_default = {
	.name = "generic",
	.id = {0},
	.id_len = 0,
	.geometry = {
		.total_size = NAND_FALLBACK_TOTAL_SIZE,
		.page_size = 2048U,
		.spare_size = 64U,
		.pages_per_block = 64U,
	},
	.cmd = {
		.reset = 0xFF,
		.write_enable = 0x06,
		.get_feature = 0x0F,
		.set_feature = 0x1F,
		.block_erase = 0xD8,
		.program_load = 0x02,
		.program_load_random = 0x84,
		.program_execute = 0x10,
		.page_read = 0x13,
		.read_cache = 0x03,
		.read_cache_x2 = 0x3B,
		.read_cache_x4 = 0x6B,
		.read_cache_quad = 0xEB,
		.program_load_x4 = 0x32,
		.program_load_random_x4 = 0x34,
		.feature_addr_len = 1,
		.column_addr_len = 2,
		.row_addr_len = 3,
		.feature_data_len = 1,
		.read_cache_dummy_cycles = 8,
		.read_cache_dummy_mode = 3,
	},
	.reg = {
		.block_lock = 0xA0,
		.configuration = 0xB0,
		.status = 0xC0,
		.block_unlock_value = 0x00,
	},
	.bit = {
		.oip = BIT(0),
		.wel = BIT(1),
		.erase_fail = BIT(2),
		.program_fail = BIT(3),
		.ecc_enable = BIT(4),
		.quad_enable = BIT(0),
		.wp_enable = BIT(1),
		.ecc_status_mask = BIT(4) | BIT(5),
		.ecc_status_shift = 4,
		.ecc_no_error = 0x0,
		.ecc_corrected = 0x1,
		.ecc_uncorrectable = 0x2,
	},
	.uid = { .method = QSPI_NAND_UID_NONE },
};

static const qspi_nand_dev_t *s_active_dev[QSPI_ID_MAX];

const qspi_nand_dev_t *bk_qspi_nand_dev(qspi_id_t id)
{
	if (id >= QSPI_ID_MAX || !s_active_dev[id]) {
		return &s_nand_dev_default;
	}
	return s_active_dev[id];
}

uint32_t bk_qspi_flash_nand_total_size(qspi_id_t id)
{
	return bk_qspi_nand_dev(id)->geometry.total_size;
}

/* Read JEDEC ID (9Fh) and select the first registered descriptor whose id
 * matches. Page/block geometry is fixed at build time, so a matched part whose
 * geometry differs is refused rather than silently addressed wrong. */
static bk_err_t nand_probe(qspi_id_t id)
{
	uint8_t id_buf[QSPI_NAND_ID_MAX_LEN];

	s_active_dev[id] = NULL;

	for (qspi_nand_device_entry_t *e = &__qspi_nand_device_array_start;
	     e < &__qspi_nand_device_array_end; e++) {
		const qspi_nand_dev_t *dev = e->dev;
		const qspi_nand_geometry_t *g;

		if (!dev || !dev->id_len || dev->id_len > QSPI_NAND_ID_MAX_LEN) {
			continue;
		}

		os_memset(id_buf, 0, sizeof(id_buf));
		if (nand_read_id_internal(id, id_buf, dev->id_len) != BK_OK) {
			continue;
		}
		if (os_memcmp(id_buf, dev->id, dev->id_len) != 0) {
			continue;
		}

		g = &dev->geometry;
		if ((g->page_size != NAND_PAGE_SIZE_BYTES) ||
		    (g->spare_size != NAND_SPARE_SIZE_BYTES) ||
		    (g->pages_per_block != NAND_BLOCK_PAGE_COUNT)) {
			QSPI_LOGE("nand %s geometry unsupported: page=%u spare=%u ppb=%u\r\n",
			          dev->name, g->page_size, g->spare_size, g->pages_per_block);
			return BK_ERR_NOT_SUPPORT;
		}

		s_active_dev[id] = dev;
		QSPI_LOGI("nand %s detected, %uMB\r\n", dev->name,
		          g->total_size / (1024U * 1024U));
		return BK_OK;
	}

	QSPI_LOGW("nand not identified, using default cfg, %uMB\r\n",
	          bk_qspi_nand_dev(id)->geometry.total_size / (1024U * 1024U));
	return BK_ERR_NOT_FOUND;
}

static inline void qspi_poll_backoff(uint64_t start_us)
{
	if (bk_aon_rtc_get_us() - start_us < QSPI_POLL_FAST_PHASE_US) {
		bk_delay_us(QSPI_POLL_FAST_US);
	} else {
		rtos_delay_milliseconds(1);
	}
}

static void bk_qspi_flash_wait_wip_done(qspi_id_t id)
{
	bk_err_t ret = nand_wait_ready_internal(id);
	if (ret != BK_OK) {
		QSPI_LOGW("%s: wait ready timeout(%d)\n", __func__, ret);
	}
}

static bk_err_t nand_feature_get_internal(qspi_id_t id, uint8_t addr, uint8_t *value);
static bk_err_t nand_reset_internal(qspi_id_t id);

static bk_err_t nand_reset_internal(qspi_id_t id)
{
	qspi_cmd_t cmd = {0};

	cmd.device = QSPI_FLASH;
	cmd.data_wire_mode = QSPI_1WIRE;
	cmd.work_mode = INDIRECT_MODE;
	cmd.op = QSPI_WRITE;
	cmd.cmd = NAND_CMD_RESET;

	BK_RETURN_ON_ERR(bk_qspi_command(id, &cmd));
	/* Spec tRST: wait until device ready after Reset (FFh) */
	rtos_delay_milliseconds(1);
	return BK_OK;
}

bk_err_t bk_qspi_flash_init(qspi_id_t id)
{
	BK_RETURN_ON_ERR(nand_check_id(id));

	/* QSPI max configurable SCK is 80MHz */
	BK_LOG_ON_ERR(bk_qspi_init_by_freq(id, QSPI_FLASH_MAX_SCK_HZ));

	BK_LOG_ON_ERR(nand_reset_internal(id));

	if (nand_probe(id) != BK_OK) {
#if CONFIG_QSPI_NAND_ALLOW_UNKNOWN
		QSPI_LOGW("nand unidentified, continue with default cfg\r\n");
#else
		QSPI_LOGE("nand unidentified, init aborted (ALLOW_UNKNOWN=n)\r\n");
		return BK_ERR_NOT_FOUND;
#endif
	}

	bk_qspi_flash_set_protect_none(id);

	/* Quad line mode has no single-wire fallback: every NAND access uses
	 * 6Bh/32h, so a failed QE would silently corrupt the volume. */
#if (CONFIG_QSPI_LINE_MODE == 4)
	bk_err_t quad_ret = bk_qspi_flash_quad_enable(id);
	if (quad_ret != BK_OK) {
		QSPI_LOGE("quad enable failed (%d), line mode 4 requires QE\r\n", quad_ret);
		return quad_ret;
	}
#else
	bk_qspi_flash_quad_enable(id);
#endif

	return BK_OK;
}

bk_err_t bk_qspi_flash_deinit(qspi_id_t id)
{
	BK_RETURN_ON_ERR(nand_check_id(id));

	BK_LOG_ON_ERR(bk_qspi_deinit(id));
	s_active_dev[id] = NULL;
	return BK_OK;
}

static bk_err_t nand_feature_get_internal(qspi_id_t id, uint8_t addr, uint8_t *value)
{
	qspi_cmd_t cmd = {0};
	uint32_t temp_val = 0;

	if (id >= QSPI_ID_MAX) {
		return BK_ERR_PARAM;
	}
	BK_RETURN_ON_NULL(value);

	cmd.device = QSPI_FLASH;
	cmd.data_wire_mode = QSPI_1WIRE;
	cmd.work_mode = INDIRECT_MODE;
	cmd.op = QSPI_READ;
	cmd.cmd = NAND_CMD_GET_FEATURE;
	cmd.data_len = NAND_FEATURE_DATA_LEN;
	cmd.addr = addr;
	cmd.addr_len = NAND_ADDR_LEN_FEATURE;
	cmd.addr_wire_mode = QSPI_1WIRE;

	BK_RETURN_ON_ERR(bk_qspi_command(id, &cmd));
	BK_RETURN_ON_ERR(bk_qspi_read(id, &temp_val, NAND_FEATURE_DATA_LEN));
	*value = (uint8_t)temp_val;
	return BK_OK;
}

static bk_err_t nand_wait_ready_with_status_ms(qspi_id_t id, uint32_t timeout_ms, uint8_t *out_status)
{
	uint8_t status = 0;
	uint64_t start = bk_aon_rtc_get_us();
	const uint64_t timeout_us = (uint64_t)timeout_ms * 1000;

	while (bk_aon_rtc_get_us() - start <= timeout_us) {
		BK_RETURN_ON_ERR(nand_feature_get_internal(id, NAND_FEATURE_ADDR_STATUS, &status));
		if (!(status & NAND_STATUS_OIP)) {
			if (out_status) {
				*out_status = status;
			}
			return BK_OK;
		}
		qspi_poll_backoff(start);
	}

	if (out_status) {
		*out_status = status;
	}
	return BK_ERR_TIMEOUT;
}

static bk_err_t nand_wait_ready_with_status(qspi_id_t id, uint8_t *out_status)
{
	return nand_wait_ready_with_status_ms(id, NAND_DEFAULT_TIMEOUT_MS, out_status);
}

static bk_err_t nand_wait_ready_internal(qspi_id_t id)
{
	return nand_wait_ready_with_status(id, NULL);
}

/* Cumulative on-die ECC outcomes since boot. A rising corrected count is the
 * earliest usable wear indicator: the part still returns good data, so nothing
 * upstream fails, yet the margin is already being consumed. Exposed via
 * bk_qspi_flash_nand_get_ecc_stat() for aging/burn-in reports. */
static uint32_t s_nand_ecc_corrected;
static uint32_t s_nand_ecc_uncorrectable;

/* Decode the C0h ECC status field captured after a page-read completes. */
static bk_err_t nand_ecc_status_check(uint8_t status)
{
	uint8_t eccs = (status & NAND_STATUS_ECC_MASK) >> NAND_STATUS_ECC_POS;

	if (eccs == NAND_ECC_UNCORRECTABLE) {
		s_nand_ecc_uncorrectable++;
		return BK_ERR_QSPI_NAND_ECC_FAIL;
	}
	if (eccs == NAND_ECC_CORRECTED) {
		s_nand_ecc_corrected++;
	}
	return BK_OK;
}

void bk_qspi_flash_nand_get_ecc_stat(uint32_t *corrected, uint32_t *uncorrectable)
{
	if (corrected) {
		*corrected = s_nand_ecc_corrected;
	}
	if (uncorrectable) {
		*uncorrectable = s_nand_ecc_uncorrectable;
	}
}

void bk_qspi_flash_nand_reset_ecc_stat(void)
{
	s_nand_ecc_corrected = 0;
	s_nand_ecc_uncorrectable = 0;
}

static bk_err_t nand_write_enable_internal(qspi_id_t id)
{
	qspi_cmd_t cmd = {0};
	uint8_t status = 0;

	cmd.device = QSPI_FLASH;
	cmd.data_wire_mode = QSPI_1WIRE;
	cmd.work_mode = INDIRECT_MODE;
	cmd.op = QSPI_WRITE;
	cmd.cmd = NAND_CMD_WRITE_ENABLE;

	BK_RETURN_ON_ERR(bk_qspi_command(id, &cmd));
	BK_RETURN_ON_ERR(nand_feature_get_internal(id, NAND_FEATURE_ADDR_STATUS, &status));
	return (status & NAND_STATUS_WEL) ? BK_OK : BK_ERR_STATE;
}

static bk_err_t nand_write_enable_bare(qspi_id_t id)
{
	qspi_cmd_t cmd = {0};
	cmd.device = QSPI_FLASH;
	cmd.data_wire_mode = QSPI_1WIRE;
	cmd.work_mode = INDIRECT_MODE;
	cmd.op = QSPI_WRITE;
	cmd.cmd = NAND_CMD_WRITE_ENABLE;
	return bk_qspi_command(id, &cmd);
}

static bk_err_t nand_feature_set_internal(qspi_id_t id, uint8_t addr, uint8_t value)
{
	BK_RETURN_ON_ERR(nand_write_enable_internal(id));

	qspi_cmd_t cmd = {0};

	cmd.device = QSPI_FLASH;
	cmd.data_wire_mode = QSPI_1WIRE;
	cmd.work_mode = INDIRECT_MODE;
	cmd.op = QSPI_WRITE;
	/* SET FEATURE 1Fh: opcode + 1-byte feature address + 1-byte value.
	 * The value byte is clocked out through the FIFO data phase. */
	cmd.cmd = NAND_CMD_SET_FEATURE;
	cmd.addr = addr;
	cmd.addr_len = NAND_ADDR_LEN_FEATURE;
	cmd.addr_wire_mode = QSPI_1WIRE;
	cmd.data_len = NAND_FEATURE_DATA_LEN;

	uint32_t wdata = value;
	BK_RETURN_ON_ERR(bk_qspi_write(id, &wdata, NAND_FEATURE_DATA_LEN));
	BK_RETURN_ON_ERR(bk_qspi_command(id, &cmd));
	return nand_wait_ready_internal(id);
}


static bk_err_t nand_block_erase_internal(qspi_id_t id, uint32_t block)
{
	qspi_cmd_t cmd = {0};
	uint32_t total_blocks = bk_qspi_flash_nand_total_size(id) / NAND_BLOCK_SIZE_BYTES;

	if (block >= total_blocks) {
		QSPI_LOGE("Invalid block number: %u (max: %u)\r\n", block, total_blocks - 1);
		return BK_ERR_PARAM;
	}

	BK_RETURN_ON_ERR(nand_write_enable_internal(id));

	cmd.device = QSPI_FLASH;
	cmd.data_wire_mode = QSPI_1WIRE;
	cmd.work_mode = INDIRECT_MODE;
	cmd.op = QSPI_WRITE;
	cmd.cmd = NAND_CMD_BLOCK_ERASE;
	cmd.addr = block * NAND_BLOCK_PAGE_COUNT;
	cmd.addr_len = NAND_ADDR_LEN_ROW;
	cmd.addr_wire_mode = QSPI_1WIRE;

	BK_RETURN_ON_ERR(bk_qspi_command(id, &cmd));
	/* tBERS pre-delay: stop polling every 50us during the erase. */
	bk_delay_us(NAND_BLOCK_ERASE_T_BERS_US);

	uint8_t status = 0;
	BK_RETURN_ON_ERR(nand_wait_ready_with_status_ms(id, NAND_ERASE_TIMEOUT_MS, &status));
	if (status & NAND_STATUS_E_FAIL) {
		QSPI_LOGE("block %u erase E-FAIL (status=0x%02x)\r\n", block, status);
		return BK_ERR_QSPI_NAND_ERASE_FAIL;
	}
	return BK_OK;
}

/* 13H: load flash page into on-die data buffer (D8H erase does not clear buffer). */
static bk_err_t nand_page_data_read_to_buffer(qspi_id_t id, uint32_t page)
{
	qspi_cmd_t cmd = {0};

	cmd.device = QSPI_FLASH;
	cmd.data_wire_mode = QSPI_1WIRE;
	cmd.work_mode = INDIRECT_MODE;
	cmd.op = QSPI_WRITE;
	cmd.cmd = NAND_CMD_PAGE_READ;
	cmd.addr = page;
	cmd.addr_len = NAND_ADDR_LEN_ROW;
	cmd.addr_wire_mode = QSPI_1WIRE;

	BK_RETURN_ON_ERR(bk_qspi_command(id, &cmd));
	/* The 13h load used for read-modify-write / OOB must wait tR as well. */
	bk_delay_us(NAND_PAGE_READ_T_R_US);
	return nand_wait_ready_internal(id);
}

/*
 * Spec 3.4: first 02H/32H load resets unused buffer bytes to FFh — full-page
 * program from column 0 does not need 13H after erase.
 * Partial-page update (column > 0) must 13H first to load existing flash data (RMW).
 */
static bk_err_t nand_page_program_prepare_buffer(qspi_id_t id, uint32_t page, uint32_t column)
{
	if (column > 0) {
		return nand_page_data_read_to_buffer(id, page);
	}
	return BK_OK;
}

static bk_err_t nand_program_load_internal(qspi_id_t id, uint32_t column, const uint8_t *buf, uint32_t len)
{
	bool first = true;
	uint32_t temp_buf[QSPI_FIFO_LEN_MAX / 4];

	while (len) {
		uint32_t chunk = len > QSPI_FIFO_LEN_MAX ? QSPI_FIFO_LEN_MAX : len;
		qspi_cmd_t cmd = {0};

		/* One 06h per page: WEL is only cleared by 10h PROGRAM EXECUTE, so the
		 * 84h loads that follow share the same write enable. */
		const void *src = buf;
		if ((((uintptr_t)buf) & 3U) || (chunk & 3U)) {
			/* The FIFO is accessed 32 bits at a time, so only an unaligned
			 * source needs the bounce buffer. */
			os_memcpy(temp_buf, buf, chunk);
			src = temp_buf;
		}

		cmd.device = QSPI_FLASH;
		cmd.data_wire_mode = QSPI_1WIRE;
		cmd.work_mode = INDIRECT_MODE;
		cmd.op = QSPI_WRITE;
		cmd.cmd = first ? NAND_CMD_PROGRAM_LOAD : NAND_CMD_PROGRAM_LOAD_RANDOM;
		cmd.addr = column;
		cmd.addr_len = NAND_ADDR_LEN_COLUMN;
		cmd.addr_wire_mode = QSPI_1WIRE;
		cmd.dummy_cycle = 0;
		cmd.data_len = chunk;

		BK_RETURN_ON_ERR(bk_qspi_write(id, src, chunk));
		BK_RETURN_ON_ERR(bk_qspi_command(id, &cmd));

		buf += chunk;
		column += chunk;
		len -= chunk;
		first = false;
	}

	return BK_OK;
}

static bk_err_t nand_page_program_internal(qspi_id_t id, uint32_t page, uint32_t column, const uint8_t *buf, uint32_t len)
{
	BK_RETURN_ON_NULL(buf);

	if (len == 0) {
		QSPI_LOGE("nand_page_program_internal: len=0\r\n");
		return BK_ERR_PARAM;
	}
	if (column >= NAND_PAGE_SIZE_BYTES) {
		QSPI_LOGE("nand_page_program_internal: column(%u) >= page_size(%u)\r\n", column, NAND_PAGE_SIZE_BYTES);
		return BK_ERR_PARAM;
	}
	if ((column + len) > NAND_PAGE_SIZE_BYTES) {
		QSPI_LOGE("nand_page_program_internal: column(%u) + len(%u) = %u > page_size(%u)\r\n",
		          column, len, column + len, NAND_PAGE_SIZE_BYTES);
		return BK_ERR_PARAM;
	}

	BK_RETURN_ON_ERR(nand_page_program_prepare_buffer(id, page, column));
	BK_RETURN_ON_ERR(nand_write_enable_internal(id));
	BK_RETURN_ON_ERR(nand_program_load_internal(id, column, buf, len));

	qspi_cmd_t cmd = {0};
	cmd.device = QSPI_FLASH;
	cmd.data_wire_mode = QSPI_1WIRE;
	cmd.work_mode = INDIRECT_MODE;
	cmd.op = QSPI_WRITE;
	cmd.cmd = NAND_CMD_PROGRAM_EXECUTE;
	cmd.addr = page;
	cmd.addr_len = NAND_ADDR_LEN_ROW;
	cmd.addr_wire_mode = QSPI_1WIRE;
	BK_RETURN_ON_ERR(bk_qspi_command(id, &cmd));
	/* tPROG pre-delay: cut the status polls down to one or two. */
	bk_delay_us(NAND_PAGE_PROGRAM_T_PROG_US);

	uint8_t status = 0;
	BK_RETURN_ON_ERR(nand_wait_ready_with_status(id, &status));
	if (status & NAND_STATUS_P_FAIL) {
		QSPI_LOGE("page %u program P-FAIL (status=0x%02x)\r\n", page, status);
		return BK_ERR_QSPI_NAND_PROG_FAIL;
	}

	return BK_OK;
}

static bk_err_t nand_page_read_internal(qspi_id_t id, uint32_t page, uint32_t column, uint8_t *buf, uint32_t len)
{
	BK_RETURN_ON_NULL(buf);
	if (!len || (column + len) > NAND_PAGE_PLUS_SPARE_BYTES) {
		return BK_ERR_PARAM;
	}

	qspi_cmd_t cmd = {0};

	cmd.device = QSPI_FLASH;
	cmd.data_wire_mode = QSPI_1WIRE;
	cmd.work_mode = INDIRECT_MODE;
	cmd.op = QSPI_WRITE;
	cmd.cmd = NAND_CMD_PAGE_READ;
	cmd.addr = page;
	cmd.addr_len = NAND_ADDR_LEN_ROW;
	cmd.addr_wire_mode = QSPI_1WIRE;

	BK_RETURN_ON_ERR(bk_qspi_command(id, &cmd));
	/* tR pre-delay: cover most of the array-to-cache time so the first
	 * status poll is not a guaranteed failure. */
	bk_delay_us(NAND_PAGE_READ_T_R_US);
	uint8_t rd_status = 0;
	BK_RETURN_ON_ERR(nand_wait_ready_with_status(id, &rd_status));
	BK_RETURN_ON_ERR(nand_ecc_status_check(rd_status));

	uint32_t current_column = column;
	uint32_t remaining = len;

	while (remaining) {
		uint32_t chunk = remaining > QSPI_FIFO_LEN_MAX ? QSPI_FIFO_LEN_MAX : remaining;

		cmd.device = QSPI_FLASH;
		cmd.data_wire_mode = QSPI_1WIRE;
		cmd.work_mode = INDIRECT_MODE;
		cmd.op = QSPI_READ;
		cmd.cmd = NAND_CMD_READ_FROM_CACHE;
		cmd.addr = current_column;
		cmd.addr_len = NAND_ADDR_LEN_COLUMN;
		cmd.addr_wire_mode = QSPI_1WIRE;
		cmd.dummy_cycle = NAND_READ_DUMMY_CYCLE;
		cmd.dummy_mode = NAND_READ_DUMMY_MODE;
		cmd.data_len = chunk;

		BK_RETURN_ON_ERR(bk_qspi_command(id, &cmd));
		BK_RETURN_ON_ERR(bk_qspi_read(id, buf, chunk));

		buf += chunk;
		current_column += chunk;
		remaining -= chunk;
	}

	return BK_OK;
}

static bk_err_t nand_program_load_quad_internal(qspi_id_t id, uint32_t column, const uint8_t *buf, uint32_t len)
{
	bool first = true;
	uint32_t temp_buf[QSPI_FIFO_LEN_MAX / 4];

	while (len) {
		uint32_t chunk = len > QSPI_FIFO_LEN_MAX ? QSPI_FIFO_LEN_MAX : len;
		qspi_cmd_t cmd = {0};

		/* One 06h per page, shared by every 32h/34h load of this page. */
		const void *src = buf;
		if ((((uintptr_t)buf) & 3U) || (chunk & 3U)) {
			os_memcpy(temp_buf, buf, chunk);
			src = temp_buf;
		}

		cmd.device = QSPI_FLASH;
		cmd.work_mode = INDIRECT_MODE;
		cmd.op = QSPI_WRITE;
		cmd.data_wire_mode = QSPI_4WIRE;
		cmd.cmd = first ? NAND_CMD_PRORAM_LOAD_QUAD : NAND_CMD_PRORAM_LOAD_RANDOM_QUAD;
		cmd.addr = column;
		cmd.addr_len = NAND_ADDR_LEN_COLUMN;
		cmd.addr_wire_mode = QSPI_1WIRE;
		cmd.data_len = chunk;

		BK_RETURN_ON_ERR(bk_qspi_write(id, src, chunk));
		BK_RETURN_ON_ERR(bk_qspi_command(id, &cmd));

		buf += chunk;
		column += chunk;
		len -= chunk;
		first = false;
	}

	return BK_OK;
}

static bk_err_t nand_page_program_quad_internal(qspi_id_t id, uint32_t page, uint32_t column, const uint8_t *buf, uint32_t len)
{
	BK_RETURN_ON_NULL(buf);

	if (len == 0) {
		return BK_ERR_PARAM;
	}
	if (column >= NAND_PAGE_SIZE_BYTES) {
		return BK_ERR_PARAM;
	}
	if ((column + len) > NAND_PAGE_SIZE_BYTES) {
		return BK_ERR_PARAM;
	}

	BK_RETURN_ON_ERR(nand_page_program_prepare_buffer(id, page, column));
	BK_RETURN_ON_ERR(nand_write_enable_internal(id));
	BK_RETURN_ON_ERR(nand_program_load_quad_internal(id, column, buf, len));

	qspi_cmd_t cmd = {0};
	cmd.device = QSPI_FLASH;
	cmd.data_wire_mode = QSPI_1WIRE;
	cmd.work_mode = INDIRECT_MODE;
	cmd.op = QSPI_WRITE;
	cmd.cmd = NAND_CMD_PROGRAM_EXECUTE;
	cmd.addr = page;
	cmd.addr_len = NAND_ADDR_LEN_ROW;
	cmd.addr_wire_mode = QSPI_1WIRE;
	BK_RETURN_ON_ERR(bk_qspi_command(id, &cmd));
	/* tPROG pre-delay: cut the status polls down to one or two. */
	bk_delay_us(NAND_PAGE_PROGRAM_T_PROG_US);

	uint8_t status = 0;
	BK_RETURN_ON_ERR(nand_wait_ready_with_status(id, &status));
	if (status & NAND_STATUS_P_FAIL) {
		QSPI_LOGE("page %u program quad P-FAIL (status=0x%02x)\r\n", page, status);
		return BK_ERR_QSPI_NAND_PROG_FAIL;
	}

	return BK_OK;
}

static bk_err_t nand_page_read_quad_internal(qspi_id_t id, uint32_t page, uint32_t column, uint8_t *buf, uint32_t len)
{
	BK_RETURN_ON_NULL(buf);
	if (!len || (column + len) > NAND_PAGE_PLUS_SPARE_BYTES) {
		return BK_ERR_PARAM;
	}

	qspi_cmd_t cmd = {0};

	cmd.device = QSPI_FLASH;
	cmd.data_wire_mode = QSPI_1WIRE;
	cmd.work_mode = INDIRECT_MODE;
	cmd.op = QSPI_WRITE;
	cmd.cmd = NAND_CMD_PAGE_READ;
	cmd.addr = page;
	cmd.addr_len = NAND_ADDR_LEN_ROW;
	cmd.addr_wire_mode = QSPI_1WIRE;

	BK_RETURN_ON_ERR(bk_qspi_command(id, &cmd));
	/* tR pre-delay: cover most of the array-to-cache time so the first
	 * status poll is not a guaranteed failure. */
	bk_delay_us(NAND_PAGE_READ_T_R_US);
	uint8_t rd_status = 0;
	BK_RETURN_ON_ERR(nand_wait_ready_with_status(id, &rd_status));
	BK_RETURN_ON_ERR(nand_ecc_status_check(rd_status));

	uint32_t current_column = column;
	uint32_t remaining = len;

	while (remaining) {
		uint32_t chunk = remaining > QSPI_FIFO_LEN_MAX ? QSPI_FIFO_LEN_MAX : remaining;

		cmd.device = QSPI_FLASH;
		cmd.data_wire_mode = QSPI_4WIRE;
		cmd.work_mode = INDIRECT_MODE;
		cmd.op = QSPI_READ;
		cmd.cmd = NAND_CMD_READ_FROM_CACHE_X4;
		cmd.addr = current_column;
		cmd.addr_len = NAND_ADDR_LEN_COLUMN;
		cmd.addr_wire_mode = QSPI_1WIRE;
		cmd.dummy_cycle = NAND_READ_DUMMY_CYCLE;
		cmd.dummy_mode = NAND_READ_DUMMY_MODE;
		cmd.data_len = chunk;

		BK_RETURN_ON_ERR(bk_qspi_command(id, &cmd));
		BK_RETURN_ON_ERR(bk_qspi_read(id, buf, chunk));

		buf += chunk;
		current_column += chunk;
		remaining -= chunk;
	}

	return BK_OK;
}

static bk_err_t nand_read_id_internal(qspi_id_t id, uint8_t *buf, uint32_t len)
{
	BK_RETURN_ON_NULL(buf);
	if (!len || len > FLASH_READ_ID_SIZE) {
		return BK_ERR_PARAM;
	}

	qspi_cmd_t cmd = {0};
	cmd.device = QSPI_FLASH;
	cmd.data_wire_mode = QSPI_1WIRE;
	cmd.work_mode = INDIRECT_MODE;
	cmd.op = QSPI_READ;
	cmd.cmd = FLASH_READ_ID_CMD;
	cmd.addr = 0;
	cmd.addr_len = NAND_ADDR_LEN_FEATURE;
	cmd.addr_wire_mode = QSPI_1WIRE;
	cmd.dummy_cycle = NAND_READ_DUMMY_CYCLE;
	cmd.dummy_mode = NAND_READ_DUMMY_MODE;
	cmd.data_len = len;

	BK_RETURN_ON_ERR(bk_qspi_command(id, &cmd));
	return bk_qspi_read(id, buf, len);
}

/* Program only the spare (OOB) region of a page while preserving main data via a
 * read-modify-write (13H loads the whole page+spare into the on-die buffer first). */
static bk_err_t nand_oob_program_internal(qspi_id_t id, uint32_t page, uint32_t oob_off,
                                          const uint8_t *buf, uint32_t len)
{
	BK_RETURN_ON_NULL(buf);
	if (len == 0 || (oob_off + len) > NAND_SPARE_SIZE_BYTES) {
		return BK_ERR_PARAM;
	}

	uint32_t column = NAND_PAGE_SIZE_BYTES + oob_off;

	BK_RETURN_ON_ERR(nand_page_data_read_to_buffer(id, page));
	BK_RETURN_ON_ERR(nand_write_enable_internal(id));
	BK_RETURN_ON_ERR(nand_program_load_internal(id, column, buf, len));

	qspi_cmd_t cmd = {0};
	cmd.device = QSPI_FLASH;
	cmd.data_wire_mode = QSPI_1WIRE;
	cmd.work_mode = INDIRECT_MODE;
	cmd.op = QSPI_WRITE;
	cmd.cmd = NAND_CMD_PROGRAM_EXECUTE;
	cmd.addr = page;
	cmd.addr_len = NAND_ADDR_LEN_ROW;
	cmd.addr_wire_mode = QSPI_1WIRE;
	BK_RETURN_ON_ERR(bk_qspi_command(id, &cmd));
	/* tPROG pre-delay: cut the status polls down to one or two. */
	bk_delay_us(NAND_PAGE_PROGRAM_T_PROG_US);

	uint8_t status = 0;
	BK_RETURN_ON_ERR(nand_wait_ready_with_status(id, &status));
	if (status & NAND_STATUS_P_FAIL) {
		return BK_ERR_QSPI_NAND_PROG_FAIL;
	}
	return BK_OK;
}

/*
 * Read the bad-block marker with on-die ECC *enabled*.
 *
 * Measured on GD5F05M7UE (qspi_nand read_oob dumps both views of one page):
 *
 *   page 0     good block, written   ECC on: FFh   ECC off: 79h
 *   page 25600 good block, untouched ECC on: FFh   ECC off: FFh
 *   page 16384 factory-bad block     ECC on: 00h   ECC off: 00h
 *
 * With ECC disabled the part returns the raw spare, and its first 16 bytes hold
 * ECC parity - so spare[0] of any block that has ever been programmed reads
 * back non-FFh and every written good block looks factory-bad. With ECC enabled
 * the parity is hidden behind the user-meta view and spare[0] is the real
 * marker, correct for all three cases above.
 *
 * Reading the marker is not a data access, so the ECC counters are restored
 * afterwards: scanning for bad blocks must not register as device wear.
 */
static bk_err_t nand_read_bad_marker(qspi_id_t id, uint32_t page, uint8_t *marker)
{
	uint32_t ecc_corrected_saved = s_nand_ecc_corrected;
	uint32_t ecc_uncorrectable_saved = s_nand_ecc_uncorrectable;
	uint8_t cfg = 0;
	bk_err_t ret;

	BK_RETURN_ON_ERR(nand_feature_get_internal(id, NAND_FEATURE_ADDR_DRIVE, &cfg));

	bool ecc_was_off = (cfg & NAND_CFG_ECC_E_BIT) == 0;
	if (ecc_was_off) {
		BK_RETURN_ON_ERR(nand_feature_set_internal(id, NAND_FEATURE_ADDR_DRIVE,
		                                           cfg | NAND_CFG_ECC_E_BIT));
	}

	ret = nand_page_read_internal(id, page, NAND_BAD_MARKER_COLUMN, marker, 1);

	if (ecc_was_off) {
		BK_LOG_ON_ERR(nand_feature_set_internal(id, NAND_FEATURE_ADDR_DRIVE, cfg));
	}

	s_nand_ecc_corrected = ecc_corrected_saved;
	s_nand_ecc_uncorrectable = ecc_uncorrectable_saved;
	return ret;
}


bk_err_t bk_qspi_flash_single_page_program(qspi_id_t id, uint32_t addr, const void *data, uint32_t size)
{
	const uint8_t *buf8 = (const uint8_t *)data;
	BK_RETURN_ON_ERR(nand_check_id(id));
	BK_RETURN_ON_NULL(buf8);

	uint32_t remaining = size;
	uint32_t current_addr = addr;

	while (remaining) {
		uint32_t page = current_addr / NAND_PAGE_SIZE_BYTES;
		uint32_t column = current_addr % NAND_PAGE_SIZE_BYTES;
		uint32_t chunk = NAND_PAGE_SIZE_BYTES - column;
		if (chunk > remaining) {
			chunk = remaining;
		}

		BK_RETURN_ON_ERR(nand_page_program_internal(id, page, column, buf8, chunk));

		buf8 += chunk;
		current_addr += chunk;
		remaining -= chunk;
	}

	return BK_OK;
}


bk_err_t bk_qspi_flash_single_read(qspi_id_t id, uint32_t addr, void *data, uint32_t size)
{
	uint8_t *buf8 = (uint8_t *)data;
	BK_RETURN_ON_ERR(nand_check_id(id));
	BK_RETURN_ON_NULL(buf8);

	uint32_t remaining = size;
	uint32_t current_addr = addr;

	while (remaining) {
		uint32_t page = current_addr / NAND_PAGE_SIZE_BYTES;
		uint32_t column = current_addr % NAND_PAGE_SIZE_BYTES;
		uint32_t chunk = NAND_PAGE_SIZE_BYTES - column;
		if (chunk > remaining) {
			chunk = remaining;
		}

		BK_RETURN_ON_ERR(nand_page_read_internal(id, page, column, buf8, chunk));

		buf8 += chunk;
		current_addr += chunk;
		remaining -= chunk;
	}

	return BK_OK;
}

bk_err_t bk_qspi_flash_quad_page_program(qspi_id_t id, uint32_t addr, const void *data, uint32_t size)
{
	const uint8_t *buf8 = (const uint8_t *)data;
	BK_RETURN_ON_ERR(nand_check_id(id));
	BK_RETURN_ON_NULL(buf8);

	uint32_t remaining = size;
	uint32_t current_addr = addr;

	while (remaining) {
		uint32_t page = current_addr / NAND_PAGE_SIZE_BYTES;
		uint32_t column = current_addr % NAND_PAGE_SIZE_BYTES;
		uint32_t chunk = NAND_PAGE_SIZE_BYTES - column;
		if (chunk > remaining) {
			chunk = remaining;
		}

		BK_RETURN_ON_ERR(nand_page_program_quad_internal(id, page, column, buf8, chunk));

		buf8 += chunk;
		current_addr += chunk;
		remaining -= chunk;
	}

	return BK_OK;
}

bk_err_t bk_qspi_flash_quad_read(qspi_id_t id, uint32_t addr, void *data, uint32_t size)
{
	uint8_t *buf8 = (uint8_t *)data;
	BK_RETURN_ON_ERR(nand_check_id(id));
	BK_RETURN_ON_NULL(buf8);

	uint32_t remaining = size;
	uint32_t current_addr = addr;

	while (remaining) {
		uint32_t page = current_addr / NAND_PAGE_SIZE_BYTES;
		uint32_t column = current_addr % NAND_PAGE_SIZE_BYTES;
		uint32_t chunk = NAND_PAGE_SIZE_BYTES - column;
		if (chunk > remaining) {
			chunk = remaining;
		}

		BK_RETURN_ON_ERR(nand_page_read_quad_internal(id, page, column, buf8, chunk));

		buf8 += chunk;
		current_addr += chunk;
		remaining -= chunk;
	}

	return BK_OK;
}


bk_err_t bk_qspi_flash_write(qspi_id_t id, uint32_t base_addr, const void *data, uint32_t size)
{
	BK_RETURN_ON_ERR(nand_check_id(id));
	BK_RETURN_ON_NULL(data);
	if (size == 0) {
		return BK_OK;
	}

	/* single/quad_page_program already handle byte-granular start column, page
	 * crossing, the QSPI 256-byte FIFO split and the column>0 read-modify-write
	 * (0x13 page load) internally, so just delegate. */
	return bk_qspi_flash_line_program(id, base_addr, data, size);
}


bk_err_t bk_qspi_flash_read(qspi_id_t id, uint32_t base_addr, void *data, uint32_t size)
{
	BK_RETURN_ON_ERR(nand_check_id(id));
	BK_RETURN_ON_NULL(data);
	if (size == 0) {
		return BK_OK;
	}

	/* single/quad_read already handle byte-granular start column, page crossing
	 * and the QSPI 256-byte FIFO split internally, so just delegate. */
	return bk_qspi_flash_line_read(id, base_addr, data, size);
}


bk_err_t bk_qspi_flash_nand_get_feature(qspi_id_t id, uint8_t addr, uint8_t *value)
{
	BK_RETURN_ON_ERR(nand_check_id(id));
	BK_RETURN_ON_NULL(value);

	return nand_feature_get_internal(id, addr, value);
}

bk_err_t bk_qspi_flash_nand_get_id(qspi_id_t id, uint8_t *buf, uint32_t len)
{
	BK_RETURN_ON_ERR(nand_check_id(id));

	return nand_read_id_internal(id, buf, len);
}

/* Validate one UID copy: with a complement present, UID[i] XOR comp[i] must be
 * 0xFF for every byte; without one, any copy is accepted as-is. */
static bool nand_uid_copy_valid(const uint8_t *copy, const qspi_nand_uid_t *u)
{
	if (!u->has_complement) {
		return true;
	}
	for (uint32_t i = 0; i < u->uid_len; i++) {
		if ((uint8_t)(copy[i] ^ copy[u->uid_len + i]) != 0xFFU) {
			return false;
		}
	}
	return true;
}

/* Return the first UID copy that passes validation, else BK_ERR_STATE. */
static bk_err_t nand_uid_pick(const uint8_t *raw, const qspi_nand_uid_t *u, uint8_t *uid)
{
	for (uint32_t c = 0; c < u->copy_count; c++) {
		const uint8_t *copy = &raw[c * u->copy_stride];

		if (nand_uid_copy_valid(copy, u)) {
			os_memcpy(uid, copy, u->uid_len);
			return BK_OK;
		}
	}
	return BK_ERR_STATE;
}

/* Common QSPI_NAND_UID_OTP_PAGE reader (GD5F05 DS-01394 §8.10):
 * enter OTP mode via OTP_EN, page-read the UID row into cache, then pick a valid
 * copy. On-die ECC is disabled for the raw read because integrity is enforced by
 * the UID/complement XOR rule; the configuration register is always restored. */
static bk_err_t nand_read_uid_otp_page(qspi_id_t id, const qspi_nand_dev_t *dev,
                                       uint8_t *uid, uint32_t len)
{
	const qspi_nand_uid_t *u = &dev->uid;
	uint8_t cfg_addr = dev->reg.configuration;
	uint8_t ecc_bit = dev->bit.ecc_enable;
	uint8_t cfg = 0, cfg_saved = 0;
	uint8_t *raw = NULL;
	bk_err_t ret;

	if (u->uid_len == 0 || u->uid_len > len || u->copy_count == 0) {
		return BK_ERR_PARAM;
	}

	uint32_t copy_bytes = u->has_complement ? (uint32_t)u->uid_len * 2U : u->uid_len;
	uint32_t stride = u->copy_stride ? u->copy_stride : copy_bytes;
	if (stride < copy_bytes) {
		return BK_ERR_PARAM;
	}
	uint32_t raw_len = (u->copy_count - 1U) * stride + copy_bytes;

	BK_RETURN_ON_ERR(nand_feature_get_internal(id, cfg_addr, &cfg_saved));
	cfg = (uint8_t)((cfg_saved | u->otp_en_bit) & (uint8_t)~ecc_bit);
	BK_RETURN_ON_ERR(nand_feature_set_internal(id, cfg_addr, cfg));
	BK_RETURN_ON_ERR(nand_feature_get_internal(id, cfg_addr, &cfg));
	if ((cfg & u->otp_en_bit) == 0) {
		(void)nand_feature_set_internal(id, cfg_addr, cfg_saved);
		return BK_ERR_STATE;
	}

	raw = (uint8_t *)os_malloc(raw_len);
	if (!raw) {
		(void)nand_feature_set_internal(id, cfg_addr, cfg_saved);
		return BK_ERR_NO_MEM;
	}

	ret = nand_page_read_internal(id, u->page, 0, raw, raw_len);
	if (ret == BK_OK) {
		ret = nand_uid_pick(raw, u, uid);
	}

	os_free(raw);
	(void)nand_feature_set_internal(id, cfg_addr, cfg_saved);
	return ret;
}

bk_err_t bk_qspi_flash_nand_get_uid(qspi_id_t id, uint8_t *uid, uint32_t len)
{
	const qspi_nand_dev_t *dev;

	BK_RETURN_ON_ERR(nand_check_id(id));
	BK_RETURN_ON_NULL(uid);

	dev = bk_qspi_nand_dev(id);
	switch (dev->uid.method) {
	case QSPI_NAND_UID_OTP_PAGE:
		return nand_read_uid_otp_page(id, dev, uid, len);
	case QSPI_NAND_UID_NONE:
	default:
		return BK_ERR_NOT_SUPPORT;
	}
}

bk_err_t bk_qspi_flash_nand_set_feature(qspi_id_t id, uint8_t addr, uint8_t value)
{
	BK_RETURN_ON_ERR(nand_check_id(id));

	return nand_feature_set_internal(id, addr, value);
}

bk_err_t bk_qspi_flash_nand_get_block_lock(qspi_id_t id, uint8_t *value)
{
	BK_RETURN_ON_ERR(nand_check_id(id));

	return bk_qspi_flash_nand_get_feature(id, NAND_FEATURE_ADDR_BLOCK_LOCK, value);
}

bk_err_t bk_qspi_flash_nand_set_block_lock(qspi_id_t id, uint8_t value)
{
	BK_RETURN_ON_ERR(nand_check_id(id));

	return bk_qspi_flash_nand_set_feature(id, NAND_FEATURE_ADDR_BLOCK_LOCK, value);
}

bk_err_t bk_qspi_flash_nand_get_status(qspi_id_t id, uint8_t *value)
{
	BK_RETURN_ON_ERR(nand_check_id(id));
	BK_RETURN_ON_NULL(value);

	return bk_qspi_flash_nand_get_feature(id, NAND_FEATURE_ADDR_STATUS, value);
}

bk_err_t bk_qspi_flash_nand_get_feature_register(qspi_id_t id, uint8_t *value)
{
	BK_RETURN_ON_ERR(nand_check_id(id));

	return bk_qspi_flash_nand_get_feature(id, NAND_FEATURE_ADDR_DRIVE, value);
}

bk_err_t bk_qspi_flash_nand_set_feature_register(qspi_id_t id, uint8_t value)
{
	BK_RETURN_ON_ERR(nand_check_id(id));

	return bk_qspi_flash_nand_set_feature(id, NAND_FEATURE_ADDR_DRIVE, value);
}

bk_err_t bk_qspi_flash_nand_set_protect_none(qspi_id_t id)
{
	BK_RETURN_ON_ERR(nand_check_id(id));

	uint8_t lock = 0;
	BK_RETURN_ON_ERR(bk_qspi_flash_nand_set_block_lock(id, NAND_BLOCK_LOCK_NONE));
	BK_RETURN_ON_ERR(bk_qspi_flash_nand_get_block_lock(id, &lock));
	if (lock != NAND_BLOCK_LOCK_NONE) {
		return BK_ERR_STATE;
	}
	return BK_OK;
}

bk_err_t bk_qspi_flash_nand_block_erase(qspi_id_t id, uint32_t block)
{
	BK_RETURN_ON_ERR(nand_check_id(id));

	return nand_block_erase_internal(id, block);
}

bk_err_t bk_qspi_flash_erase(qspi_id_t id, uint32_t addr, uint32_t size)
{
	BK_RETURN_ON_ERR(nand_check_id(id));

	uint32_t block_start = addr / NAND_BLOCK_SIZE_BYTES;
	uint32_t block_end = (addr + size - 1) / NAND_BLOCK_SIZE_BYTES;

	for (uint32_t i = block_start; i <= block_end; i++) {
		BK_RETURN_ON_ERR(bk_qspi_flash_nand_block_erase(id, i));
	}
	return BK_OK;
}

bk_err_t bk_qspi_flash_nand_page_program(qspi_id_t id, uint32_t page, uint32_t column, const uint8_t *buf, uint32_t len)
{
	BK_RETURN_ON_ERR(nand_check_id(id));

	if (buf == NULL) {
		return BK_ERR_NULL_PARAM;
	}
	if (len == 0) {
		return BK_ERR_PARAM;
	}
	if (column >= NAND_PAGE_SIZE_BYTES) {
		return BK_ERR_PARAM;
	}
	if (len > (NAND_PAGE_SIZE_BYTES - column)) {
		QSPI_LOGE("bk_qspi_flash_nand_page_program: column(%u) + len(%u) > page_size(%u)\r\n",
		          column, len, NAND_PAGE_SIZE_BYTES);
		return BK_ERR_PARAM;
	}

	return nand_page_program_internal(id, page, column, buf, len);
}

bk_err_t bk_qspi_flash_nand_page_read(qspi_id_t id, uint32_t page, uint32_t column, uint8_t *buf, uint32_t len)
{
	BK_RETURN_ON_ERR(nand_check_id(id));

	if (buf == NULL) {
		return BK_ERR_NULL_PARAM;
	}
	if (len == 0) {
		return BK_ERR_PARAM;
	}
	if (column >= NAND_PAGE_SIZE_BYTES) {
		return BK_ERR_PARAM;
	}
	if (len > (NAND_PAGE_SIZE_BYTES - column)) {
		QSPI_LOGE("bk_qspi_flash_nand_page_read: column(%u) + len(%u) > page_size(%u)\r\n",
		          column, len, NAND_PAGE_SIZE_BYTES);
		return BK_ERR_PARAM;
	}

	return nand_page_read_internal(id, page, column, buf, len);
}

bk_err_t bk_qspi_flash_nand_page_program_quad(qspi_id_t id, uint32_t page, uint32_t column, const uint8_t *buf, uint32_t len)
{
	BK_RETURN_ON_ERR(nand_check_id(id));

	if (buf == NULL) {
		return BK_ERR_NULL_PARAM;
	}
	if (len == 0) {
		return BK_ERR_PARAM;
	}
	if (column >= NAND_PAGE_SIZE_BYTES) {
		return BK_ERR_PARAM;
	}
	if (len > (NAND_PAGE_SIZE_BYTES - column)) {
		QSPI_LOGE("bk_qspi_flash_nand_page_program_quad: column(%u) + len(%u) > page_size(%u)\r\n",
		          column, len, NAND_PAGE_SIZE_BYTES);
		return BK_ERR_PARAM;
	}

	return nand_page_program_quad_internal(id, page, column, buf, len);
}

bk_err_t bk_qspi_flash_nand_page_read_quad(qspi_id_t id, uint32_t page, uint32_t column, uint8_t *buf, uint32_t len)
{
	BK_RETURN_ON_ERR(nand_check_id(id));

	if (buf == NULL) {
		return BK_ERR_NULL_PARAM;
	}
	if (len == 0) {
		return BK_ERR_PARAM;
	}
	if (column >= NAND_PAGE_SIZE_BYTES) {
		return BK_ERR_PARAM;
	}
	if (len > (NAND_PAGE_SIZE_BYTES - column)) {
		QSPI_LOGE("bk_qspi_flash_nand_page_read_quad: column(%u) + len(%u) > page_size(%u)\r\n",
		          column, len, NAND_PAGE_SIZE_BYTES);
		return BK_ERR_PARAM;
	}

	return nand_page_read_quad_internal(id, page, column, buf, len);
}

bk_err_t bk_qspi_flash_nand_read_oob(qspi_id_t id, uint32_t page, uint32_t oob_off, uint8_t *buf, uint32_t len)
{
	BK_RETURN_ON_ERR(nand_check_id(id));
	BK_RETURN_ON_NULL(buf);

	if (len == 0 || (oob_off + len) > NAND_SPARE_SIZE_BYTES) {
		return BK_ERR_PARAM;
	}

	return nand_page_read_internal(id, page, NAND_PAGE_SIZE_BYTES + oob_off, buf, len);
}

bk_err_t bk_qspi_flash_nand_write_oob(qspi_id_t id, uint32_t page, uint32_t oob_off, const uint8_t *buf, uint32_t len)
{
	BK_RETURN_ON_ERR(nand_check_id(id));
	BK_RETURN_ON_NULL(buf);

	return nand_oob_program_internal(id, page, oob_off, buf, len);
}

bk_err_t bk_qspi_flash_nand_is_factory_bad(qspi_id_t id, uint32_t block, bool *is_bad)
{
	BK_RETURN_ON_ERR(nand_check_id(id));
	BK_RETURN_ON_NULL(is_bad);

	uint32_t total_blocks = bk_qspi_flash_nand_total_size(id) / NAND_BLOCK_SIZE_BYTES;
	if (block >= total_blocks) {
		return BK_ERR_PARAM;
	}

	/* A block is factory-bad if the marker in page 0 or page 1 is not FFh. */
	uint32_t base_page = block * NAND_BLOCK_PAGE_COUNT;
	*is_bad = false;

	for (uint32_t i = 0; i < 2; i++) {
		uint8_t marker = NAND_BAD_MARKER_GOOD;
		bk_err_t ret = nand_read_bad_marker(id, base_page + i, &marker);

		/* A marker page the ECC engine cannot repair is itself a bad-block
		 * symptom; retire the block rather than hand it to a filesystem. */
		if (ret == BK_ERR_QSPI_NAND_ECC_FAIL) {
			*is_bad = true;
			return BK_OK;
		}
		BK_RETURN_ON_ERR(ret);

		if (marker != NAND_BAD_MARKER_GOOD) {
			*is_bad = true;
			return BK_OK;
		}
	}
	return BK_OK;
}

/* Program the spare bad-block marker (spare[0]) to 0x00 with ECC disabled, so it
 * reads back as bad via bk_qspi_flash_nand_is_factory_bad(). Programming only
 * clears bits, so writing 0x00 succeeds even on an un-erased or failing block;
 * status is ignored because there is nothing to do if the marker write fails. */
static bk_err_t nand_mark_bad_page(qspi_id_t id, uint32_t page)
{
	uint8_t zero = 0x00;
	uint32_t column = NAND_PAGE_SIZE_BYTES; /* spare[0] */

	BK_RETURN_ON_ERR(nand_write_enable_internal(id));
	/* 02H load resets the rest of the buffer to FFh (main stays unchanged on
	 * program since FF clears no bits), then drives spare[0] low. */
	BK_RETURN_ON_ERR(nand_program_load_internal(id, column, &zero, 1));

	qspi_cmd_t cmd = {0};
	cmd.device = QSPI_FLASH;
	cmd.data_wire_mode = QSPI_1WIRE;
	cmd.work_mode = INDIRECT_MODE;
	cmd.op = QSPI_WRITE;
	cmd.cmd = NAND_CMD_PROGRAM_EXECUTE;
	cmd.addr = page;
	cmd.addr_len = NAND_ADDR_LEN_ROW;
	cmd.addr_wire_mode = QSPI_1WIRE;
	BK_RETURN_ON_ERR(bk_qspi_command(id, &cmd));

	uint8_t status = 0;
	return nand_wait_ready_with_status(id, &status);
}

bk_err_t bk_qspi_flash_nand_mark_bad(qspi_id_t id, uint32_t block)
{
	BK_RETURN_ON_ERR(nand_check_id(id));

	uint32_t total_blocks = bk_qspi_flash_nand_total_size(id) / NAND_BLOCK_SIZE_BYTES;
	if (block >= total_blocks) {
		return BK_ERR_PARAM;
	}

	uint32_t base_page = block * NAND_BLOCK_PAGE_COUNT;
	uint8_t cfg = 0;
	bk_err_t ret = nand_feature_get_internal(id, NAND_FEATURE_ADDR_DRIVE, &cfg);
	bool ecc_was_on = (ret == BK_OK) && ((cfg & NAND_CFG_ECC_E_BIT) != 0);

	if (ecc_was_on) {
		BK_LOG_ON_ERR(nand_feature_set_internal(id, NAND_FEATURE_ADDR_DRIVE, cfg & ~NAND_CFG_ECC_E_BIT));
	}

	/* Best-effort on both marker pages; a bad block may not accept writes. */
	BK_LOG_ON_ERR(nand_mark_bad_page(id, base_page));
	BK_LOG_ON_ERR(nand_mark_bad_page(id, base_page + 1));

	if (ecc_was_on) {
		BK_LOG_ON_ERR(nand_feature_set_internal(id, NAND_FEATURE_ADDR_DRIVE, cfg | NAND_CFG_ECC_E_BIT));
	}
	return BK_OK;
}

bk_err_t bk_qspi_flash_nand_page_is_erased(qspi_id_t id, uint32_t page, bool *erased)
{
	BK_RETURN_ON_ERR(nand_check_id(id));
	BK_RETURN_ON_NULL(erased);

	uint8_t cfg = 0;
	bk_err_t ret = nand_feature_get_internal(id, NAND_FEATURE_ADDR_DRIVE, &cfg);
	bool ecc_was_on = (ret == BK_OK) && ((cfg & NAND_CFG_ECC_E_BIT) != 0);

	/* Read the full page+spare with ECC disabled and test for all-0xFF. Doing
	 * it ECC-off avoids the on-die engine flagging an erased (all-FF) page as
	 * an uncorrectable ECC error, which would otherwise be ambiguous. */
	if (ecc_was_on) {
		BK_RETURN_ON_ERR(nand_feature_set_internal(id, NAND_FEATURE_ADDR_DRIVE, cfg & ~NAND_CFG_ECC_E_BIT));
	}

	uint8_t *buf = (uint8_t *)os_malloc(NAND_PAGE_PLUS_SPARE_BYTES);
	if (!buf) {
		if (ecc_was_on) {
			BK_LOG_ON_ERR(nand_feature_set_internal(id, NAND_FEATURE_ADDR_DRIVE, cfg | NAND_CFG_ECC_E_BIT));
		}
		return BK_ERR_NO_MEM;
	}

	ret = nand_page_read_internal(id, page, 0, buf, NAND_PAGE_PLUS_SPARE_BYTES);

	if (ecc_was_on) {
		BK_LOG_ON_ERR(nand_feature_set_internal(id, NAND_FEATURE_ADDR_DRIVE, cfg | NAND_CFG_ECC_E_BIT));
	}

	if (ret != BK_OK) {
		os_free(buf);
		return ret;
	}

	bool all_ff = true;
	for (uint32_t i = 0; i < NAND_PAGE_PLUS_SPARE_BYTES; i++) {
		if (buf[i] != 0xFF) {
			all_ff = false;
			break;
		}
	}
	os_free(buf);

	*erased = all_ff;
	return BK_OK;
}

bk_err_t bk_qspi_flash_quad_enable(qspi_id_t id)
{
	uint8_t prot = 0;
	uint8_t cfg = 0;

	BK_RETURN_ON_ERR(nand_check_id(id));

	uint8_t wp_e_bit = bk_qspi_nand_dev(id)->bit.wp_enable;

	BK_RETURN_ON_ERR(bk_qspi_flash_nand_get_block_lock(id, &prot));

	if (prot & wp_e_bit) {
		BK_RETURN_ON_ERR(bk_qspi_flash_nand_set_block_lock(id, prot & ~wp_e_bit));
	}

	BK_RETURN_ON_ERR(bk_qspi_flash_nand_get_block_lock(id, &prot));
	if (prot & wp_e_bit) {
		QSPI_LOGE("quad_enable: WP-E still set (A0h=0x%02x)\r\n", prot);
		return BK_ERR_STATE;
	}

	BK_RETURN_ON_ERR(nand_feature_get_internal(id, NAND_FEATURE_ADDR_DRIVE, &cfg));

	if (!(cfg & NAND_CFG_QE_BIT)) {
		BK_RETURN_ON_ERR(nand_feature_set_internal(id, NAND_FEATURE_ADDR_DRIVE, cfg | NAND_CFG_QE_BIT));
	}

	BK_RETURN_ON_ERR(nand_feature_get_internal(id, NAND_FEATURE_ADDR_DRIVE, &cfg));
	if (!(cfg & NAND_CFG_QE_BIT)) {
		QSPI_LOGE("quad_enable: QE still clear (B0h=0x%02x)\r\n", cfg);
		return BK_ERR_STATE;
	}

	QSPI_LOGI("quad_enable: WP-E=0, QE=1 (B0h=0x%02x), quad IO ready\r\n", cfg);
	return BK_OK;
}

bk_err_t bk_qspi_flash_set_protect_none(qspi_id_t id)
{
	BK_RETURN_ON_ERR(nand_check_id(id));

	return bk_qspi_flash_nand_set_protect_none(id);
}

uint32_t bk_qspi_flash_read_id(qspi_id_t id)
{
	uint8_t id_buf[FLASH_READ_ID_SIZE] = {0};

	if (nand_check_id(id) != BK_OK) {
		return 0;
	}

	if (nand_read_id_internal(id, id_buf, sizeof(id_buf)) != BK_OK)
	{
		return 0;
	}

	return id_buf[0] | ((uint32_t)id_buf[1] << 8);
}


void qspi_flash_test_case(qspi_id_t id, uint32_t base_addr, void *data, uint32_t size)
{
	uint32_t page_addr = (base_addr / NAND_PAGE_SIZE_BYTES) * NAND_PAGE_SIZE_BYTES;
	uint8_t *buf = (uint8_t *)os_zalloc(NAND_PAGE_SIZE_BYTES);
	uint8_t *verify = (uint8_t *)os_zalloc(NAND_PAGE_SIZE_BYTES);
	uint8_t id_buf[FLASH_READ_ID_SIZE] = {0};

	if (!buf || !verify) {
		QSPI_LOGE("qspi flash test: buffer alloc failed\r\n");
		goto exit;
	}

	if (bk_qspi_flash_nand_get_id(id, id_buf, sizeof(id_buf)) == BK_OK) {
		const qspi_nand_dev_t *dev = bk_qspi_nand_dev(id);

		QSPI_LOGI("%s nand id = %02x %02x (%s)\n", __func__, id_buf[0], id_buf[1],
		          dev ? dev->name : "unrecognised");
	}

	BK_LOG_ON_ERR(bk_qspi_flash_nand_set_protect_none(id));
	BK_LOG_ON_ERR(bk_qspi_flash_nand_block_erase(id, base_addr / NAND_BLOCK_SIZE_BYTES));

	BK_LOG_ON_ERR(bk_qspi_flash_single_read(id, page_addr, verify, NAND_PAGE_SIZE_BYTES));
	for (uint32_t i = 0; i < NAND_PAGE_SIZE_BYTES; i++) {
		if (verify[i] != 0xFF) {
			QSPI_LOGI("[NAND TEST] erase mismatch idx:%u val:%02x\r\n", i, verify[i]);
			break;
		}
	}

	os_memset(buf, 0xAA, NAND_PAGE_SIZE_BYTES);
	BK_LOG_ON_ERR(bk_qspi_flash_single_page_program(id, page_addr, buf, NAND_PAGE_SIZE_BYTES));
	BK_LOG_ON_ERR(bk_qspi_flash_single_read(id, page_addr, verify, NAND_PAGE_SIZE_BYTES));
	for (uint32_t i = 0; i < NAND_PAGE_SIZE_BYTES; i++) {
		if (verify[i] != 0xAA) {
			QSPI_LOGI("[NAND TEST] 0xAA mismatch idx:%u val:%02x\r\n", i, verify[i]);
			break;
		}
	}

	os_memset(buf, 0x55, NAND_PAGE_SIZE_BYTES);
	BK_LOG_ON_ERR(bk_qspi_flash_single_page_program(id, page_addr, buf, NAND_PAGE_SIZE_BYTES));
	BK_LOG_ON_ERR(bk_qspi_flash_single_read(id, page_addr, verify, NAND_PAGE_SIZE_BYTES));
	for (uint32_t i = 0; i < NAND_PAGE_SIZE_BYTES; i++) {
		if (verify[i] != 0x55) {
			QSPI_LOGI("[NAND TEST] 0x55 mismatch idx:%u val:%02x\r\n", i, verify[i]);
			break;
		}
	}

exit:
	if (buf) {
		os_free(buf);
	}
	if (verify) {
		os_free(verify);
	}
}

void test_qspi_flash(qspi_id_t id, uint32_t base_addr, uint32_t buf_len)
{
	uint32_t *send_data = (uint32_t *)os_zalloc(buf_len);

	if (send_data == NULL) {
		QSPI_LOGE("send buffer malloc failed\r\n");
		return;
	}
	for (int i = 0; i < (buf_len/4); i++) {
		send_data[i] = (0x03020100 + i*0x04040404) & 0xffffffff;
	}
	qspi_flash_test_case(id, base_addr, send_data, buf_len);

	if (send_data) {
		os_free(send_data);
		send_data = NULL;
	}
}

#endif

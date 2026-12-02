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

/*
 * Dhara NAND driver glue for the BK7259 QSPI SPI-NAND.
 *
 * Dhara defines a fixed set of dhara_nand_* functions that the integrator must
 * implement (see dhara/nand.h). Each maps a Dhara page/block (relative to the
 * FTL partition) onto a physical QSPI-NAND page/block and calls the SDK driver.
 *
 * Dhara stores all of its own metadata inside the main page area (checkpoint
 * pages), so only main-area page read/prog/erase plus bad-block services are
 * needed here; the on-die ECC of the ZB35Q01CYIG protects every read/prog.
 */

#include <common/bk_include.h>

#if CONFIG_DHARA_FTL

#include <driver/qspi_types.h>
#include <driver/qspi_flash.h>
#include <driver/hal/hal_qspi_types.h>
#include <os/mem.h>
#include "nand_ftl_priv.h"

/* Matches qspi_nand_flash.c: CONFIG_QSPI_LINE_MODE is the single source of
 * truth for the wire mode. NAND has no dual mode, so anything other than
 * 4-wire falls back to single-wire. FATFS used to stay on 0x03/0x02 while
 * littlefs already ran 0x6B/0x32, which made FATFS several times slower. */
#if (CONFIG_QSPI_LINE_MODE == 4)
#define dhara_nand_page_read(id, page, col, buf, len) \
	bk_qspi_flash_nand_page_read_quad((id), (page), (col), (buf), (len))
#define dhara_nand_page_prog(id, page, col, buf, len) \
	bk_qspi_flash_nand_page_program_quad((id), (page), (col), (buf), (len))
#else
#define dhara_nand_page_read(id, page, col, buf, len) \
	bk_qspi_flash_nand_page_read((id), (page), (col), (buf), (len))
#define dhara_nand_page_prog(id, page, col, buf, len) \
	bk_qspi_flash_nand_page_program((id), (page), (col), (buf), (len))
#endif

/* ---- Dhara metadata read cache ----
 * dhara_journal_read_meta() reads with offset != 0 and length == DHARA_META_SIZE,
 * whereas a data page read always uses offset == 0 and a full page, so the two
 * are easy to tell apart. A metadata page only changes when it is reprogrammed
 * or its block is erased, so a hit saves a full "13h + tR + status" page load.
 */
static uint8_t *nand_meta_cache_lookup(struct nand_ftl_ctx *c, uint32_t page, uint32_t offset)
{
	uint32_t i;

	for (i = 0; i < NAND_FTL_META_CACHE_ENTRIES; i++) {
		if (c->meta_cache[i].valid &&
		    (c->meta_cache[i].page == page) &&
		    (c->meta_cache[i].offset == offset)) {
			return c->meta_cache[i].data;
		}
	}
	return NULL;
}

static void nand_meta_cache_store(struct nand_ftl_ctx *c, uint32_t page,
				  uint32_t offset, const uint8_t *data)
{
	struct nand_ftl_meta_cache_entry *e = &c->meta_cache[c->meta_cache_next];

	c->meta_cache_next = (c->meta_cache_next + 1U) % NAND_FTL_META_CACHE_ENTRIES;
	e->page = page;
	e->offset = offset;
	e->valid = true;
	os_memcpy(e->data, data, DHARA_META_SIZE);
}

static void nand_meta_cache_invalidate_page(struct nand_ftl_ctx *c, uint32_t page)
{
	uint32_t i;

	for (i = 0; i < NAND_FTL_META_CACHE_ENTRIES; i++) {
		if (c->meta_cache[i].valid && (c->meta_cache[i].page == page)) {
			c->meta_cache[i].valid = false;
		}
	}
}

static void nand_meta_cache_invalidate_block(struct nand_ftl_ctx *c, dhara_block_t b)
{
	uint32_t page = (uint32_t)b << NAND_FTL_LOG2_PPB;
	uint32_t end = page + (1U << NAND_FTL_LOG2_PPB);

	for (; page < end; page++) {
		nand_meta_cache_invalidate_page(c, page);
	}
}

int dhara_nand_is_bad(const struct dhara_nand *n, dhara_block_t b)
{
	struct nand_ftl_ctx *c = nand_ftl_ctx_of(n);

	if (nand_ftl_bad_get(c, b)) {
		return 1;
	}
	/* A known-good block returns at once instead of re-reading both marker pages. */
	if (nand_ftl_good_get(c, b)) {
		return 0;
	}

	bool is_bad = false;
	if (bk_qspi_flash_nand_is_factory_bad(c->id, nand_ftl_phys_block(c, b), &is_bad) != BK_OK) {
		/* If we cannot even read the marker, treat the block as bad. */
		nand_ftl_bad_set(c, b);
		nand_ftl_good_clear(c, b);
		return 1;
	}

	if (is_bad) {
		nand_ftl_bad_set(c, b);
		nand_ftl_good_clear(c, b);
	} else {
		nand_ftl_good_set(c, b);
	}
	return is_bad ? 1 : 0;
}

void dhara_nand_mark_bad(const struct dhara_nand *n, dhara_block_t b)
{
	struct nand_ftl_ctx *c = nand_ftl_ctx_of(n);

	nand_ftl_bad_set(c, b);
	nand_ftl_good_clear(c, b);
	/* Persist across reboot; best-effort (a failing block may reject writes). */
	(void)bk_qspi_flash_nand_mark_bad(c->id, nand_ftl_phys_block(c, b));
}

int dhara_nand_erase(const struct dhara_nand *n, dhara_block_t b, dhara_error_t *err)
{
	struct nand_ftl_ctx *c = nand_ftl_ctx_of(n);

	bk_err_t ret = bk_qspi_flash_nand_block_erase(c->id, nand_ftl_phys_block(c, b));
	/* Erase invalidates every cached metadata entry of this block. */
	nand_meta_cache_invalidate_block(c, b);
	if (ret != BK_OK) {
		dhara_set_error(err, DHARA_E_BAD_BLOCK);
		return -1;
	}
	/* Force the marker to be re-read once per erase, so a block that starts
	 * failing its marker read in the field is retired early again. */
	nand_ftl_good_clear(c, b);
	return 0;
}

int dhara_nand_prog(const struct dhara_nand *n, dhara_page_t p,
		    const uint8_t *data, dhara_error_t *err)
{
	struct nand_ftl_ctx *c = nand_ftl_ctx_of(n);

	bk_err_t ret = dhara_nand_page_prog(c->id, nand_ftl_phys_page(c, p), 0,
					    data, NAND_FTL_PAGE_SIZE);
	/* The target page changed, so its cached metadata is stale. */
	nand_meta_cache_invalidate_page(c, (uint32_t)p);
	if (ret != BK_OK) {
		dhara_set_error(err, DHARA_E_BAD_BLOCK);
		return -1;
	}
	return 0;
}

int dhara_nand_is_free(const struct dhara_nand *n, dhara_page_t p)
{
	struct nand_ftl_ctx *c = nand_ftl_ctx_of(n);
	bool erased = false;

	if (bk_qspi_flash_nand_page_is_erased(c->id, nand_ftl_phys_page(c, p), &erased) != BK_OK) {
		/* Ambiguous: report "not free" so the journal never mistakes a
		 * troubled page for the erased write frontier. */
		return 0;
	}
	return erased ? 1 : 0;
}

int dhara_nand_read(const struct dhara_nand *n, dhara_page_t p,
		    size_t offset, size_t length,
		    uint8_t *data, dhara_error_t *err)
{
	struct nand_ftl_ctx *c = nand_ftl_ctx_of(n);
	/* read_meta signature: non-zero in-page offset with a single DHARA_META_SIZE. */
	bool is_meta = (length == DHARA_META_SIZE) && (offset != 0);

	if (is_meta) {
		const uint8_t *hit = nand_meta_cache_lookup(c, (uint32_t)p, (uint32_t)offset);
		if (hit) {
			os_memcpy(data, hit, DHARA_META_SIZE);
			return 0;
		}
	}

	bk_err_t ret = dhara_nand_page_read(c->id, nand_ftl_phys_page(c, p),
						    (uint32_t)offset, data, (uint32_t)length);
	if (ret == BK_ERR_QSPI_NAND_ECC_FAIL) {
		dhara_set_error(err, DHARA_E_ECC);
		return -1;
	}
	if (ret != BK_OK) {
		dhara_set_error(err, DHARA_E_ECC);
		return -1;
	}
	if (is_meta) {
		nand_meta_cache_store(c, (uint32_t)p, (uint32_t)offset, data);
	}
	return 0;
}

int dhara_nand_copy(const struct dhara_nand *n,
		    dhara_page_t src, dhara_page_t dst, dhara_error_t *err)
{
	struct nand_ftl_ctx *c = nand_ftl_ctx_of(n);

	bk_err_t ret = dhara_nand_page_read(c->id, nand_ftl_phys_page(c, src), 0,
						    c->copy_buf, NAND_FTL_PAGE_SIZE);
	if (ret == BK_ERR_QSPI_NAND_ECC_FAIL) {
		dhara_set_error(err, DHARA_E_ECC);
		return -1;
	}
	if (ret != BK_OK) {
		dhara_set_error(err, DHARA_E_ECC);
		return -1;
	}

	ret = dhara_nand_page_prog(c->id, nand_ftl_phys_page(c, dst), 0,
				    c->copy_buf, NAND_FTL_PAGE_SIZE);
	/* The target page changed, so its cached metadata is stale. */
	nand_meta_cache_invalidate_page(c, (uint32_t)dst);
	if (ret != BK_OK) {
		dhara_set_error(err, DHARA_E_BAD_BLOCK);
		return -1;
	}
	return 0;
}

#endif /* CONFIG_DHARA_FTL */

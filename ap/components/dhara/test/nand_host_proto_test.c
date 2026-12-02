// Copyright 2025 Beken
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
 * Host-side unit test for nand_host_proto.c (frame parser and CRC-32).
 * Build and run with test/run_host_test.sh; it needs
 * no SDK headers, cross compiler or hardware.
 */

#include <stdio.h>
#include <string.h>

#include "nand_host_proto.h"

#define CHECK(cond) do {                                                    \
	if (!(cond)) {                                                      \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
		return 1;                                                   \
	}                                                                   \
} while (0)

/* ------------------------------------------------------------------------- */
/* Deterministic byte source                                                 */
/* ------------------------------------------------------------------------- */

struct byte_src {
	const uint8_t *data;
	size_t         len;
	size_t         pos;
};

static int src_getc(void *ctx, uint32_t timeout_ms)
{
	struct byte_src *s = (struct byte_src *)ctx;

	(void)timeout_ms;
	if (s->pos >= s->len) {
		return -1;
	}
	return s->data[s->pos++];
}

static uint32_t src_now(void *ctx)
{
	(void)ctx;
	/* Constant clock: the byte source, not the clock, decides the outcome. */
	return 1000u;
}

/* Reference CRC-32 (reflected, init 0xFFFFFFFF, no final xor), bit by bit so
 * the test does not trust the table under test. */
static uint32_t ref_crc32(uint32_t crc, const uint8_t *buf, size_t len)
{
	while (len-- != 0) {
		crc ^= *buf++;
		for (int i = 0; i < 8; i++) {
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
		}
	}
	return crc;
}

/* ------------------------------------------------------------------------- */
/* Frame parser                                                              */
/* ------------------------------------------------------------------------- */

static int test_short_frame(void)
{
	/* ASCII noise before the header must be discarded. */
	static const uint8_t frame[] = "AT\r\n" "\x01\xE0\xFC" "\x03" "\x07\x11\x22";
	struct byte_src src = { frame, sizeof(frame) - 1, 0 };
	na_frame_io_t io = { src_getc, src_now, &src };
	uint8_t body[NA_HOST_MAX_CMD_BODY];
	uint8_t cmd = 0;
	const uint8_t *payload = NULL;
	uint16_t plen = 0;
	bool is_long = true;

	CHECK(na_host_read_frame(&io, body, &cmd, &payload, &plen, &is_long) == 0);
	CHECK(cmd == 0x07);
	CHECK(plen == 2);
	CHECK(!is_long);
	CHECK(payload[0] == 0x11 && payload[1] == 0x22);
	return 0;
}

static int test_long_frame(void)
{
	uint8_t frame[7 + NA_HOST_MAX_CMD_BODY];
	struct byte_src src;
	na_frame_io_t io;
	uint8_t body[NA_HOST_MAX_CMD_BODY];
	uint8_t cmd = 0;
	const uint8_t *payload = NULL;
	uint16_t plen = 0;
	bool is_long = false;

	frame[0] = 0x01;
	frame[1] = 0xE0;
	frame[2] = 0xFC;
	frame[3] = 0xFF;
	frame[4] = 0xF4;
	frame[5] = (uint8_t)NA_HOST_MAX_CMD_BODY;
	frame[6] = (uint8_t)(NA_HOST_MAX_CMD_BODY >> 8);
	frame[7] = 0x07; /* cmd */
	for (uint32_t i = 1; i < NA_HOST_MAX_CMD_BODY; i++) {
		frame[7 + i] = (uint8_t)(i * 3u);
	}
	src.data = frame;
	src.len = sizeof(frame);
	src.pos = 0;
	io.getc = src_getc;
	io.now_ms = src_now;
	io.ctx = &src;

	CHECK(na_host_read_frame(&io, body, &cmd, &payload, &plen, &is_long) == 0);
	CHECK(is_long);
	CHECK(cmd == 0x07);
	CHECK(plen == NA_HOST_MAX_PAYLOAD);
	CHECK(payload[0] == 1u * 3u);
	CHECK(payload[NA_HOST_MAX_PAYLOAD - 1] ==
	      (uint8_t)(NA_HOST_MAX_PAYLOAD * 3u));
	return 0;
}

static int test_truncated_body(void)
{
	/* Header + len 100, then only 50 bytes: a mid-frame stall is -2 so the
	 * session can resynchronise instead of ending. */
	static uint8_t frame[3 + 1 + 50];
	struct byte_src src;
	na_frame_io_t io;
	uint8_t body[NA_HOST_MAX_CMD_BODY];
	uint8_t cmd;
	const uint8_t *payload;
	uint16_t plen;
	bool is_long;

	frame[0] = 0x01;
	frame[1] = 0xE0;
	frame[2] = 0xFC;
	frame[3] = 100;
	memset(frame + 4, 0x5A, 50);
	src.data = frame;
	src.len = sizeof(frame);
	src.pos = 0;
	io.getc = src_getc;
	io.now_ms = src_now;
	io.ctx = &src;

	CHECK(na_host_read_frame(&io, body, &cmd, &payload, &plen, &is_long) == -2);
	return 0;
}

static int test_resync_after_bad_length(void)
{
	/* A zero length and a bad long marker must both be skipped, and the valid
	 * short frame that follows must still be parsed. */
	static const uint8_t frame[] = {
		0x01, 0xE0, 0xFC, 0x00,                    /* len 0: resync */
		0x01, 0xE0, 0xFC, 0xFF, 0x00,              /* FF but no F4: resync */
		0x01, 0xE0, 0xFC, 0x02, 0xBC, 0x00,        /* valid short frame */
	};
	struct byte_src src = { frame, sizeof(frame), 0 };
	na_frame_io_t io = { src_getc, src_now, &src };
	uint8_t body[NA_HOST_MAX_CMD_BODY];
	uint8_t cmd = 0;
	const uint8_t *payload = NULL;
	uint16_t plen = 0;
	bool is_long = false;

	CHECK(na_host_read_frame(&io, body, &cmd, &payload, &plen, &is_long) == 0);
	CHECK(cmd == 0xBC);
	CHECK(plen == 1);
	CHECK(!is_long);
	CHECK(payload[0] == 0x00);
	return 0;
}

static int test_no_frame(void)
{
	static const uint8_t noise[] = "hello";
	struct byte_src src = { noise, sizeof(noise) - 1, 0 };
	na_frame_io_t io = { src_getc, src_now, &src };
	uint8_t body[NA_HOST_MAX_CMD_BODY];
	uint8_t cmd;
	const uint8_t *payload;
	uint16_t plen;
	bool is_long;

	CHECK(na_host_read_frame(&io, body, &cmd, &payload, &plen, &is_long) == -1);
	return 0;
}

/* ------------------------------------------------------------------------- */
/* CRC-32 (reflected, init 0xFFFFFFFF, no final xor)                         */
/* ------------------------------------------------------------------------- */

static void fill(uint8_t *buf, size_t len, uint32_t seed)
{
	for (size_t i = 0; i < len; i++) {
		buf[i] = (uint8_t)(i * seed + 3u);
	}
}

static int test_crc32(void)
{
	uint8_t buf[512];

	fill(buf, sizeof(buf), 7);
	na_crc32_init();
	CHECK(na_crc32_ver2(0xFFFFFFFFu, buf, sizeof(buf)) ==
	      ref_crc32(0xFFFFFFFFu, buf, sizeof(buf)));
	/* Chaining must match a single pass. */
	CHECK(na_crc32_ver2(na_crc32_ver2(0xFFFFFFFFu, buf, 100),
			   buf + 100, sizeof(buf) - 100) ==
	      ref_crc32(0xFFFFFFFFu, buf, sizeof(buf)));
	return 0;
}

int main(void)
{
	int failures = 0;

	failures += test_short_frame();
	failures += test_long_frame();
	failures += test_truncated_body();
	failures += test_resync_after_bad_length();
	failures += test_no_frame();
	failures += test_crc32();

	if (failures != 0) {
		printf("%d test(s) failed\n", failures);
		return 1;
	}
	printf("all nand_host_proto tests passed\n");
	return 0;
}

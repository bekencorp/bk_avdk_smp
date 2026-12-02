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
 * Host protocol helpers shared by the factory NAND agent.
 *
 * Everything here is free of SDK and hardware dependencies (only stdint /
 * stdbool / stddef), so the frame parser and CRC-32 can be compiled and tested
 * on a PC (see test/nand_host_proto_test.c).
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------- */
/* Host frames                                                               */
/* ------------------------------------------------------------------------- */

#define NA_HOST_HEADER_0        0x01u
#define NA_HOST_HEADER_1        0xE0u
#define NA_HOST_HEADER_2        0xFCu
#define NA_HOST_LONG_0          0xFFu
#define NA_HOST_LONG_1          0xF4u

/* No host activity within this window ends the session. */
#define NA_FRAME_TIMEOUT_MS     30000u
/* Once a frame header has been seen, the body must arrive within this window.
 * A dropped byte mid-frame (the host will not send more because it waits for
 * our ACK) would otherwise stall the read until the 30 s frame deadline and
 * swallow every host retry, killing the session. Aborting just this frame lets
 * the session resynchronise and accept the host's retransmit. Sized above one
 * whole 4 KiB frame at the slowest supported baud. */
#define NA_BODY_TIMEOUT_MS      2000u

#define NA_HOST_MAX_PAYLOAD     4100u   /* 4B address + 4096B data */
#define NA_HOST_MAX_CMD_BODY    4101u   /* cmd + payload */

/* Byte transport used by the parser: one byte or a negative value on timeout,
 * and a millisecond clock for the two deadlines above. */
typedef struct {
	int      (*getc)(void *ctx, uint32_t timeout_ms);
	uint32_t (*now_ms)(void *ctx);
	void     *ctx;
} na_frame_io_t;

/*
 * Read one complete host frame into @p body (at least NA_HOST_MAX_CMD_BODY
 * bytes). The frame families are:
 *
 *   01 E0 FC [len] [cmd] [payload]                    (short)
 *   01 E0 FC FF F4 [len_lo len_hi] [cmd] [payload]    (long)
 *
 * Everything before 01 E0 FC is discarded: the host first sends ASCII
 * preparation commands that this agent must ignore.
 *
 * Returns 0 on a parsed frame, -1 when no frame header arrived before the
 * frame deadline, and -2 when a header matched but the body stalled (the
 * caller should resynchronise and keep the session alive).
 */
int na_host_read_frame(const na_frame_io_t *io, uint8_t *body,
		       uint8_t *cmd, const uint8_t **payload,
		       uint16_t *plen, bool *is_long);

/* ------------------------------------------------------------------------- */
/* CRC-32 (reflected, init 0xFFFFFFFF, no final xor) - matches host crc32_ver2 */
/* ------------------------------------------------------------------------- */

void na_crc32_init(void);
uint32_t na_crc32_ver2(uint32_t crc, const uint8_t *buf, uint32_t len);

#ifdef __cplusplus
}
#endif

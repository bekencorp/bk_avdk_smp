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
 * Host protocol helpers (frame parser, CRC-32).
 *
 * Kept free of SDK and hardware dependencies so it can be exercised on a PC;
 * see test/nand_host_proto_test.c.
 */

#include "nand_host_proto.h"

/* ------------------------------------------------------------------------- */
/* Host frame layer                                                          */
/* ------------------------------------------------------------------------- */

static int na_getc_deadline(const na_frame_io_t *io, uint32_t deadline)
{
	int32_t left = (int32_t)(deadline - io->now_ms(io->ctx));

	if (left <= 0) {
		return -1;
	}
	return io->getc(io->ctx, (uint32_t)left);
}

int na_host_read_frame(const na_frame_io_t *io, uint8_t *body,
		       uint8_t *cmd, const uint8_t **payload,
		       uint16_t *plen, bool *is_long)
{
	uint32_t deadline = io->now_ms(io->ctx) + NA_FRAME_TIMEOUT_MS;

	for (;;) {
		uint8_t w0 = 0, w1 = 0, w2 = 0;

		/* Resynchronise on the three-byte host header. ASCII
		 * preparation commands sent before 0xBB are discarded here. */
		for (;;) {
			int c = na_getc_deadline(io, deadline);

			if (c < 0) {
				return -1;
			}
			w0 = w1;
			w1 = w2;
			w2 = (uint8_t)c;
			if (w0 == NA_HOST_HEADER_0 && w1 == NA_HOST_HEADER_1 &&
			    w2 == NA_HOST_HEADER_2) {
				break;
			}
		}

		for (;;) {
			/* Body/prefix bytes after a matched header use a shorter deadline:
			 * a mid-frame stall is a lost frame, not idle time, so abort it
			 * (return -2) and let the session resync instead of ending the
			 * whole session. */
			uint32_t body_deadline = io->now_ms(io->ctx) + NA_BODY_TIMEOUT_MS;
			int first = na_getc_deadline(io, body_deadline);
			uint16_t len;

			if (first < 0) {
				return -2;
			}

			if ((uint8_t)first == NA_HOST_LONG_0) {
				int second = na_getc_deadline(io, body_deadline);

				if (second < 0) {
					return -2;
				}
				if ((uint8_t)second != NA_HOST_LONG_1) {
					break; /* resynchronise */
				}

				int lo = na_getc_deadline(io, body_deadline);
				int hi = na_getc_deadline(io, body_deadline);

				if (lo < 0 || hi < 0) {
					return -2;
				}
				len = (uint16_t)((uint8_t)lo |
						 ((uint16_t)(uint8_t)hi << 8));
				if (len == 0 || len > NA_HOST_MAX_CMD_BODY) {
					break; /* resynchronise */
				}
				*is_long = true;
			} else {
				len = (uint16_t)(uint8_t)first;
				if (len == 0) {
					break; /* resynchronise */
				}
				*is_long = false;
			}

			for (uint16_t i = 0; i < len; i++) {
				int c = na_getc_deadline(io, body_deadline);

				if (c < 0) {
					return -2;
				}
				body[i] = (uint8_t)c;
			}

			*cmd = body[0];
			*payload = body + 1;
			*plen = (uint16_t)(len - 1u);
			return 0;
		}
	}
}

/* ------------------------------------------------------------------------- */
/* CRC-32 (reflected, init 0xFFFFFFFF, no final xor) - matches host crc32_ver2 */
/* ------------------------------------------------------------------------- */

static uint32_t s_crc_table[256];

void na_crc32_init(void)
{
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;

		for (uint32_t b = 0; b < 8; b++) {
			c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
		}
		s_crc_table[i] = c;
	}
}

uint32_t na_crc32_ver2(uint32_t crc, const uint8_t *buf, uint32_t len)
{
	while (len-- != 0) {
		crc = (crc >> 8) ^ s_crc_table[(crc ^ *buf++) & 0xFFu];
	}
	return crc;
}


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

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <common/bk_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Factory-only agent that speaks the host tool's existing QSPI NAND
 * provisioning frames (App short frames, BootROM basic frames and BootROM
 * flash long frames) and writes the host-supplied 4KB chunks through the
 * Dhara FTL. The host address is mapped to a 512B logical sector:
 *
 *     lba = addr / BK_NAND_FTL_SECTOR_SIZE
 *
 * The agent runs on the core that owns UART0 (the CP factory image): the CLI
 * command mutes the console and runs the host protocol session itself. */
int bk_nand_host_agent_init(void);

/* Boot-path bring-up. Must run from a task with a large enough stack (16KB):
 * bk_nand_ftl_init() probes the QSPI part and scans the Dhara journal. Under
 * CONFIG_NAND_FACTORY_WIPE it also erases the whole FTL partition. */
bk_err_t bk_nand_host_agent_prepare(void);

/* Allow the CLI to open a session. Call only after bk_nand_host_agent_prepare()
 * succeeded, so a wipe or a failed FTL bring-up cannot be raced by the host. */
void bk_nand_host_agent_ready(void);

/* The CLI command owns UART0 for the duration of a session and runs the host
 * protocol in the agent's dedicated task, so no mailbox handoff is used. */
#include <driver/uart.h>
bool bk_nand_host_agent_is_ready(void);
int bk_nand_host_agent_session(uint32_t baud);

/* UART0 RX interrupt callback that drains the hardware FIFO into the session's
 * 8 KiB software ring (7258 bk_download style). The CLI takes the RX path from
 * the shell with bk_uart_take_rx_isr() for the duration of a session. */
void bk_nand_host_agent_rx_isr(uart_id_t id, void *param);
/* Reset the ring before enabling the RX interrupt. */
void bk_nand_host_agent_rx_start(void);

/* Transport counters for the just-finished session, printed once the console
 * is back. They tell a lost-byte transport (drops/resyncs) apart from a host
 * that never sent the frame, without a live debug channel. */
typedef struct {
	uint32_t rx_bytes;     /* bytes drained from the UART FIFO by the ISR */
	uint32_t ring_drops;   /* bytes dropped because the ring was full */
	uint32_t frames;       /* complete host frames parsed */
	uint32_t resyncs;      /* frames aborted mid-body */
	uint32_t writes;       /* 4 KiB write commands accepted */
	uint32_t write_fails;  /* 4 KiB write commands rejected/failed */
	uint32_t capacity_sectors;  /* FTL logical sectors (512B) this session saw */
	uint32_t capacity_rejects;  /* 4 KiB writes rejected as past that capacity */
} bk_nand_agent_stats_t;

void bk_nand_host_agent_get_stats(bk_nand_agent_stats_t *out);

#ifdef __cplusplus
}
#endif

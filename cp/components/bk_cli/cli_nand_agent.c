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
 * CP-side factory NAND provisioning command.
 *
 * UART0 belongs to the CP and the factory CP image also owns the QSPI NAND FTL
 * (the agent sources live in the AP tree but are compiled into this image), so
 * the command runs the host protocol session directly: the console is muted,
 * the session baud is set, the agent task is started, and the console is
 * restored when it returns.
 */

#include "cli.h"
#include "shell_drv.h"
#include "nand_host_agent.h"

#if CONFIG_FACTORY_NAND_AGENT

#if CONFIG_AT || CONFIG_WIFI6_IP_DEBUG
#error "CONFIG_FACTORY_NAND_AGENT requires CONFIG_AT=n and CONFIG_WIFI6_IP_DEBUG=n"
#endif

#include <components/system.h>
#include <components/shell_task.h>
#include <components/log.h>
#include <driver/int.h>
#include <driver/uart.h>
#include <os/os.h>
#include "sys_driver.h"

#define NA_UART_PORT            CONFIG_UART_PRINT_PORT
#define NA_DEFAULT_BAUD         2000000u
/* The 7258 download transport and the BK7259 BL2 download both service the RX
 * FIFO at 32 bytes (UART_RX_FIFO_THRESHOLD is 64 here). At 2 Mbps 32 bytes is
 * 160 us, which is the window the ISR has to get in, so keep the smaller
 * block: more interrupts, much more margin against a delayed interrupt. */
#define NA_SESSION_RX_FIFO_THRESHOLD 32u

static volatile bool s_in_session;
static bool          s_session_done;

static void na_uart_drain(void)
{
	uint8_t tmp[32];

	while (bk_uart_read_bytes(NA_UART_PORT, tmp, sizeof(tmp), 0) > 0) {
	}
}

static void na_console_mute(void)
{
	bk_set_printf_enable(0);
	shell_echo_set(0);
	shell_set_log_level(0);

	/* Re-initialise UART0 cleanly, following the proven 7258 bk_download
	 * transport (dl_main.c: deinit -> init -> open). bk_uart_init() returns
	 * early when the port is already initialised, so the console has to be
	 * torn down first: otherwise the session inherits the console's clock
	 * source, divider and FIFO configuration instead of this one. */
	(void)bk_uart_set_enable_rx(NA_UART_PORT, 0);
	(void)bk_uart_set_enable_tx(NA_UART_PORT, 0);
	(void)bk_uart_disable_rx_interrupt(NA_UART_PORT);
	(void)bk_uart_deinit(NA_UART_PORT);
	{
		uart_config_t cfg = {
			.baud_rate = UART_BAUD_RATE,
			.data_bits = UART_DATA_8_BITS,
			.parity = UART_PARITY_NONE,
			.stop_bits = UART_STOP_BITS_1,
			.flow_ctrl = UART_FLOWCTRL_DISABLE,
			.src_clk = UART_SCLK_XTAL_26M,
		};

		(void)bk_uart_init(NA_UART_PORT, &cfg);
	}
	(void)bk_uart_set_enable_rx(NA_UART_PORT, 1);
	(void)bk_uart_set_enable_tx(NA_UART_PORT, 1);
	(void)bk_uart_set_rx_full_threshold(NA_UART_PORT, NA_SESSION_RX_FIFO_THRESHOLD);
	(void)bk_uart_set_rx_timeout(NA_UART_PORT, UART_RX_STOP_DETECT_TIME_32_BITS);

	(void)bk_uart_disable_rx_interrupt(NA_UART_PORT);
	(void)bk_uart_take_rx_isr(NA_UART_PORT, bk_nand_host_agent_rx_isr, NULL);
	bk_nand_host_agent_rx_start();

	/* The session task is pinned to CPU0, so UART0's RX interrupt must be
	 * routed there as well: the CP has per-core D-cache with no coherency, so
	 * an ISR filling the session ring from CPU1 would leave CPU0 polling stale
	 * or torn head/tail values. bk_uart_init() above only enables the source on
	 * whichever core runs this shell task (tskNO_AFFINITY), and bk_uart_deinit()
	 * only clears that same core, so a previous session muted from CPU1 can
	 * leave CPU1's enable bit set. Force the route to CPU0 and drop the other
	 * core's bit so exactly one core ever drains the FIFO. */
	sys_drv_set_int_en(CPU1_CORE_ID, INT_SRC_UART0, 0);
	sys_drv_set_int_en(CPU0_CORE_ID, INT_SRC_UART0, 1);

	(void)bk_uart_enable_rx_interrupt(NA_UART_PORT);

	(void)bk_uart_disable_tx_interrupt(NA_UART_PORT);
	bk_uart_wait_tx_over(NA_UART_PORT);
}

static void na_console_restore(void)
{
	(void)bk_uart_set_baud_rate(NA_UART_PORT, UART_BAUD_RATE);

	/* Put the FIFO thresholds back to the boot defaults: mute() lowered RX to
	 * NA_SESSION_RX_FIFO_THRESHOLD and the agent lowered TX to 1 for the
	 * session, so leaving them would make the shell interrupt per byte. */
	(void)bk_uart_set_rx_full_threshold(NA_UART_PORT, UART_RX_FIFO_THRESHOLD);
	(void)bk_uart_set_tx_empty_threshold(NA_UART_PORT, UART_TX_FIFO_THRESHOLD);

	/* Stop RX buffering, give the RX path back to the shell, then drain any
	 * residue so the shell does not interpret it as a command. */
	(void)bk_uart_disable_rx_interrupt(NA_UART_PORT);
	(void)bk_uart_recover_rx_isr(NA_UART_PORT);
	(void)bk_uart_enable_rx_interrupt(NA_UART_PORT);
	rtos_delay_milliseconds(5);
	na_uart_drain();
#if (CONFIG_SHELL_ASYNCLOG || CONFIG_BKREG)
	/* The shell has its own ring buffer fed by its UART ISR; drop anything
	 * that was latched while the agent owned the UART. */
	(void)shell_uart.dev_drv->io_ctrl(&shell_uart, SHELL_IO_CTRL_RX_RESET, NULL);
#endif

	(void)bk_uart_enable_tx_interrupt(NA_UART_PORT);

	bk_set_printf_enable(1);
	shell_echo_set(1);
	shell_set_log_level(BK_LOG_LEVEL);
}

static void nand_agent_usage(void)
{
	CLI_LOGI("nand_agent [baud] - run the QSPI NAND provisioning agent on UART0\r\n");
	CLI_LOGI("  baud: session baud rate, default %u\r\n", NA_DEFAULT_BAUD);
}

static int nand_agent_session(uint32_t baud, bool announce)
{
	uint8_t sync_mode;
	int ret = -1;

	if (s_in_session) {
		CLI_LOGE("nand_agent: session already active\r\n");
		return -1;
	}

	if (s_session_done) {
		/* The host retries this command until it sees OK; when the answer is
		 * delayed, one duplicate can stay queued in the shell buffer. Do not
		 * let it open a second, host-less session after a real one. */
		CLI_LOGE("nand_agent: session already done, reboot to run again\r\n");
		return -1;
	}

	if (!bk_nand_host_agent_is_ready()) {
		/* Keep the console alive and let the host send the command again
		 * instead of muting for a session the FTL cannot serve yet. */
		if (announce) {
			CLI_LOGI("BUSY\r\n");
		}
		return -1;
	}

	if (announce) {
		/* Acknowledge on the console before muting it; the host waits for
		 * this token before switching to the session baud rate. Print
		 * synchronously because the shell log path is queued when
		 * CONFIG_SHELL_ASYNCLOG is on. The short delay lets anything
		 * queued before this command drain at the current baud instead of
		 * leaking into the session. */
		sync_mode = (uint8_t)bk_get_printf_sync();
		bk_set_printf_sync(1);
		CLI_LOGI("OK\r\n");
		bk_uart_wait_tx_over(NA_UART_PORT);
		rtos_delay_milliseconds(20);
		bk_set_printf_sync(sync_mode);
	}

	na_console_mute();

	if (bk_uart_set_baud_rate(NA_UART_PORT, baud) != BK_OK) {
		CLI_LOGE("nand_agent: set baud %u failed\r\n", baud);
		goto restore;
	}

	s_in_session = true;
	ret = bk_nand_host_agent_session(baud);
	s_in_session = false;
	s_session_done = true;

restore:
	na_console_restore();

	if (announce) {
		bk_nand_agent_stats_t st;

		bk_nand_host_agent_get_stats(&st);
		CLI_LOGI("nand_agent: rx=%u drop=%u frames=%u resync=%u wr=%u wrfail=%u\r\n",
			 st.rx_bytes, st.ring_drops, st.frames, st.resyncs,
			 st.writes, st.write_fails);
		CLI_LOGI("nand_agent: capacity=%u sectors (%u KiB) capfail=%u\r\n",
			 st.capacity_sectors, st.capacity_sectors / 2u,
			 st.capacity_rejects);
		if (st.capacity_rejects != 0) {
			/* The packager reserves a fixed bad-block budget; reaching this
			 * means the FTL retired more blocks than that budget, so the image
			 * tail no longer fits. Say so instead of leaving the host with an
			 * opaque 0x06 status and a bare "did not complete". */
			CLI_LOGE("nand_agent: image exceeds the FTL capacity: this part "
				 "retired more bad blocks than the packaging budget\r\n");
		}
		/* No pass/fail here: the image size is not known on the device, so a
		 * host that aborts after the first verified interval looks finished.
		 * Report only what the device can prove; the PC tool compares every
		 * interval it sent and owns the verdict. */
		if (ret == 0) {
			CLI_LOGI("nand_agent: done (PC verdict is authoritative)\r\n");
		} else {
			CLI_LOGE("nand_agent: session did not complete\r\n");
		}
	}

	return ret == 0 ? 0 : -1;
}

static void nand_agent_cmd(char *pcWriteBuffer, int xWriteBufferLen, int argc, char **argv)
{
	uint32_t baud = NA_DEFAULT_BAUD;

	(void)pcWriteBuffer;
	(void)xWriteBufferLen;

	if (argc >= 2) {
		if (os_strcmp(argv[1], "help") == 0) {
			nand_agent_usage();
			return;
		}
		baud = (uint32_t)os_strtoul(argv[1], NULL, 0);
		if (baud < 115200u || baud > 3250000u) {
			CLI_LOGE("invalid baud %u\r\n", baud);
			return;
		}
	}

	(void)nand_agent_session(baud, true);
}

static const struct cli_command s_nand_agent_commands[] = {
	{"nand_agent", "nand_agent [baud]", nand_agent_cmd},
};

int cli_nand_agent_init(void)
{
	int ret = cli_register_commands(s_nand_agent_commands,
					sizeof(s_nand_agent_commands) /
					sizeof(s_nand_agent_commands[0]));

	return ret;
}

#endif /* CONFIG_FACTORY_NAND_AGENT */

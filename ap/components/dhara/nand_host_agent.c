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
 * Factory UART agent for the host tool's existing QSPI NAND provisioning
 * protocol (App short frames, BootROM basic short frames and BootROM flash
 * long frames).
 *
 * The host is not modified: it still sends 0xBB/0xBC to enter outer mode,
 * 0x00/0x03/0x0E/0x0F for the link, 0x07/0xE7 for each 4KB write and
 * 0x10/0x13 for the final CRC. This agent translates every 4KB host address
 * to a Dhara FTL logical sector and writes through bk_nand_ftl_write().
 *
 *     lba = host_addr / BK_NAND_FTL_SECTOR_SIZE
 *
 * The agent runs on the core that owns UART0 (the CP in the factory image):
 * the console is muted, the line rate is switched to the agreed baud rate and
 * the UART RX interrupt (routed to that same core by the CLI) feeds a ring
 * buffer that the session task polls.
 */

#include <common/bk_include.h>

#if CONFIG_NAND_HOST_AGENT

#include <os/os.h>
#include <driver/nand_ftl.h>
#include <driver/qspi_flash.h>
#include <driver/uart.h>
#include <components/system.h>
#include <soc/soc.h>

#ifndef NA_UART_PORT
#define NA_UART_PORT            CONFIG_UART_PRINT_PORT
#endif

#include "nand_host_agent.h"
#include "nand_host_proto.h"

#define NA_TAG                  "nand_host_agent"
#define NA_QSPI_ID              QSPI_ID_0

/* The polled helpers below address UART0's register block directly, while the
 * driver calls use NA_UART_PORT. They must name the same port or the session
 * would program one UART and poll another. */
#if (NA_UART_PORT != 0)
#error "nand_host_agent: the UART register offsets are hardcoded for UART0"
#endif

/* UART0 register offsets (see soc/bk7259_ap/soc/uart_struct.h). */
#define NA_UART_CFG             (SOC_UART0_REG_BASE + 0x10)
#define NA_UART_FIFO_CONFIG     (SOC_UART0_REG_BASE + 0x14)
#define NA_UART_FIFO_STATUS     (SOC_UART0_REG_BASE + 0x18)
#define NA_UART_FIFO_PORT       (SOC_UART0_REG_BASE + 0x1C)

#define NA_FIFO_TX_EMPTY        (1u << 17)
#define NA_FIFO_TX_FULL         (1u << 16)
#define NA_FIFO_WR_READY        (1u << 20)
#define NA_FIFO_RD_READY        (1u << 21)

#define NA_TX_GUARD             1000000u

#define NA_HOST_CMD_ENTER       0xBBu
#define NA_HOST_CMD_CONFIRM     0xBCu
#define NA_HOST_CMD_LINKCHECK   0x00u
#define NA_HOST_CMD_CHIPID      0x03u
#define NA_HOST_CMD_READ_MID    0x0Eu
#define NA_HOST_CMD_SET_BAUD    0x0Fu
#define NA_HOST_CMD_WRITE4K     0x07u
#define NA_HOST_CMD_WRITE4K_EXT 0xE7u
#define NA_HOST_CMD_CRC         0x10u
#define NA_HOST_CMD_CRC_EXT     0x13u

#define NA_HOST_STATUS_OK       0x00u
#define NA_HOST_STATUS_TIMEOUT  0x03u
#define NA_HOST_STATUS_PARAM    0x06u
#define NA_HOST_STATUS_UNKNOWN  0x07u

#define NA_HOST_IO_SIZE         4096u   /* 8 x 512B sectors */

#define NA_SYNC_INTERVAL_LBA    256u    /* 128 KiB: keep the Dhara journal small */

#ifndef CONFIG_NAND_HOST_AGENT_TASK_PRIORITY
#define CONFIG_NAND_HOST_AGENT_TASK_PRIORITY BEKEN_APPLICATION_PRIORITY
#endif

/* The protocol runs in a dedicated task created once during bring-up, so the
 * session does not depend on the CLI/shell task and does not allocate a thread
 * at handshake time. Its priority only controls how fast it drains the RX ring
 * and answers the host: the UART RX interrupt fills an 8 KiB ring (see below)
 * and the host waits for each ACK before sending the next frame, so a
 * preempted task does not lose bytes, it only adds ACK latency. That is why a
 * moderate priority (BEKEN_APPLICATION_PRIORITY) is enough and the task does
 * not have to outrank the worker/Wi-Fi tasks. */
static beken_semaphore_t s_session_req_sem;
static beken_semaphore_t s_session_done_sem;
static beken_thread_t    s_session_thread;
static volatile int      s_session_rc;

/* Interrupt-fed RX ring, following the proven 7258 bk_download transport
 * (dl_uart.c + dl_protocol.c): the UART0 RX interrupt drains the hardware FIFO
 * into a software ring (the download ring is 4200 bytes, one frame plus
 * margin) and the protocol loop polls that ring without ever blocking. Two
 * properties matter at 2 Mbps and are copied from that design:
 *
 *  - the ISR only moves bytes (status/port register reads, no library calls),
 *    so it finishes well inside the 32-byte service window;
 *  - the consumer polls the ring instead of sleeping on a semaphore, so the
 *    core never idles mid-frame (an idle CPU lets PM lower the clock right
 *    before the next burst).
 *
 * 8 KiB holds two whole host frames, which covers a slow NAND write. */
#define NA_RX_RING_SIZE         8192u
#define NA_RX_RING_MASK         (NA_RX_RING_SIZE - 1u)
static uint32_t          s_rx_ring[NA_RX_RING_SIZE / sizeof(uint32_t)];
static volatile uint32_t s_rx_head;
static volatile uint32_t s_rx_tail;
static volatile uint32_t s_rx_bytes;
static volatile uint32_t s_rx_drops;

static uint8_t  s_body[NA_HOST_MAX_CMD_BODY];
static uint8_t  s_io[NA_HOST_IO_SIZE];

static uint32_t s_sector_count;
static uint32_t s_last_sync_lba;
static uint32_t s_baud;
static uint32_t s_pending_baud;
/* Written by the boot thread (after the factory wipe), read by the session
 * task: the CLI must not mute its console and open a session before this is
 * set, otherwise the host's 0xBB handshake is lost while the wipe (or the FTL
 * bring-up) is still running. */
static volatile bool s_boot_ready;
static bool     s_ftl_ready;
static bool     s_active;
static bool     s_blocked;

/* Session counters, reported on the console after the console is restored.
 * They distinguish "the transport lost bytes" (drops/resyncs) from "the host
 * never sent the frame" (no frames) without needing a live debug channel. */
static uint32_t s_frames;
static uint32_t s_resyncs;
static uint32_t s_writes;
static uint32_t s_write_fails;
/* Writes rejected because the FTL is smaller than the image: the packager
 * reserves a fixed bad-block budget, so a part that retired more blocks than
 * that budget reports fewer sectors and the tail of the image goes past it. */
static uint32_t s_capacity_rejects;

static inline void na_put_u32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t na_get_u32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ------------------------------------------------------------------------- */
/* Polled UART0 access                                                       */
/* ------------------------------------------------------------------------- */

#if CONFIG_TASK_WDT
extern void bk_task_wdt_feed(void);
#endif

/* The session polls UART0 for minutes at a time. Every busy-wait loop below
 * must feed the per-core task watchdog, otherwise the core that runs this
 * task never reaches the idle feed and the WDT asserts mid-transfer (the
 * NOR driver feeds the same WDT around its long erase/program waits). */
static void na_wdt_feed(void)
{
#if CONFIG_TASK_WDT
	static uint32_t last;
	uint32_t now = rtos_get_time();

	if ((uint32_t)(now - last) >= 1000U) {
		last = now;
		bk_task_wdt_feed();
	}
#endif
}

static void na_uart_drain(void)
{
	/* Discard buffered ring plus the hardware FIFO (used before changing the
	 * line rate, when the host is idle). Call with the RX interrupt disabled. */
	uint32_t guard = 0;

	while ((REG_READ(NA_UART_FIFO_STATUS) & NA_FIFO_RD_READY) != 0) {
		(void)REG_READ(NA_UART_FIFO_PORT);
		if (++guard > 100000u) {
			break;
		}
	}
	s_rx_tail = s_rx_head;
}

/* UART0 RX callback. Runs in interrupt context with the driver's software FIFO
 * disabled (bk_uart_take_rx_isr), so it owns the hardware FIFO. Keep this loop
 * register-only, exactly like the 7258 download ISR (dl_uart_isr_handler) and
 * the BK7259 BL2 handler: at 2 Mbps the FIFO fills a 32-byte block every
 * 160 us, which leaves no room for a library call per byte. */
void bk_nand_host_agent_rx_isr(uart_id_t id, void *param)
{
	uint32_t status = REG_READ(NA_UART_FIFO_STATUS);
	uint32_t head = s_rx_head;

	(void)id;
	(void)param;

	while ((status & NA_FIFO_RD_READY) != 0) {
		uint8_t v = (uint8_t)(REG_READ(NA_UART_FIFO_PORT) >> 8);
		uint32_t next = (head + 1u) & NA_RX_RING_MASK;

		if (next == s_rx_tail) {
			/* Ring full: drop instead of overwriting unread bytes. The host
			 * retransmits the frame after its ACK timeout. */
			s_rx_drops++;
		} else {
			((uint8_t *)s_rx_ring)[head] = v;
			head = next;
			s_rx_bytes++;
		}

		status = REG_READ(NA_UART_FIFO_STATUS);
	}

	s_rx_head = head;
}

/* Reset the ring and drain the hardware FIFO before the session starts. */
void bk_nand_host_agent_rx_start(void)
{
	uint32_t guard = 0;

	while ((REG_READ(NA_UART_FIFO_STATUS) & NA_FIFO_RD_READY) != 0) {
		(void)REG_READ(NA_UART_FIFO_PORT);
		if (++guard > 100000u) {
			break;
		}
	}
	s_rx_head = 0;
	s_rx_tail = 0;
	s_rx_bytes = 0;
	s_rx_drops = 0;
	s_frames = 0;
	s_resyncs = 0;
	s_writes = 0;
	s_write_fails = 0;
	s_capacity_rejects = 0;
}

void bk_nand_host_agent_get_stats(bk_nand_agent_stats_t *out)
{
	if (out == NULL) {
		return;
	}
	out->rx_bytes = s_rx_bytes;
	out->ring_drops = s_rx_drops;
	out->frames = s_frames;
	out->resyncs = s_resyncs;
	out->writes = s_writes;
	out->write_fails = s_write_fails;
	out->capacity_sectors = s_sector_count;
	out->capacity_rejects = s_capacity_rejects;
}

/* Poll the ring instead of blocking on a semaphore: the protocol loop is the
 * 7258 download main loop (boot_rx_frm_handler), which never sleeps so the
 * core stays at full speed across a burst and PM cannot drop the clock between
 * two frames. The watchdog is fed from here because the idle task never runs
 * while a session is active. */
static int na_getc(uint32_t timeout_ms)
{
	uint32_t start = rtos_get_time();

	for (;;) {
		if (s_rx_tail != s_rx_head) {
			uint8_t c = ((uint8_t *)s_rx_ring)[s_rx_tail];

			s_rx_tail = (s_rx_tail + 1u) & NA_RX_RING_MASK;
			return (int)c;
		}

		na_wdt_feed();
		if ((uint32_t)(rtos_get_time() - start) >= timeout_ms) {
			return -1;
		}
	}
}

/* Byte source and clock handed to the shared frame parser
 * (nand_host_proto.c), which is kept free of SDK and UART dependencies so it
 * can be unit-tested on a PC. */
static int na_frame_getc(void *ctx, uint32_t timeout_ms)
{
	(void)ctx;
	return na_getc(timeout_ms);
}

static uint32_t na_frame_now(void *ctx)
{
	(void)ctx;
	return rtos_get_time();
}

static const na_frame_io_t s_frame_io = {
	.getc = na_frame_getc,
	.now_ms = na_frame_now,
	.ctx = NULL,
};

static void na_putc(uint8_t c)
{
	uint32_t guard = 0;

	/* The UART TX FIFO is only 8 bytes deep here, so a reply must not be
	 * enqueued back-to-back: the 11-byte long-frame header loses its last
	 * bytes and the host rejects the ACK (it sees a 13/14-byte frame). Wait
	 * for FIFO space before every byte exactly like the BK7259 BL2 download
	 * does (download_uart_write). At 2 Mbps one byte time is 5 us, so a
	 * 15-byte reply still leaves the FIFO in ~75 us. */
	while ((REG_READ(NA_UART_FIFO_STATUS) & NA_FIFO_WR_READY) == 0) {
		if (++guard > NA_TX_GUARD) {
			break;
		}
		na_wdt_feed();
	}

	REG_WRITE(NA_UART_FIFO_PORT, c);
}

static void na_tx_wait_idle(void);

static void na_put_buf(const uint8_t *buf, uint32_t len)
{
	for (uint32_t i = 0; i < len; i++) {
		na_putc(buf[i]);
	}

	/* UART writes can be posted by the bus: flush them with a read of the same
	 * block, then wait for the TX FIFO to drain so the whole reply is on the
	 * wire before we return to polling RX.  Otherwise a short
	 * control reply (e.g. the 0xBB enter echo) can be lost until the next
	 * frame, which the host does not send because it is waiting for the reply. */
	(void)REG_READ(NA_UART_FIFO_STATUS);
	na_tx_wait_idle();
}

static void na_tx_wait_idle(void)
{
	uint32_t guard = 0;

	while ((REG_READ(NA_UART_FIFO_STATUS) & NA_FIFO_TX_EMPTY) == 0) {
		if (++guard > NA_TX_GUARD) {
			break;
		}
		na_wdt_feed();
	}
}

/* The session switches the line rate by scaling the existing divider instead
 * of calling the driver (the console was muted for the session).
 * baud = uart_clk / (clk_div + 1), so the clock source cancels out. */
static bool na_uart_set_baud(uint32_t old_baud, uint32_t new_baud)
{
	uint32_t cfg;
	uint32_t old_div;
	uint64_t div;
	uint32_t new_div;

	if (new_baud == 0 || old_baud == 0) {
		return false;
	}
	if (new_baud == old_baud) {
		return true;
	}

	na_tx_wait_idle();
	/* The RX ISR owns the FIFO in this phase; mask it so the drain really
	 * discards everything that arrived at the old baud rate. */
	(void)bk_uart_disable_rx_interrupt(NA_UART_PORT);
	na_uart_drain();
	(void)bk_uart_enable_rx_interrupt(NA_UART_PORT);

	cfg = REG_READ(NA_UART_CFG);
	old_div = (cfg >> 8) & 0xFFFFu;
	/* Round to the nearest divider. Truncation here biases the actual baud
	 * high: 115200 -> 2000000 with a 26MHz clock truncates 12.96 to 12 and
	 * yields 2.167MHz (+8.3%), which corrupts the upper data bits while the
	 * short control bytes still parse. */
	div = (((uint64_t)(old_div + 1u) * old_baud) + (new_baud / 2u)) / new_baud;
	if (div == 0) {
		div = 1;
	}
	new_div = (uint32_t)(div - 1u);
	if (new_div > 0xFFFFu) {
		new_div = 0xFFFFu;
	}

	cfg = (cfg & ~(0xFFFFu << 8)) | ((new_div & 0xFFFFu) << 8);
	REG_WRITE(NA_UART_CFG, cfg);
	return true;
}

/* ------------------------------------------------------------------------- */
/* FTL helpers                                                               */
/* ------------------------------------------------------------------------- */

static bool na_ftl_ensure(void)
{
	if (s_ftl_ready) {
		return true;
	}

	/* The boot path owns FTL bring-up: bk_nand_host_agent_prepare() runs it
	 * from the 16KB boot task before bk_nand_host_agent_ready() lets the CLI
	 * open a session. bk_nand_ftl_init() needs that stack for the QSPI probe
	 * and the Dhara journal scan, so never initialise it from this task. */
	if (!bk_nand_ftl_is_inited(NA_QSPI_ID)) {
		return false;
	}

	s_sector_count = bk_nand_ftl_sector_count(NA_QSPI_ID);
	if (s_sector_count == 0) {
		return false;
	}

	s_ftl_ready = true;
	return true;
}

#if CONFIG_NAND_FACTORY_WIPE
/* Standalone wipe firmware: erase the whole FTL partition once. Runs from the
 * boot path's 16KB task, before the agent can accept a session, so no host
 * write can race with the erase. */
static bk_err_t na_factory_wipe(void)
{
	bk_err_t wipe_ret;
	uint32_t start = rtos_get_time();

	BK_LOGI(NA_TAG, "factory wipe: starting\r\n");
	wipe_ret = bk_nand_ftl_wipe(NA_QSPI_ID);
	BK_LOGI(NA_TAG, "factory wipe: done, wipe=%d elapsed=%u ms\r\n",
		wipe_ret, (unsigned)(rtos_get_time() - start));
	return wipe_ret;
}
#endif

bk_err_t bk_nand_host_agent_prepare(void)
{
	bk_err_t ret;

	/* QSPI probe + Dhara journal scan need the boot path's 16KB task stack,
	 * never the session task. */
	ret = bk_nand_ftl_init(NA_QSPI_ID);
	if (ret != BK_OK) {
		BK_LOGE(NA_TAG, "FTL init failed: %d\r\n", ret);
		return ret;
	}

#if CONFIG_NAND_FACTORY_WIPE
	ret = na_factory_wipe();
	if (ret != BK_OK) {
		/* Leave s_boot_ready false so the CLI keeps answering BUSY and the
		 * host retries instead of opening a session. Provisioning a device
		 * that was never wiped would silently keep the previous image's
		 * leftovers. */
		BK_LOGE(NA_TAG, "factory wipe failed, agent stays unavailable\r\n");
	}
#endif
	return ret;
}

void bk_nand_host_agent_ready(void)
{
	s_boot_ready = true;
}

/* ------------------------------------------------------------------------- */
/* Host frame layer                                                          */
/* ------------------------------------------------------------------------- */

static void na_host_send_short(uint8_t cmd, const uint8_t *payload, uint16_t len)
{
	uint8_t hdr[7];

	hdr[0] = 0x04;
	hdr[1] = 0x0E;
	hdr[2] = (uint8_t)(4u + len); /* total - 3 */
	hdr[3] = NA_HOST_HEADER_0;
	hdr[4] = NA_HOST_HEADER_1;
	hdr[5] = NA_HOST_HEADER_2;
	hdr[6] = cmd;

	na_put_buf(hdr, sizeof(hdr));
	if (len != 0) {
		na_put_buf(payload, len);
	}
}

static void na_host_send_long(uint8_t cmd, uint8_t status,
			      const uint8_t *payload, uint16_t len)
{
	uint16_t field = (uint16_t)(2u + len); /* cmd + status + payload */
	uint8_t hdr[11];

	hdr[0] = 0x04;
	hdr[1] = 0x0E;
	hdr[2] = NA_HOST_LONG_0;
	hdr[3] = NA_HOST_HEADER_0;
	hdr[4] = NA_HOST_HEADER_1;
	hdr[5] = NA_HOST_HEADER_2;
	hdr[6] = NA_HOST_LONG_1;
	hdr[7] = (uint8_t)field;
	hdr[8] = (uint8_t)(field >> 8);
	hdr[9] = cmd;
	hdr[10] = status;

	na_put_buf(hdr, sizeof(hdr));
	if (len != 0) {
		na_put_buf(payload, len);
	}
}

/* ------------------------------------------------------------------------- */
/* Command handlers                                                          */
/* ------------------------------------------------------------------------- */

static void na_host_handle_enter(void)
{
	static const uint8_t echo[4] = {0x95, 0x28, 0x95, 0x28};

	s_active = true;
	s_last_sync_lba = 0;
	s_blocked = !na_ftl_ensure();

	na_host_send_short(NA_HOST_CMD_ENTER, echo, sizeof(echo));
}

static void na_host_handle_confirm(void)
{
	uint8_t status = NA_HOST_STATUS_OK;

	na_host_send_short(NA_HOST_CMD_CONFIRM, &status, sizeof(status));
}

static void na_host_handle_linkcheck(void)
{
	uint8_t status = NA_HOST_STATUS_OK;

	na_host_send_short(0x01, &status, sizeof(status));
}

static void na_host_handle_chipid(const uint8_t *payload, uint16_t len)
{
	uint8_t out[8];
	uint32_t addr;

	if (len < 4) {
		na_host_send_short(NA_HOST_CMD_CHIPID, NULL, 0);
		return;
	}

	/* The agent only runs on BK7259, so answer with the chip id directly and
	 * echo the requested address. */
	addr = na_get_u32(payload);
	na_put_u32(out, addr);
	na_put_u32(out + 4, 0x7259u);

	na_host_send_short(NA_HOST_CMD_CHIPID, out, sizeof(out));
}

static void na_host_handle_mid(void)
{
	uint8_t mid[4] = {0, 0, 0, 0};
	uint32_t id = bk_qspi_flash_read_id(NA_QSPI_ID);
	uint8_t status = NA_HOST_STATUS_OK;

	if (id != 0) {
		/* Host get_mid(): unpack("<I", rx[11:15]) >> 8 == id1<<8 | id0. */
		mid[0] = 0;
		mid[1] = (uint8_t)(id & 0xFFu);
		mid[2] = (uint8_t)((id >> 8) & 0xFFu);
		mid[3] = 0;
	} else {
		status = NA_HOST_STATUS_TIMEOUT;
	}

	na_host_send_long(NA_HOST_CMD_READ_MID, status, mid, sizeof(mid));
}

static void na_host_handle_baud(const uint8_t *payload, uint16_t len)
{
	uint8_t out[5];
	uint32_t new_baud;
	uint32_t delay_ms;

	if (len < 5) {
		na_host_send_short(NA_HOST_CMD_SET_BAUD, NULL, 0);
		return;
	}

	new_baud = na_get_u32(payload);
	delay_ms = payload[4];

	/* A zero (or absurd) rate would leave the device on the old divider while
	 * the host switches, so the rest of the session is lost. Reject it instead
	 * of caching a value the divider was never programmed with. The range
	 * matches the CLI's nand_agent [baud] validation (115200..3250000). */
	if (new_baud < 115200u || new_baud > 3250000u ||
	    !na_uart_set_baud(s_baud, new_baud)) {
		na_host_send_short(NA_HOST_CMD_SET_BAUD, NULL, 0);
		return;
	}
	s_baud = new_baud;

	/* The host switches its own port after switch_delay_ms (40ms default).
	 * Wait the device delay from the command before answering on the new
	 * baud rate, otherwise the first response bytes are lost. */
	if (delay_ms == 0) {
		delay_ms = 20;
	}
	if (delay_ms > 500) {
		delay_ms = 500;
	}
	rtos_delay_milliseconds(delay_ms);

	na_put_u32(out, new_baud);
	out[4] = (uint8_t)delay_ms;
	na_host_send_short(NA_HOST_CMD_SET_BAUD, out, sizeof(out));
}

static void na_host_handle_write(uint8_t cmd, const uint8_t *payload, uint16_t len)
{
	uint8_t out[4];
	uint32_t addr;
	uint32_t lba;
	uint8_t status = NA_HOST_STATUS_OK;

	if (len < NA_HOST_MAX_PAYLOAD) {
		status = NA_HOST_STATUS_PARAM;
		na_put_u32(out, len >= 4 ? na_get_u32(payload) : 0);
		na_host_send_long(cmd, status, out, sizeof(out));
		return;
	}

	addr = na_get_u32(payload);
	na_put_u32(out, addr);

	if (!s_active || s_blocked || !s_ftl_ready) {
		status = NA_HOST_STATUS_PARAM;
	} else if ((addr & 0xFFFu) != 0) {
		status = NA_HOST_STATUS_PARAM;
	} else {
		lba = addr / BK_NAND_FTL_SECTOR_SIZE;
		if (lba + 8u > s_sector_count) {
			/* Tracked separately from the generic PARAM failures so the
			 * post-session log can name the real cause: the device FTL
			 * is smaller than the image the host is sending. */
			s_capacity_rejects++;
			status = NA_HOST_STATUS_PARAM;
		} else if (bk_nand_ftl_write(NA_QSPI_ID, lba, payload + 4, 8) != BK_OK) {
			status = NA_HOST_STATUS_TIMEOUT;
		} else {
			if (lba >= s_last_sync_lba + NA_SYNC_INTERVAL_LBA) {
				if (bk_nand_ftl_sync(NA_QSPI_ID) != BK_OK) {
					status = NA_HOST_STATUS_TIMEOUT;
				} else {
					s_last_sync_lba = lba;
				}
			}
		}
	}

	if (status == NA_HOST_STATUS_OK) {
		s_writes++;
	} else {
		s_write_fails++;
	}

	na_host_send_long(cmd, status, out, sizeof(out));
}

static int na_crc_range(uint32_t start, uint32_t end, uint32_t *out)
{
	uint32_t crc = 0xFFFFFFFFu;
	uint64_t addr = start;
	uint64_t limit = (uint64_t)s_sector_count * BK_NAND_FTL_SECTOR_SIZE;

	if (start > end || (uint64_t)end >= limit) {
		return -1;
	}

	while (addr <= (uint64_t)end) {
		uint32_t lba = (uint32_t)(addr / BK_NAND_FTL_SECTOR_SIZE);
		uint32_t nsec = NA_HOST_IO_SIZE / BK_NAND_FTL_SECTOR_SIZE;
		uint64_t chunk_base;
		uint64_t chunk_last;
		uint64_t stop;
		uint32_t off;
		uint32_t nbytes;

		if (lba >= s_sector_count) {
			return -1;
		}
		if (lba + nsec > s_sector_count) {
			nsec = s_sector_count - lba;
		}
		if (bk_nand_ftl_read(NA_QSPI_ID, lba, s_io, nsec) != BK_OK) {
			/* A page read can be transiently ECC-marginal right after the
			 * bulk write; retry a few times before failing the whole range. */
			int retry = 4;

			while (retry > 0 &&
			       bk_nand_ftl_read(NA_QSPI_ID, lba, s_io, nsec) != BK_OK) {
				retry--;
			}
			if (retry == 0) {
				return -1;
			}
		}

		chunk_base = (uint64_t)lba * BK_NAND_FTL_SECTOR_SIZE;
		chunk_last = chunk_base + (uint64_t)nsec * BK_NAND_FTL_SECTOR_SIZE - 1u;
		stop = ((uint64_t)end < chunk_last) ? (uint64_t)end : chunk_last;
		off = (uint32_t)(addr - chunk_base);
		nbytes = (uint32_t)(stop - addr + 1u);

		crc = na_crc32_ver2(crc, s_io + off, nbytes);
		addr = stop + 1u;
	}

	*out = crc;
	return 0;
}

static void na_host_handle_crc(uint8_t cmd, const uint8_t *payload, uint16_t len)
{
	uint8_t out[4] = {0, 0, 0, 0};
	uint32_t start;
	uint32_t end;
	uint32_t crc = 0;

	if (len < 8) {
		na_host_send_short(cmd, out, sizeof(out));
		return;
	}

	start = na_get_u32(payload);
	end = na_get_u32(payload + 4);

	/* Verify the stored image, not the bytes we received. Commit the journal
	 * first (the interval was just written and may still live only in it), then
	 * read the range back through the FTL. The host compares the reply with the
	 * CRC of what it sent, so a match now means the NAND really holds it. */
	if (s_ftl_ready &&
	    bk_nand_ftl_sync(NA_QSPI_ID) == BK_OK &&
	    na_crc_range(start, end, &crc) == 0) {
		na_put_u32(out, crc);
	}
	/* On failure leave 0: the host sees a mismatch and rewrites the interval. */

	na_host_send_short(cmd, out, sizeof(out));
}

/* ------------------------------------------------------------------------- */
/* Session                                                                   */
/* ------------------------------------------------------------------------- */

static void na_host_run_session(void)
{
	uint8_t cmd;
	const uint8_t *payload;
	uint16_t plen;
	bool is_long;

	s_baud = s_pending_baud;
	s_active = false;
	s_blocked = false;
	s_last_sync_lba = 0;

	bk_set_printf_enable(0);

	/* The CP console leaves tx_fifo_threshold at 32, which makes short
	 * 11-15 byte responses wait for the next frame before leaving the FIFO.
	 * Lower it to one byte for the session. */
	REG_WRITE(NA_UART_FIFO_CONFIG,
		  (REG_READ(NA_UART_FIFO_CONFIG) & ~0xFFu) | 1u);

	for (;;) {
		int frame_rc = na_host_read_frame(&s_frame_io, s_body, &cmd,
						  &payload, &plen, &is_long);

		if (frame_rc == -1) {
			/* No host activity within the long idle window: end the session.
			 * The host closes the port after the final CRC, so this timeout is
			 * the normal exit. */
			break;
		}
		if (frame_rc != 0) {
			/* A frame stalled mid-body (dropped byte). Keep the session alive
			 * so the host's retransmit is received after resynchronising. */
			s_resyncs++;
			continue;
		}
		s_frames++;

		switch (cmd) {
		case NA_HOST_CMD_ENTER:
			na_host_handle_enter();
			break;
		case NA_HOST_CMD_CONFIRM:
			na_host_handle_confirm();
			break;
		case NA_HOST_CMD_LINKCHECK:
			na_host_handle_linkcheck();
			break;
		case NA_HOST_CMD_CHIPID:
			na_host_handle_chipid(payload, plen);
			break;
		case NA_HOST_CMD_READ_MID:
			na_host_handle_mid();
			break;
		case NA_HOST_CMD_SET_BAUD:
			na_host_handle_baud(payload, plen);
			break;
		case NA_HOST_CMD_WRITE4K:
		case NA_HOST_CMD_WRITE4K_EXT:
			na_host_handle_write(cmd, payload, plen);
			break;
		case NA_HOST_CMD_CRC:
		case NA_HOST_CMD_CRC_EXT:
			na_host_handle_crc(cmd, payload, plen);
			break;
		default:
			if (is_long) {
				na_host_send_long(cmd, NA_HOST_STATUS_UNKNOWN, NULL, 0);
			} else {
				uint8_t status = NA_HOST_STATUS_UNKNOWN;

				na_host_send_short(cmd, &status, sizeof(status));
			}
			break;
		}
	}

	if (s_active && s_ftl_ready) {
		/* Commit the last journal pages. A failure is logged for the console
		 * counters; the PC tool still owns the verdict. */
		if (bk_nand_ftl_sync(NA_QSPI_ID) != BK_OK) {
			BK_LOGE(NA_TAG, "final sync failed\r\n");
		}
	}
	/* No device-side pass/fail: the image size is not known here (a host that
	 * aborts after the first verified interval looks like a finished run), so
	 * only the host's own compare is authoritative. The counters below are
	 * what the device can honestly report. */
}

/* The factory image runs this agent on the core that owns UART0 (the CP), so
 * the CLI command asks the dedicated session task (created in init) to run the
 * host protocol. No mailbox handoff is involved. */
bool bk_nand_host_agent_is_ready(void)
{
	if (!s_boot_ready) {
		return false;
	}
	if (s_session_thread == NULL || s_session_req_sem == NULL ||
	    s_session_done_sem == NULL) {
		return false;
	}
	return bk_nand_ftl_is_inited(NA_QSPI_ID);
}

static void na_direct_session_task(void *arg)
{
	(void)arg;

	for (;;) {
		if (rtos_get_semaphore(&s_session_req_sem, BEKEN_WAIT_FOREVER) != kNoErr) {
			continue;
		}

		na_host_run_session();
		s_session_rc = 0;
		(void)rtos_set_semaphore(&s_session_done_sem);
	}
}

int bk_nand_host_agent_session(uint32_t baud)
{
	if (!bk_nand_host_agent_is_ready() || !na_ftl_ensure()) {
		return 1;
	}
	if (s_session_req_sem == NULL || s_session_done_sem == NULL) {
		return 1;
	}

	/* The CLI owns the session baud; never fall back to a second default. */
	if (baud == 0) {
		return 1;
	}
	s_pending_baud = baud;
	s_session_rc = 1;

	/* Drop a stale completion from a previous session. */
	while (rtos_get_semaphore(&s_session_done_sem, 0) == kNoErr) {
	}

	if (rtos_set_semaphore(&s_session_req_sem) != kNoErr) {
		return 1;
	}
	/* No outer deadline: the CLI supports slow links down to 115200 baud, so a
	 * large image can legitimately take well over an hour. The protocol loop
	 * already ends the session on NA_FRAME_TIMEOUT_MS of host inactivity. */
	(void)rtos_get_semaphore(&s_session_done_sem, BEKEN_WAIT_FOREVER);

	return s_session_rc;
}

int bk_nand_host_agent_init(void)
{
	if (s_session_thread != NULL) {
		return 0;
	}

	na_crc32_init();

	if (rtos_init_semaphore_ex(&s_session_req_sem, 1, 0) != kNoErr) {
		return -1;
	}
	if (rtos_init_semaphore_ex(&s_session_done_sem, 1, 0) != kNoErr) {
		return -1;
	}
	/* Pin to CPU0: the FTL context is initialised by the CPU0 boot task and
	 * the CP is SMP with per-core D-cache without coherency, so running the
	 * session on the other core would read stale FTL/map state. */
	if (rtos_core0_create_thread(&s_session_thread, CONFIG_NAND_HOST_AGENT_TASK_PRIORITY,
			       "nand_agent", na_direct_session_task, 16 * 1024, NULL) != kNoErr) {
		return -1;
	}

	/* The agent stays unavailable until the boot path has brought the FTL up
	 * (and, in the wipe image, erased the partition) from its 16KB task: that
	 * path calls bk_nand_host_agent_prepare() and then
	 * bk_nand_host_agent_ready(). */
	return 0;
}

#endif /* CONFIG_NAND_HOST_AGENT */

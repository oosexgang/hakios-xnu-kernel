/*
 * Bluetooth: the WCN7850's Bluetooth on Xiaomi 14 Pro (shennong, SM8650), ported from the standalone shennong bring-up driver to
 * HakiOS's board/bt_host.c interface.
 *
 * Wiring (from the phone's device tree):
 *   UART            QUP2 SE6 ("qupv3_se14_4uart" at 0x898000, wrapper qupv3_2 at 0x8c0000), pins 24 CTS, 25 RTS,
 *                   26 TX, 27 RX (TLMM function 1)
 *   controller      BT_EN on GPIO 17, SW_CTRL on GPIO 18
 *   supplies/clock  shared with Wi-Fi (drivers/board/wifi_wcn7850.c); waits for hakios_wcn7850_powered() (and
 *                   hakios_wcn7850_link_up() when wifi=1 or wlan_driver!=0)
 *   firmware        RAM-only from fw_tar_off (hakios_tar_image_file() in board/adsp_sm8650.c), trying bare filename
 *                   and image/<name>, then hakios_image_file("fw", ...) as fallback: hmtbtfw%02x.tlv and hmtnv%02x.b%02x
 *                   or hmtnv%02x.bin. No UFS access.
 *
 * Boot-arg bt=N:
 *   1  votes RPMh BCM QUP0 and GCC QUP2/SE6 clocks; reads QUP version, UART firmware protocol, FIFO depths, DFS levels
 *   2  muxes UART pins, pulses BT_EN, sets up GENI UART at 115200 8N1 with flow control, reads EDL chip version/ROM id
 *   3  switches UART speed (bt_baud, default 3000000; 0 keeps 115200), uploads rampatch and NVM (with IBS and deep sleep
 *      cleared and /chosen mac-address-bluetooth0 written if present), disables controller logging, HCI_Reset, sets BD
 *      address, reads local version and address, optional LE scan (bt_scan=S)
 *   4  hands H4 framing to Darwin's bluetoothd via board_bt_start() (board/bt_host.c + BoardBluetooth.cpp)
 *
 * Optional: bt_pause=MS (default 2200 for bt=1..3, 0 for bt=4), bt_baud=N, bt_nvm=NAME, bt_scan=S, bt_wait_wifi=S.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <sys/board/bt.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "adsp_sm8650.h"
#include "board.h"
#include "bt_hci.h"
#include "wifi_wcn7850.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_putc(char c);
extern kern_return_t thread_terminate(thread_t thread);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

static uint32_t last_step, pause_ms = 2200, scan_seconds, wanted_baud = 3000000, wait_wifi_seconds = 60;
static bool enabled_pin, tx_lost;
static volatile bool leaving, tx_kicked;

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[300];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = "bt: "; *c != 0; c++) {
		loader_log_putc(*c);
	}
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (!leaving && ml_get_interrupts_enabled()) {
		printf("bt: %s", line);
	}
	return length;
}

static inline uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
	__asm__ volatile ("dsb sy");
}

static void
wait_us(uint32_t us)
{
	delay_for_interval(us, NSEC_PER_USEC);
}

static void
wait_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static uint64_t
ms_now(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static void
announce(const char *what)
{
	say("%s\n", what);
	if (pause_ms != 0) {
		wait_ms(pause_ms);
	}
}

/* ---- hardware addresses (SM8650 / shennong) ------------------------------------------------------- */

#define GCC_PHYS                0x00100000UL
#define GCC_SIZE                0x00200000UL
#define GCC(reg)                (gcc + (reg))
#define GCC_QUP_VOTE            0x52010         /* gcc-sm8650.c: enable_reg of QUP 2's clocks */
#define  VOTE_CORE              (1u << 0)
#define  VOTE_S_AHB             (1u << 1)
#define  VOTE_M_AHB             (1u << 2)
#define  VOTE_CORE_2X           (1u << 3)
#define  VOTE_S6                (1u << 10)
#define GCC_S6_BRANCH           0x1e754         /* halt_reg of gcc_qupv3_wrap2_s6_clk */
#define GCC_S6_RCG              0x1e760         /* cmd_rcgr of gcc_qupv3_wrap2_s6_clk_src */
#define  RCG_DFS                0x14            /* clk-rcg2.c SE_CMD_DFSR_OFFSET */
#define  RCG_DFS_LEVEL(l)       (0x1c + 4 * (l))
#define  RCG_DFS_M(l)           (0x5c + 4 * (l))
#define  RCG_DFS_N(l)           (0x9c + 4 * (l))

#define QUP_PHYS                0x008c0000UL    /* qupv3_2 wrapper */
#define SE_PHYS                 0x00898000UL    /* qupv3_se14_4uart */
#define SE_SIZE                 0x4000UL
#define TLMM_PHYS               0x0f100000UL
#define TLMM_SIZE               0x100000UL
#define GPIO_CFG(n)             (tlmm + 0x1000UL * (n))
#define GPIO_IO(n)              (tlmm + 0x1000UL * (n) + 4)

#define PIN_BT_EN               17
#define PIN_SW_CTRL             18
#define PIN_CTS                 24
#define PIN_RTS                 25
#define PIN_TX                  26
#define PIN_RX                  27
#define FUNC_QUP2_SE6           1
#define PULL_NONE               0
#define PULL_DOWN               1
#define PULL_UP                 3

/* GENI serial engine registers */
#define GENI_FORCE_DEFAULT      0x20
#define GENI_OUTPUT_CTRL        0x24
#define GENI_CGC_CTRL           0x28
#define GENI_STATUS             0x40
#define  S_ACTIVE               (1u << 12)
#define GENI_SER_M_CLK          0x48
#define GENI_SER_S_CLK          0x4c
#define GENI_FW_REVISION        0x68
#define GENI_CLK_SEL            0x7c
#define UART_LOOPBACK           0x22c
#define GENI_BYTE_GRAN          0x254
#define GENI_DMA_MODE           0x258
#define UART_TX_TRANS_CFG       0x25c
#define  UART_CTS_MASK          (1u << 1)
#define GENI_TX_PACK0           0x260
#define GENI_TX_PACK1           0x264
#define UART_TX_WORD_LEN        0x268
#define UART_TX_STOP            0x26c
#define UART_TX_LEN             0x270
#define UART_RX_TRANS_CFG       0x280
#define GENI_RX_PACK0           0x284
#define GENI_RX_PACK1           0x288
#define UART_RX_WORD_LEN        0x28c
#define UART_RX_STALE           0x294
#define UART_TX_PARITY          0x2a4
#define UART_RX_PARITY          0x2a8
#define GENI_M_CMD0             0x600
#define GENI_M_CTRL             0x604
#define GENI_M_IRQ_STATUS       0x610
#define GENI_M_IRQ_CLEAR        0x618
#define  M_CMD_DONE             (1u << 0)
#define  M_RX_BITS              (3u << 26)
#define GENI_S_CMD0             0x630
#define GENI_S_CTRL             0x634
#define GENI_S_IRQ_STATUS       0x640
#define GENI_S_IRQ_CLEAR        0x648
#define  S_CMD_CANCEL           (1u << 4)
#define  S_RX_BITS              (3u << 26)
#define  CTRL_ABORT             (1u << 1)
#define  CTRL_CANCEL            (1u << 2)
#define GENI_TX_FIFO            0x700
#define GENI_RX_FIFO            0x780
#define GENI_TX_STATUS          0x800
#define GENI_RX_STATUS          0x804
#define GENI_TX_WATERMARK       0x80c
#define GENI_RX_WATERMARK       0x810
#define GENI_RX_RFR             0x814
#define SE_GSI_EVENT_EN         0xe18
#define SE_IRQ_EN               0xe1c
#define SE_HW_PARAM_0           0xe24
#define SE_HW_PARAM_1           0xe28
#define SE_DMA_GENERAL          0xe30
#define OPCODE_SHIFT            27
#define UART_START              1u
#define PROTO_UART              2

static vm_offset_t gcc, se, qup, tlmm;
#define SE(reg)                 (se + (reg))
static uint32_t tx_depth = 16, rx_depth = 16, sampling = 16;

/* ---- clocks and engine ---------------------------------------------------------------------------- */

static struct {
	uint64_t rate;
} clock_level[8];
static unsigned clock_levels;
static bool clock_dfs;

static void
clocks_read(void)
{
	uint32_t dfs = rd(GCC(GCC_S6_RCG + RCG_DFS));

	clock_dfs = (dfs & 1) != 0;
	say("  engine clock: CMD %#x CFG %#x DFS %#x (%s)\n", rd(GCC(GCC_S6_RCG)), rd(GCC(GCC_S6_RCG + 4)), dfs,
	    clock_dfs ? "by levels" : "by hand");
	clock_levels = 0;
	if (!clock_dfs) {
		return;
	}
	for (unsigned l = 0; l < 8; l++) {
		uint32_t cfg = rd(GCC(GCC_S6_RCG + RCG_DFS_LEVEL(l)));
		uint32_t src = (cfg >> 8) & 7, pre = cfg & 0x1f, mode = (cfg >> 12) & 3;
		uint64_t parent = src == 0 ? 19200000ULL : src == 1 ? 600000000ULL : src == 6 ? 300000000ULL : 0;
		uint64_t rate = parent;

		if (pre != 0) {
			rate = rate * 2 / (pre + 1);
		}
		if (mode != 0) {
			uint32_t m = rd(GCC(GCC_S6_RCG + RCG_DFS_M(l))) & 0xffff;
			uint32_t n = (~rd(GCC(GCC_S6_RCG + RCG_DFS_N(l))) & 0xffff) + m;

			if (n != 0) {
				rate = rate * m / n;
			}
		}
		clock_level[l].rate = rate;
		say("    level %u: CFG %#x = %llu Hz\n", l, cfg, rate);
		clock_levels = l + 1;
	}
}

static bool
se_clock_set(uint32_t baud)
{
	uint64_t want = (uint64_t)baud * sampling, best = 0;
	unsigned level = 0;
	uint32_t divider;

	if (clock_dfs) {
		for (unsigned l = 0; l < clock_levels; l++) {
			uint64_t r = clock_level[l].rate;

			if (r >= want && r % want == 0 && r / want <= 0xfff && (best == 0 || r < best)) {
				best = r;
				level = l;
			}
		}
		if (best == 0) {
			say("  no clock level makes %u bit/s from %llu Hz\n", baud, want);
			return false;
		}
		wr(SE(GENI_CLK_SEL), level);
		divider = (uint32_t)(best / want);
	} else {
		uint32_t m, n;

		if (want % 48000000 == 0 || 48000000 % want == 0) {
			m = 4; n = 25; best = 48000000;
		} else {
			m = 384; n = 15625; best = 7372800;
		}
		if (best % want != 0) {
			say("  no divider makes %u bit/s from %llu Hz\n", baud, best);
			return false;
		}
		wr(GCC(GCC_S6_RCG + 4), 6u << 8 | 1u | 2u << 12);
		wr(GCC(GCC_S6_RCG + 8), m);
		wr(GCC(GCC_S6_RCG + 0xc), ~(n - m));
		wr(GCC(GCC_S6_RCG + 0x10), ~n);
		wr(GCC(GCC_S6_RCG), rd(GCC(GCC_S6_RCG)) | 1);
		divider = (uint32_t)(best / want);
	}
	wr(SE(GENI_SER_M_CLK), 1u | divider << 4);
	wr(SE(GENI_SER_S_CLK), 1u | divider << 4);
	say("  %u bit/s: %llu Hz, level %u, divider %u, sampling %u\n", baud, best, level, divider, sampling);
	return true;
}

static void
rx_start(void)
{
	wr(SE(GENI_S_CMD0), UART_START << OPCODE_SHIFT);
}

static void
rx_stop(void)
{
	uint64_t until;

	if ((rd(SE(GENI_STATUS)) & S_ACTIVE) == 0) {
		return;
	}
	wr(SE(GENI_S_CTRL), CTRL_CANCEL);
	until = ms_now() + 20;
	while ((rd(SE(GENI_S_IRQ_STATUS)) & S_CMD_CANCEL) == 0 && ms_now() < until) {
		wait_us(20);
	}
	if ((rd(SE(GENI_S_IRQ_STATUS)) & S_CMD_CANCEL) == 0) {
		wr(SE(GENI_S_CTRL), CTRL_ABORT);
		wait_ms(1);
	}
	wr(SE(GENI_S_IRQ_CLEAR), 0xffffffff);
	wr(SE(GENI_M_IRQ_CLEAR), M_RX_BITS);
}

static bool
se_setup(void)
{
	uint32_t pack = 0;
	uint32_t vectors[4];

	rx_stop();
	wr(SE(UART_RX_STALE), 10 * 16);
	for (unsigned i = 0; i < 4; i++) {
		vectors[i] = (i * 8) << 5 | 7u << 1 | (i == 3 ? 1u : 0);
	}
	pack = vectors[0] | vectors[1] << 10;
	wr(SE(GENI_TX_PACK0), pack);
	wr(SE(GENI_RX_PACK0), pack);
	pack = vectors[2] | vectors[3] << 10;
	wr(SE(GENI_TX_PACK1), pack);
	wr(SE(GENI_RX_PACK1), pack);
	wr(SE(GENI_BYTE_GRAN), 0);
	wr(SE(GENI_M_IRQ_CLEAR), 0xffffffff);
	wr(SE(GENI_S_IRQ_CLEAR), 0xffffffff);
	wr(SE(GENI_CGC_CTRL), rd(SE(GENI_CGC_CTRL)) | 0x7f);
	wr(SE(SE_DMA_GENERAL), rd(SE(SE_DMA_GENERAL)) | 0xf);
	wr(SE(GENI_OUTPUT_CTRL), 0x7f);
	wr(SE(GENI_FORCE_DEFAULT), 1);
	wr(SE(SE_IRQ_EN), rd(SE(SE_IRQ_EN)) | 0xf);
	wr(SE(GENI_DMA_MODE), rd(SE(GENI_DMA_MODE)) & ~1u);
	wr(SE(SE_GSI_EVENT_EN), 0);
	wr(SE(GENI_RX_WATERMARK), 2);
	wr(SE(GENI_RX_RFR), rx_depth - 2);
	wr(SE(GENI_TX_WATERMARK), 2);
	if (!se_clock_set(115200)) {
		return false;
	}
	wr(SE(UART_LOOPBACK), 0);
	wr(SE(UART_TX_TRANS_CFG), rd(SE(UART_TX_TRANS_CFG)) & ~(UART_CTS_MASK | 1u));
	wr(SE(UART_TX_PARITY), rd(SE(UART_TX_PARITY)) & ~1u);
	wr(SE(UART_RX_TRANS_CFG), rd(SE(UART_RX_TRANS_CFG)) & ~(1u << 4));
	wr(SE(UART_RX_PARITY), rd(SE(UART_RX_PARITY)) & ~1u);
	wr(SE(UART_TX_WORD_LEN), 8);
	wr(SE(UART_RX_WORD_LEN), 8);
	wr(SE(UART_TX_STOP), 0);
	rx_start();
	say("  engine ready: status %#x, M irq %#x, S irq %#x\n", rd(SE(GENI_STATUS)), rd(SE(GENI_M_IRQ_STATUS)),
	    rd(SE(GENI_S_IRQ_STATUS)));
	return true;
}

/* ---- UART ring and I/O ---------------------------------------------------------------------------- */

#define RX_RING                 (64 * 1024)
static uint8_t *rx_ring;
static uint32_t rx_head, rx_tail;
static uint32_t rx_overflows;

static void
uart_poll(void)
{
	uint32_t status = rd(SE(GENI_RX_STATUS));
	uint32_t words = status & 0x1ffffff;
	bool last = (status & (1u << 31)) != 0;
	uint32_t valid = (status >> 28) & 7;

	for (uint32_t i = 0; i < words; i++) {
		uint32_t word = rd(SE(GENI_RX_FIFO));
		uint32_t bytes = i == words - 1 && last && valid != 0 ? valid : 4;

		for (uint32_t b = 0; b < bytes; b++) {
			uint32_t next = (rx_head + 1) % RX_RING;

			if (next == rx_tail) {
				rx_overflows++;
				continue;
			}
			rx_ring[rx_head] = (uint8_t)(word >> (8 * b));
			rx_head = next;
		}
	}
	if (rd(SE(GENI_S_IRQ_STATUS)) & S_RX_BITS) {
		wr(SE(GENI_S_IRQ_CLEAR), S_RX_BITS);
		wr(SE(GENI_M_IRQ_CLEAR), M_RX_BITS);
	}
	if (!leaving && (rd(SE(GENI_STATUS)) & S_ACTIVE) == 0) {
		rx_start();
	}
}

static bool
bt_getc(uint8_t *c, uint32_t timeout_ms, bool stop_on_kick)
{
	uint64_t until = ms_now() + timeout_ms;

	for (;;) {
		if (leaving) {
			return false;
		}
		uart_poll();
		if (rx_tail != rx_head) {
			*c = rx_ring[rx_tail];
			rx_tail = (rx_tail + 1) % RX_RING;
			return true;
		}
		if (stop_on_kick && tx_kicked) {
			__asm__ volatile ("dmb ish" ::: "memory");
			tx_kicked = false;
			return false;
		}
		if (ms_now() >= until) {
			return false;
		}
		wait_us(stop_on_kick ? 200 : 50);
	}
}

static bool
uart_write(const uint8_t *data, uint32_t length)
{
	uint64_t until = ms_now() + 2000;
	uint32_t done = 0;

	if (leaving) {
		return false;
	}
	wr(SE(GENI_M_IRQ_CLEAR), M_CMD_DONE);
	wr(SE(UART_TX_LEN), length);
	wr(SE(GENI_M_CMD0), UART_START << OPCODE_SHIFT);
	while (done < length) {
		uint32_t used = rd(SE(GENI_TX_STATUS)) & 0xfffffff;

		if (leaving) {
			return false;
		}
		if (used >= tx_depth - 1) {
			uart_poll();
			if (ms_now() >= until) {
				say("  UART does not take bytes (TX status %#x, M irq %#x, status %#x; is CTS held?)\n",
				    rd(SE(GENI_TX_STATUS)), rd(SE(GENI_M_IRQ_STATUS)), rd(SE(GENI_STATUS)));
				wr(SE(GENI_M_CTRL), CTRL_CANCEL);
				wait_ms(1);
				wr(SE(GENI_M_IRQ_CLEAR), 0xffffffff);
				return false;
			}
			continue;
		}
		uint32_t word = 0, n = length - done > 4 ? 4 : length - done;

		for (uint32_t b = 0; b < n; b++) {
			word |= (uint32_t)data[done + b] << (8 * b);
		}
		wr(SE(GENI_TX_FIFO), word);
		done += n;
	}
	while ((rd(SE(GENI_M_IRQ_STATUS)) & M_CMD_DONE) == 0) {
		if (leaving) {
			return false;
		}
		uart_poll();
		if (ms_now() >= until) {
			say("  UART did not finish sending (TX status %#x, M irq %#x)\n", rd(SE(GENI_TX_STATUS)),
			    rd(SE(GENI_M_IRQ_STATUS)));
			return false;
		}
	}
	wr(SE(GENI_M_IRQ_CLEAR), M_CMD_DONE);
	return true;
}

/* ---- HCI and QCA bring-up helpers ----------------------------------------------------------------- */

#define EV_COMMAND_COMPLETE     0x0e
#define EV_COMMAND_STATUS       0x0f
#define EV_LE_META              0x3e
#define EV_VENDOR               0xff
#define OP_SET_EVENT_MASK       0x0c01
#define OP_RESET                0x0c03
#define OP_READ_LOCAL_VERSION   0x1001
#define OP_READ_BD_ADDR         0x1009
#define OP_LE_SET_SCAN_PARAMS   0x200b
#define OP_LE_SET_SCAN_ENABLE   0x200c
#define OP_EDL_PATCH            0xfc00
#define OP_WRITE_BD_ADDR        0xfc14
#define OP_DISABLE_LOGGING      0xfc17
#define OP_SET_BAUDRATE         0xfc48
#define EDL_VERSION             0x19
#define EDL_TLV                 0x1e
#define EDL_BUILD_INFO          0x20
#define EDL_BOARD_ID            0x23
#define IBS_SLEEP               0xfe
#define IBS_WAKE                0xfd
#define IBS_ACK                 0xfc

static uint8_t packet[4 + 1024 + 8];
static uint32_t packet_length;
static uint32_t chip_rom;
static unsigned ibs_sleeps, ibs_wakes;

static inline uint32_t
le16(const uint8_t *p)
{
	return p[0] | (uint32_t)p[1] << 8;
}

static inline uint32_t
le32(const uint8_t *p)
{
	return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool
in_band_sleep(uint8_t byte)
{
	static const uint8_t wake_ack = IBS_ACK;

	switch (byte) {
	case IBS_WAKE:
		ibs_wakes++;
		(void)uart_write(&wake_ack, 1);
		return true;
	case IBS_SLEEP:
		ibs_sleeps++;
		return true;
	case IBS_ACK:
		return true;
	default:
		return false;
	}
}

static bool
read_packet(uint32_t timeout_ms)
{
	uint8_t type = 0;
	uint32_t header, length;
	uint64_t until = ms_now() + timeout_ms;

	for (;;) {
		uint64_t now = ms_now();

		if (now >= until || !bt_getc(&type, (uint32_t)(until - now), false)) {
			return false;
		}
		if (in_band_sleep(type)) {
			continue;
		}
		if (type == BT_H4_EVENT || type == BT_H4_ACL || type == BT_H4_SCO || type == BT_H4_ISO) {
			break;
		}
		say("  byte begins no packet: %#x\n", type);
	}
	header = type == BT_H4_EVENT ? 2 : type == BT_H4_SCO ? 3 : 4;
	packet[0] = type;
	for (uint32_t i = 0; i < header; i++) {
		if (!bt_getc(&packet[1 + i], 500, false)) {
			say("  packet type %u broke off in header\n", type);
			return false;
		}
	}
	length = type == BT_H4_EVENT ? packet[2] : type == BT_H4_SCO ? packet[3] : (packet[3] | (uint32_t)packet[4] << 8);
	if (length > sizeof(packet) - 1 - header) {
		say("  packet type %u, %u bytes: too long\n", type, length);
		return false;
	}
	for (uint32_t i = 0; i < length; i++) {
		if (!bt_getc(&packet[1 + header + i], 500, false)) {
			say("  packet type %u broke off after %u of %u bytes\n", type, i, length);
			return false;
		}
	}
	packet_length = 1 + header + length;
	return true;
}

static bool
send_command(uint16_t opcode, const uint8_t *parameters, uint8_t length)
{
	uint8_t bytes[4 + 255];

	bytes[0] = BT_H4_COMMAND;
	bytes[1] = (uint8_t)opcode;
	bytes[2] = (uint8_t)(opcode >> 8);
	bytes[3] = length;
	if (length != 0) {
		memcpy(bytes + 4, parameters, length);
	}
	return uart_write(bytes, 4u + length);
}

static const uint8_t *
wait_complete(uint16_t opcode, uint32_t timeout_ms, uint32_t *length)
{
	uint64_t until = ms_now() + timeout_ms;

	for (;;) {
		uint64_t now = ms_now();

		if (now >= until || !read_packet((uint32_t)(until - now))) {
			return NULL;
		}
		if (packet[0] != BT_H4_EVENT) {
			continue;
		}
		if (packet[1] == EV_COMMAND_COMPLETE && packet[2] >= 3 && (packet[4] | packet[5] << 8) == opcode) {
			*length = packet[2] - 3u;
			return packet + 6;
		}
		if (packet[1] == EV_COMMAND_STATUS && packet[2] >= 4 && (packet[5] | packet[6] << 8) == opcode) {
			say("  command %#x: status %#x\n", opcode, packet[3]);
			return NULL;
		}
		if (packet[1] != EV_VENDOR) {
			say("  while waiting for %#x: event %#x, %u bytes\n", opcode, packet[1], packet[2]);
		}
	}
}

static const uint8_t *
command(uint16_t opcode, const uint8_t *parameters, uint8_t length, uint32_t *returned)
{
	const uint8_t *answer;

	if (!send_command(opcode, parameters, length)) {
		return NULL;
	}
	answer = wait_complete(opcode, 3000, returned);
	if (answer == NULL) {
		say("  command %#x: no answer\n", opcode);
	}
	return answer;
}

static uint8_t
baud_code_of(uint32_t baud)
{
	static const struct {
		uint32_t baud;
		uint8_t code;
	} codes[] = {
		{ 115200, 0 }, { 921600, 10 }, { 1000000, 11 }, { 2000000, 13 },
		{ 3000000, 14 }, { 4000000, 15 }, { 3200000, 17 },
	};

	for (unsigned i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
		if (codes[i].baud == baud) {
			return codes[i].code;
		}
	}
	return 0xff;
}

static bool
darwin_address(uint8_t address[6])
{
	DTEntry chosen;
	const void *value;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "mac-address-bluetooth0", &value, &size) != kSuccess || size < 6) {
		return false;
	}
	memcpy(address, value, 6);
	return (address[0] | address[1] | address[2] | address[3] | address[4] | address[5]) != 0;
}

/* RAM-only firmware lookup: fw_tar_off bare name, image/<name>, then small image fw/<name>. */
static const uint8_t *
bt_fw_file(const char *name, uint64_t *size)
{
	const uint8_t *data;
	char prefixed[96];

	data = hakios_tar_image_file(name, size);
	if (data != NULL) {
		return data;
	}
	snprintf(prefixed, sizeof(prefixed), "image/%s", name);
	data = hakios_tar_image_file(prefixed, size);
	if (data != NULL) {
		return data;
	}
	return hakios_image_file("fw", name, size, NULL);
}

static void
nvm_tags(uint8_t *file, uint32_t size, uint8_t baud_code, const uint8_t *bd_addr_le)
{
	uint8_t *set = file;
	uint32_t type_length;

	if (size < 4) {
		return;
	}
	type_length = le32(set);
	if ((type_length & 0xff) == 4 && size >= 8) {
		set += 4;
		type_length = le32(set);
	}
	if ((type_length & 0xff) != 2) {
		say("  NVM first set type %u: left as is\n", type_length & 0xff);
		return;
	}

	uint32_t length = type_length >> 8, at = 0;
	uint8_t *data = set + 4;

	if (length > size - (uint32_t)(data - file)) {
		return;
	}
	while (at + 12 < length) {
		uint32_t tag = le16(data + at), tag_length = le16(data + at + 2);
		uint8_t *value = data + at + 12;

		if (tag_length > length - (at + 12)) {
			break;
		}
		if (tag == 17 && tag_length >= 3) {
			say("  NVM tag 17 (transport): %#x %#x %#x -> baud code %u\n", value[0], value[1], value[2], baud_code);
			value[0] &= (uint8_t)~0x80;     /* in-band sleep off */
			value[1] = baud_code;
		} else if (tag == 27 && tag_length >= 1) {
			say("  NVM tag 27 (sleep): %#x -> %#x\n", value[0], value[0] & (uint8_t)~1);
			value[0] &= (uint8_t)~1;        /* deep sleep off */
		} else if (tag == 2 && tag_length == 6 && bd_addr_le != NULL) {
			say("  NVM tag 2 (address): %02x:%02x:%02x:%02x:%02x:%02x -> %02x:%02x:%02x:%02x:%02x:%02x\n",
			    value[5], value[4], value[3], value[2], value[1], value[0],
			    bd_addr_le[5], bd_addr_le[4], bd_addr_le[3], bd_addr_le[2], bd_addr_le[1], bd_addr_le[0]);
			memcpy(value, bd_addr_le, 6);
		}
		at += 12 + tag_length;
	}
}

static bool
download(const char *name, const uint8_t *data, uint32_t size, bool is_patch)
{
	uint32_t mode = 0, sent = 0, segments = 0;
	uint64_t began = ms_now();

	if (is_patch && size > 14) {
		mode = data[14];
	}
	say("  %s: %u bytes, download mode %u\n", name, size, mode);
	while (sent < size) {
		uint8_t segment[2 + 243];
		uint32_t take = size - sent > 243 ? 243 : size - sent, length = 0;
		bool last = sent + take == size || take < 243;

		segment[0] = EDL_TLV;
		segment[1] = (uint8_t)take;
		memcpy(segment + 2, data + sent, take);
		if (mode == 0 || last) {
			const uint8_t *answer = command(OP_EDL_PATCH, segment, (uint8_t)(take + 2), &length);

			if (answer == NULL) {
				say("  %s: stopped after %u bytes\n", name, sent);
				return false;
			}
			if (length < 2 || answer[0] != 0 || answer[1] != EDL_TLV) {
				say("  %s: refused after %u bytes: len %u\n", name, sent, length);
				return false;
			}
		} else if (!send_command(OP_EDL_PATCH, segment, (uint8_t)(take + 2))) {
			return false;
		}
		sent += take;
		segments++;
	}
	say("  %s: sent %u segments in %llu ms\n", name, segments, ms_now() - began);
	return true;
}

static bool
speed_change(uint32_t baud)
{
	uint8_t code = baud_code_of(baud);

	if (code == 0xff) {
		say("  no code for %u bit/s\n", baud);
		return false;
	}
	wr(SE(UART_TX_TRANS_CFG), rd(SE(UART_TX_TRANS_CFG)) | UART_CTS_MASK);
	if (!send_command(OP_SET_BAUDRATE, &code, 1)) {
		return false;
	}
	wait_ms(10);
	rx_stop();
	if (!se_clock_set(baud)) {
		return false;
	}
	rx_tail = rx_head;
	rx_start();
	wr(SE(UART_TX_TRANS_CFG), rd(SE(UART_TX_TRANS_CFG)) & ~UART_CTS_MASK);
	wait_ms(20);
	while (read_packet(50)) {
		/* discard any controller chatter during speed change */
	}
	return true;
}

static void
le_scan(uint32_t seconds)
{
	static const uint8_t mask[8] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x3f };
	static const uint8_t parameters[7] = { 1, 0x10, 0, 0x10, 0, 0, 0 };
	uint8_t enable[2] = { 1, 0 }, off[2] = { 0, 0 };
	uint32_t length, reports = 0, seen = 0;
	uint8_t heard[32][6];
	uint64_t until;

	say("step 3: LE scan for %u s\n", seconds);
	(void)command(OP_SET_EVENT_MASK, mask, 8, &length);
	(void)command(OP_LE_SET_SCAN_PARAMS, parameters, 7, &length);
	(void)command(OP_LE_SET_SCAN_ENABLE, enable, 2, &length);
	until = ms_now() + seconds * 1000ULL;
	while (ms_now() < until && !leaving) {
		if (!read_packet(200) || packet[0] != BT_H4_EVENT || packet[1] != EV_LE_META || packet_length < 14 ||
		    packet[2] < 11 || packet[3] != 2) {
			continue;
		}
		reports++;
		unsigned known = 0;

		for (; known < seen; known++) {
			if (memcmp(heard[known], packet + 7, 6) == 0) {
				break;
			}
		}
		if (known == seen && seen < 32) {
			memcpy(heard[seen++], packet + 7, 6);
			say("  heard %02x:%02x:%02x:%02x:%02x:%02x RSSI %d\n", packet[12], packet[11], packet[10], packet[9],
			    packet[8], packet[7], (int8_t)packet[packet_length - 1]);
		}
	}
	(void)command(OP_LE_SET_SCAN_ENABLE, off, 2, &length);
	say("step 3: %u reports from %u devices\n", reports, seen);
}

/* ---- steps ---------------------------------------------------------------------------------------- */

static bool
step1(void)
{
	uint32_t vote, fw, params0, params1, version;

	announce("step 1: RPMh BCM QUP0 and GCC votes for QUP2/SE6");
	if (!hakios_wcn7850_rpmh_bcm("QUP0", 1u << 30 | 1u << 29 | 1u << 14 | 1u)) {
		say("  RPMh QUP0 was not switched on\n");
		return false;
	}
	vote = rd(GCC(GCC_QUP_VOTE));
	wr(GCC(GCC_QUP_VOTE), vote | VOTE_CORE | VOTE_S_AHB | VOTE_M_AHB | VOTE_CORE_2X | VOTE_S6);
	wait_ms(1);
	say("  GCC votes: %#x -> %#x; SE6 branch %#x\n", vote, rd(GCC(GCC_QUP_VOTE)), rd(GCC(GCC_S6_BRANCH)));
	clocks_read();
	announce("step 1: engine registers");
	version = rd(qup + 4);
	fw = rd(SE(GENI_FW_REVISION));
	params0 = rd(SE(SE_HW_PARAM_0));
	params1 = rd(SE(SE_HW_PARAM_1));
	sampling = version >= 0x20050000 ? 16 : 32;
	if ((version >> 28) > 3 || ((version >> 28) == 3 && ((version >> 16) & 0xfff) >= 10)) {
		tx_depth = (params0 >> 16) & 0xff;
		rx_depth = (params1 >> 16) & 0xff;
	} else {
		tx_depth = (params0 >> 16) & 0x3f;
		rx_depth = (params1 >> 16) & 0x3f;
	}
	say("  QUP version %#x; firmware %#x (protocol %u; 2=UART); status %#x; FIFOs %u/%u; DMA %#x\n",
	    version, fw, (fw >> 8) & 0xff, rd(SE(GENI_STATUS)), tx_depth, rx_depth, rd(SE(GENI_DMA_MODE)));
	if (((fw >> 8) & 0xff) != PROTO_UART) {
		say("  engine has no UART firmware: stopping\n");
		return false;
	}
	return tx_depth >= 4 && rx_depth >= 4;
}

static bool
step2(void)
{
	static const struct {
		uint8_t pin, pull;
	} pins[] = { { PIN_CTS, PULL_NONE }, { PIN_RTS, PULL_DOWN }, { PIN_TX, PULL_UP }, { PIN_RX, PULL_NONE } };
	uint8_t request = EDL_VERSION;
	const uint8_t *answer;
	uint32_t length;

	announce("step 2: UART pins, engine setup, BT_EN pulse");
	if (!se_setup()) {
		return false;
	}
	for (unsigned i = 0; i < 4; i++) {
		wr(GPIO_CFG(pins[i].pin), pins[i].pull | FUNC_QUP2_SE6 << 2);
	}
	wr(GPIO_IO(PIN_BT_EN), 0);
	wr(GPIO_CFG(PIN_BT_EN), PULL_DOWN | 1u << 9);
	wait_ms(20);
	say("  BT_EN low: sw-ctrl %u\n", rd(GPIO_IO(PIN_SW_CTRL)) & 1);
	wr(GPIO_IO(PIN_BT_EN), 2);
	enabled_pin = true;
	wait_ms(150);
	say("  BT_EN high: sw-ctrl %u; CTS %u, RX %u; status %#x, RX FIFO %#x\n",
	    rd(GPIO_IO(PIN_SW_CTRL)) & 1, rd(GPIO_IO(PIN_CTS)) & 1, rd(GPIO_IO(PIN_RX)) & 1, rd(SE(GENI_STATUS)),
	    rd(SE(GENI_RX_STATUS)));
	rx_stop();
	while (rd(SE(GENI_RX_STATUS)) & 0x1ffffff) {
		(void)rd(SE(GENI_RX_FIFO));
	}
	wr(SE(GENI_S_IRQ_CLEAR), 0xffffffff);
	wr(SE(GENI_M_IRQ_CLEAR), 0xffffffff);
	rx_head = rx_tail = 0;
	rx_start();
	answer = command(OP_EDL_PATCH, &request, 1, &length);
	if (answer == NULL) {
		say("  RX FIFO %#x; S irq %#x; M irq %#x\n", rd(SE(GENI_RX_STATUS)), rd(SE(GENI_S_IRQ_STATUS)), rd(SE(GENI_M_IRQ_STATUS)));
		return false;
	}
	if (length != 15 || answer[0] != 0 || answer[1] != EDL_VERSION) {
		say("  chip version unexpected: %u bytes\n", length);
		return false;
	}
	chip_rom = le16(answer + 3 + 6);
	say("  chip: product %#x, patch %#x, ROM %#x, SoC %#x\n", le32(answer + 3), le16(answer + 3 + 4), chip_rom,
	    le32(answer + 3 + 8));
	return chip_rom != 0;
}

static bool
step3(void)
{
	char patch[32], nvm[48] = "";
	uint8_t request = EDL_BOARD_ID, logging[2] = { 0x14, 0x00 };
	uint8_t darwin_addr[6], bd_addr_le[6] = { 0x02, 0x00, 0x57, 0x44, 0x52, 0x02 };
	bool has_darwin_addr;
	const uint8_t *answer, *fw_data;
	uint8_t *nvm_copy;
	uint64_t fw_size = 0;
	uint32_t length, rom = (chip_rom >> 4 & 0xf0) | (chip_rom & 0xf);
	uint8_t baud_code;

	has_darwin_addr = darwin_address(darwin_addr);
	if (has_darwin_addr) {
		for (unsigned i = 0; i < 6; i++) {
			bd_addr_le[i] = darwin_addr[5 - i];
		}
	}
	snprintf(patch, sizeof(patch), "hmtbtfw%02x.tlv", rom);
	fw_data = bt_fw_file(patch, &fw_size);
	if (fw_data == NULL || fw_size == 0 || fw_size > 0xffffffffULL) {
		say("step 3: %s not found in fw_tar_off or small image fw/\n", patch);
		return false;
	}
	if (wanted_baud != 0) {
		announce("step 3: UART speed change");
		if (!speed_change(wanted_baud)) {
			return false;
		}
	}
	baud_code = baud_code_of(wanted_baud == 0 ? 115200 : wanted_baud);
	if (baud_code == 0xff) {
		baud_code = 0;
	}
	if (!download(patch, fw_data, (uint32_t)fw_size, true)) {
		return false;
	}
	wait_ms(10);
	answer = command(OP_EDL_PATCH, &request, 1, &length);
	PE_parse_boot_argn("bt_nvm", nvm, sizeof(nvm));
	if (nvm[0] == 0) {
		uint32_t board = answer != NULL && length >= 5 ? (uint32_t)answer[3] << 8 | answer[4] : 0;

		say("  board id: %#x\n", board);
		if (board == 0 || board == 0xffff) {
			snprintf(nvm, sizeof(nvm), "hmtnv%02x.bin", rom);
		} else {
			snprintf(nvm, sizeof(nvm), "hmtnv%02x.b%02x", rom, board);
		}
	}
	fw_size = 0;
	fw_data = bt_fw_file(nvm, &fw_size);
	if (fw_data == NULL || fw_size == 0 || fw_size > 0x100000ULL) {
		say("step 3: %s not found (or invalid size %llu)\n", nvm, fw_size);
		return false;
	}
	nvm_copy = kalloc_data((size_t)fw_size, Z_WAITOK);
	if (nvm_copy == NULL) {
		say("step 3: no memory for %llu-byte NVM copy\n", fw_size);
		return false;
	}
	memcpy(nvm_copy, fw_data, (size_t)fw_size);
	nvm_tags(nvm_copy, (uint32_t)fw_size, baud_code, bd_addr_le);
	{
		bool ok = download(nvm, nvm_copy, (uint32_t)fw_size, false);

		kfree_data(nvm_copy, (size_t)fw_size);
		if (!ok) {
			return false;
		}
	}
	if (command(OP_DISABLE_LOGGING, logging, 2, &length) == NULL) {
		say("  (logging was not turned off)\n");
	}
	if (command(OP_RESET, NULL, 0, &length) == NULL) {
		return false;
	}
	request = EDL_BUILD_INFO;
	answer = command(OP_EDL_PATCH, &request, 1, &length);
	if (answer != NULL && length > 3) {
		say("  firmware: %.*s\n", (int)(length - 3), (const char *)answer + 3);
	}
	answer = command(OP_READ_LOCAL_VERSION, NULL, 0, &length);
	if (answer != NULL && length >= 9) {
		say("  HCI v%u rev %#x LMP v%u mfr %#x sub %#x\n", answer[1], le16(answer + 2), answer[4],
		    le16(answer + 5), le16(answer + 7));
	}
	answer = command(OP_READ_BD_ADDR, NULL, 0, &length);
	if (answer == NULL || length < 7 || memcmp(answer + 1, bd_addr_le, 6) != 0) {
		if (answer != NULL && length >= 7) {
			say("  address after NVM: %02x:%02x:%02x:%02x:%02x:%02x (applying 0xfc14)\n",
			    answer[6], answer[5], answer[4], answer[3], answer[2], answer[1]);
		}
		/* Qualcomm WCN7850 0xfc14 takes MSB-first bytes (reversed relative to NVM tag 2 / Read_BD_Addr). */
		if (send_command(OP_WRITE_BD_ADDR, has_darwin_addr ? darwin_addr : (const uint8_t[]){ 0x02, 0x52, 0x44, 0x57, 0x00, 0x02 }, 6)) {
			(void)wait_complete(OP_WRITE_BD_ADDR, 300, &length);
		}
		answer = command(OP_READ_BD_ADDR, NULL, 0, &length);
	}
	if (answer != NULL && length >= 7) {
		say("  address: %02x:%02x:%02x:%02x:%02x:%02x%s\n", answer[6], answer[5], answer[4], answer[3], answer[2], answer[1],
		    has_darwin_addr ? " (from /chosen)" : " (fallback)");
	}
	if (scan_seconds != 0) {
		le_scan(scan_seconds);
	}
	return true;
}

/* ---- board_bt_controller callbacks for board/bt_host.c -------------------------------------------- */

static int
controller_send(const uint8_t *h4, unsigned length)
{
	if (leaving) {
		return ENXIO;
	}
	if (tx_lost) {
		return EIO;
	}
	if (!uart_write(h4, length)) {
		tx_lost = true;
		say("send failed (%u bytes): controller halted\n", length);
		return EIO;
	}
	return 0;
}

static int
out_of_step(void)
{
	uint8_t byte;
	unsigned dropped = 0;
	uint64_t until = ms_now() + 50;

	while (dropped < 65536 && !leaving && ms_now() < until && bt_getc(&byte, 5, false)) {
		dropped++;
	}
	say("%u bytes discarded to resync\n", dropped);
	return -1;
}

static int
controller_receive(uint8_t *h4, unsigned room, unsigned wait_ms)
{
	uint64_t until = ms_now() + wait_ms;
	unsigned have, length = 0, header;

	if (room < 5 || leaving) {
		return 0;
	}
	do {
		uint64_t now = ms_now();
		uint32_t left = wait_ms == 0 ? 0 : (now < until ? (uint32_t)(until - now) : 0);

		if (!bt_getc(&h4[0], left, wait_ms != 0)) {
			return 0;
		}
	} while (in_band_sleep(h4[0]));
	have = 1;
	header = h4[0] == BT_H4_EVENT ? 3 : h4[0] == BT_H4_SCO ? 4 : h4[0] == BT_H4_ACL || h4[0] == BT_H4_ISO ? 5 : 0;
	if (header == 0) {
		say("unexpected H4 byte %#x\n", h4[0]);
		return out_of_step();
	}
	while (have < header || have < (length = bt_h4_length(h4, have))) {
		if (length > room) {
			say("packet of %u bytes exceeds room %u\n", length, room);
			return out_of_step();
		}
		if (!bt_getc(&h4[have], 500, false)) {
			say("packet cut short after %u bytes\n", have);
			return out_of_step();
		}
		have++;
	}
	return (int)have;
}

static void
controller_kick(void)
{
	tx_kicked = true;
	__asm__ volatile ("dmb ish" ::: "memory");
}

static const struct board_bt_controller wcn7850 = {
	.name = "WCN7850 Bluetooth",
	.send = controller_send,
	.receive = controller_receive,
	.kick = controller_kick,
};

/* ---- thread, init, quiesce ------------------------------------------------------------------------ */

static void
bt_thread(void *arg __unused, wait_result_t result __unused)
{
	uint64_t began = ms_now(), until = began + (uint64_t)wait_wifi_seconds * 1000ULL;
	uint32_t wifi_on = 0, driver_on = 0;
	bool wait_link;

	while (!hakios_wcn7850_powered() && !leaving && ms_now() < until) {
		wait_ms(50);
	}
	if (leaving) {
		goto done;
	}
	wait_link = (PE_parse_boot_argn("wifi", &wifi_on, sizeof(wifi_on)) && wifi_on == 1) ||
	    (PE_parse_boot_argn("wlan_driver", &driver_on, sizeof(driver_on)) && driver_on != 0);
	if (wait_link) {
		until = ms_now() + 30000;
		while (!hakios_wcn7850_link_up() && !leaving && ms_now() < until) {
			wait_ms(50);
		}
		say("Wi-Fi link %s after %llu ms\n", hakios_wcn7850_link_up() ? "up" : "not up", ms_now() - began);
	} else {
		wait_ms(500);
	}
	if (leaving) {
		goto done;
	}
	if (!hakios_wcn7850_powered()) {
		say("WCN7850 supplies are not on (need wifi=1 or wlan>=2): stopping\n");
		board_bt_set_state(-1);
		goto done;
	}
	gcc = ml_io_map(GCC_PHYS, GCC_SIZE);
	se = ml_io_map(SE_PHYS, SE_SIZE);
	qup = ml_io_map(QUP_PHYS & ~0xfffUL, 0x1000) + (QUP_PHYS & 0xfff);
	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	if (gcc == 0 || se == 0 || qup == 0 || tlmm == 0) {
		say("MMIO mapping failed\n");
		board_bt_set_state(-1);
		goto done;
	}
	if (rx_ring == NULL || !step1() || (last_step >= 2 && !step2()) || (last_step >= 3 && !step3())) {
		say("steps over (failed, bt=%u)\n", last_step);
		board_bt_set_state(-1);
		goto done;
	}
	if (last_step < 3) {
		say("steps over (as asked, bt=%u)\n", last_step);
		board_bt_set_state(3);
		goto done;
	}
	say("controller is up (bt=%u)\n", last_step);
	if (last_step >= 4 && !leaving) {
		int error;

		rx_head = rx_tail = 0;
		tx_kicked = false;
		tx_lost = false;
		error = board_bt_start(&wcn7850);
		if (error != 0) {
			say("board_bt_start failed: %d\n", error);
			board_bt_set_state(-1);
			if (enabled_pin) {
				wr(GPIO_IO(PIN_BT_EN), 0);
				enabled_pin = false;
			}
		} else {
			board_bt_set_state(2);
			say("handed WCN7850 Bluetooth to Darwin\n");
		}
	} else if (!leaving) {
		board_bt_set_state(3);
	}
done:
	thread_terminate(current_thread());
}

void
hakios_bt_wcn7850_init(void)
{
	thread_t thread;

	if (!hakios_board_has(HAKIOS_HAS_BLUETOOTH_WCN7850)) {
		return;
	}
	if (!PE_parse_boot_argn("bt", &last_step, sizeof(last_step)) || last_step == 0) {
		return;
	}
	if (last_step > 4) {
		last_step = 4;
	}
	pause_ms = last_step >= 4 ? 0 : 2200;
	PE_parse_boot_argn("bt_pause", &pause_ms, sizeof(pause_ms));
	PE_parse_boot_argn("bt_scan", &scan_seconds, sizeof(scan_seconds));
	PE_parse_boot_argn("bt_baud", &wanted_baud, sizeof(wanted_baud));
	PE_parse_boot_argn("bt_wait_wifi", &wait_wifi_seconds, sizeof(wait_wifi_seconds));
	rx_ring = kalloc_data(RX_RING, Z_WAITOK);
	if (rx_ring == NULL) {
		say("no memory for RX ring\n");
		return;
	}
	board_bt_set_state(1);
	if (kernel_thread_start(bt_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		board_bt_set_state(-1);
		kfree_data(rx_ring, RX_RING);
		rx_ring = NULL;
	}
}

void
hakios_bt_wcn7850_quiesce(void)
{
	leaving = true;
	__asm__ volatile ("dmb ish" ::: "memory");
	if (se != 0) {
		wr(SE(GENI_M_CTRL), CTRL_ABORT);
		wr(SE(GENI_S_CTRL), CTRL_ABORT);
	}
	if (enabled_pin && tlmm != 0) {
		wr(GPIO_IO(PIN_BT_EN), 0);
		enabled_pin = false;
	}
}

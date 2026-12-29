/*
 * A UART through a serial engine of the QUP whose firmware speaks it, polled, the way Linux's
 * drivers/tty/serial/qcom_geni_serial.c sets one up in its FIFO mode: 8N1, with CTS/RFR flow control or
 * without, a read always running on the secondary sequencer, and bytes sent as commands of the main one.
 * What both Bluetooth drivers had written out.
 *
 * The rate is the driver's: the engine's clock at one of its preset rates (`clock_select'), divided so
 * that it runs at the baud rate times darwin_geni_uart_sampling() -- darwin_geni_se_clock_plan() finds
 * the two. Bytes come out of the RX FIFO a word at a time; the last word of a read the line has gone
 * quiet after says how many of its bytes are the line's.
 *
 * darwin_geni_uart_release() stops the read and puts back what setting up wrote.
 */
#ifndef DARWIN_GENI_UART_H
#define DARWIN_GENI_UART_H

#include "geni_se.h"

#define GENI_UART_LOOPBACK_CFG  0x22c
#define GENI_UART_TX_TRANS_CFG  0x25c           /* [1] CTS ignored */
#define GENI_UART_TX_WORD_LEN   0x268
#define GENI_UART_TX_STOP_BIT_LEN 0x26c
#define GENI_UART_TX_TRANS_LEN  0x270
#define GENI_UART_RX_TRANS_CFG  0x280
#define GENI_UART_RX_WORD_LEN   0x28c
#define GENI_UART_RX_STALE_CNT  0x294           /* bit times of silence that end a read's last word */
#define GENI_UART_TX_PARITY_CFG 0x2a4
#define GENI_UART_RX_PARITY_CFG 0x2a8
#define GENI_UART_MANUAL_RFR    0x2ac
#define GENI_SE_S_CMD0          0x630
#define GENI_SE_S_CMD_CTRL      0x634           /* [2] cancel, [1] abort */
#define GENI_SE_S_IRQ_STATUS    0x640

#define GENI_UART_START         (1u << 27)      /* UART_START_TX in M_CMD0, UART_START_READ in S_CMD0 */
#define GENI_UART_RX_WM         2               /* (qcom_geni_serial.c's UART_RX_WM) */
#define GENI_UART_S_ERRORS      0x3300002eu     /* the secondary's: failure, overrun, illegal command, abort, the FIFOs' */
#define GENI_UART_S_CANCEL      (1u << 4)
#define GENI_UART_S_ABORT       (1u << 5)
#define GENI_UART_S_ACTIVE      (1u << 12)      /* GENI_STATUS: the secondary runs a command */
#define GENI_UART_TX_ROOM_US    100000          /* the TX FIFO taking a word: a tenth of a second at most */

#define GENI_UART_SAYS_NOT_SET_UP "the UART is not set up"
#define GENI_UART_SAYS_CLOCK    "no such preset or divider for the UART's clock"
#define GENI_UART_SAYS_TX_ERROR "the serial engine says the transmit failed"
#define GENI_UART_SAYS_TX_FULL  "the TX FIFO stays full"
#define GENI_UART_SAYS_TIMEOUT  "the transmit did not end in time"

/* the UART's registers setting it up writes, kept to be put back */
static const uint16_t darwin_geni_uart_kept[] = {
	GENI_UART_LOOPBACK_CFG, GENI_UART_TX_TRANS_CFG, GENI_UART_TX_WORD_LEN, GENI_UART_TX_STOP_BIT_LEN, GENI_UART_RX_TRANS_CFG,
	GENI_UART_RX_WORD_LEN, GENI_UART_RX_STALE_CNT, GENI_UART_TX_PARITY_CFG, GENI_UART_RX_PARITY_CFG, GENI_UART_MANUAL_RFR,
};
#define GENI_UART_KEPT          (sizeof(darwin_geni_uart_kept) / sizeof(darwin_geni_uart_kept[0]))

struct darwin_geni_uart {
	struct darwin_geni_se se;
	bool            set_up;
	uint32_t        word;           /* a word of the RX FIFO not yet all taken ... */
	unsigned        left;           /* ... and its bytes left */
	unsigned        rx_errors, thrown;      /* the read's errors cleared; last words that said more bytes than a word holds */
	uint32_t        kept[GENI_UART_KEPT];
};

/* how many samples a bit: 16 from QUP 2.5 on, 32 before (qcom_geni_serial.c) */
static inline unsigned __attribute__((unused))
darwin_geni_uart_sampling(uint32_t qup_version)
{
	return qup_version >= 0x20050000 ? 16 : 32;
}

/* wait for a status bit of the secondary sequencer, `us' at most */
static inline bool
darwin_geni_uart_s_wait(const struct darwin_geni_se *se, uint32_t bit, uint32_t us)
{
	for (uint32_t waited = 0;; waited += 10) {
		if (darwin_geni_se_rd(se, GENI_SE_S_IRQ_STATUS) & bit) {
			return true;
		}
		if (waited >= us) {
			return false;
		}
		spin_us(10);
	}
}

/*
 * The read stopped: cancelled, aborted when it does not take the cancel (qcom_geni_serial.c's
 * stop_rx_fifo), what is in the RX FIFO thrown away, its status cleared. False when it took neither.
 */
static inline bool
darwin_geni_uart_stop_rx(struct darwin_geni_uart *u)
{
	const struct darwin_geni_se *se = &u->se;
	bool done = true;

	if (darwin_geni_se_rd(se, GENI_SE_STATUS) & GENI_UART_S_ACTIVE) {
		darwin_geni_se_wr(se, GENI_SE_S_CMD_CTRL, 1u << 2);
		done = darwin_geni_uart_s_wait(se, GENI_UART_S_CANCEL, GENI_SE_CANCEL_US);
		if (!done) {
			darwin_geni_se_wr(se, GENI_SE_S_CMD_CTRL, 1u << 1);
			done = darwin_geni_uart_s_wait(se, GENI_UART_S_ABORT, GENI_SE_CANCEL_US);
		}
	}
	for (unsigned i = 0; i < 256 && (darwin_geni_se_rd(se, GENI_SE_RX_FIFO_STATUS) & 0x01ffffff); i++) {
		(void)darwin_geni_se_rd(se, GENI_SE_RX_FIFO);
	}
	darwin_geni_se_wr(se, GENI_SE_S_IRQ_CLEAR, 0xffffffff);
	u->left = 0;
	if (!done) {
		darwin_say("geni-uart: %s: the read takes neither a cancel nor an abort (status %#x)\n", se->name,
		    darwin_geni_se_rd(se, GENI_SE_STATUS));
	}
	return done;
}

/* The read stopped and started again: the next bytes are the line's from here on. False if it would not stop. */
static inline bool __attribute__((unused))
darwin_geni_uart_restart_rx(struct darwin_geni_uart *u)
{
	if (!u->set_up) {
		return false;
	}
	if (!darwin_geni_uart_stop_rx(u)) {
		return false;
	}
	darwin_geni_se_wr(&u->se, GENI_SE_S_CMD0, GENI_UART_START);
	return true;
}

/*
 * The UART 8N1, with flow control by CTS and RFR or without, its clock at preset `clock_select' divided by
 * `divider' (both sequencers), a read started. NULL, or what is wrong: then nothing was written.
 */
static inline const char * __attribute__((unused))
darwin_geni_uart_setup(struct darwin_geni_uart *u, unsigned clock_select, uint32_t divider, bool flow)
{
	const struct darwin_geni_se *se = &u->se;
	const char *wrong = darwin_geni_se_check(&u->se, GENI_SE_UART);

	if (wrong != NULL) {
		return wrong;
	}
	if (clock_select > 7 || divider == 0 || divider > 0xfff) {
		return GENI_UART_SAYS_CLOCK;
	}
	if (!u->se.saved) {
		for (unsigned i = 0; i < GENI_UART_KEPT; i++) {
			u->kept[i] = darwin_geni_se_rd(se, darwin_geni_uart_kept[i]);
		}
	}
	if (u->set_up) {
		(void)darwin_geni_uart_stop_rx(u);
	}
	/* geni_se_init(UART_RX_WM, the RX FIFO's depth less two): no TX watermark, the secondary's status too */
	darwin_geni_se_init(&u->se, GENI_UART_RX_WM, u->se.rx_depth - 2, GENI_SE_M_POLLED & ~GENI_SE_M_TX_WATERMARK, GENI_SE_M_POLLED);
	darwin_geni_se_wr(se, GENI_UART_LOOPBACK_CFG, 0);
	darwin_geni_se_wr(se, GENI_UART_TX_TRANS_CFG, flow ? 0 : 2);
	darwin_geni_se_wr(se, GENI_UART_TX_WORD_LEN, 8);
	darwin_geni_se_wr(se, GENI_UART_TX_STOP_BIT_LEN, 0);
	darwin_geni_se_wr(se, GENI_UART_RX_TRANS_CFG, 0);
	darwin_geni_se_wr(se, GENI_UART_RX_WORD_LEN, 8);
	darwin_geni_se_wr(se, GENI_UART_RX_STALE_CNT, 10 * 16);        /* sixteen characters' silence */
	darwin_geni_se_wr(se, GENI_UART_TX_PARITY_CFG, 0);
	darwin_geni_se_wr(se, GENI_UART_RX_PARITY_CFG, 0);
	darwin_geni_se_wr(se, GENI_UART_MANUAL_RFR, 0);
	(void)darwin_geni_se_packing(&u->se, 8, 4, false, true, true);
	(void)darwin_geni_se_clock(&u->se, clock_select, divider, true);
	darwin_geni_se_wr(se, GENI_SE_S_CMD0, GENI_UART_START);
	u->set_up = true;
	u->left = 0;
	return NULL;
}

/* a transmit gone wrong: the command cancelled, or aborted (bsd/dev/board/soc/geni_se.h), the reason said and given */
static inline const char *
darwin_geni_uart_tx_failed(const struct darwin_geni_uart *u, const char *wrong, uint32_t status)
{
	darwin_say("geni-uart: %s: %s (status %#x)\n", u->se.name, wrong, status);
	(void)darwin_geni_se_cancel(&u->se);
	return wrong;
}

/*
 * `length' bytes out, a word at a time as the TX FIFO has room, and the wait for the command's end: at
 * most `us' after the last word went in. NULL, or what went wrong (the command then cancelled).
 */
static inline const char * __attribute__((unused))
darwin_geni_uart_write(struct darwin_geni_uart *u, const uint8_t *bytes, uint32_t length, uint32_t us)
{
	const struct darwin_geni_se *se = &u->se;

	if (!u->set_up) {
		return GENI_UART_SAYS_NOT_SET_UP;
	}
	if (length == 0) {
		return NULL;
	}
	darwin_geni_se_wr(se, GENI_SE_M_IRQ_CLEAR, 0xffffffff);
	darwin_geni_se_wr(se, GENI_UART_TX_TRANS_LEN, length);
	darwin_geni_se_wr(se, GENI_SE_M_CMD0, GENI_UART_START);
	for (uint32_t i = 0; i < length; i += 4) {
		uint32_t word = 0;

		for (uint32_t j = 0; j < 4 && i + j < length; j++) {
			word |= (uint32_t)bytes[i + j] << (8 * j);
		}
		for (uint32_t waited = 0; (darwin_geni_se_rd(se, GENI_SE_TX_FIFO_STATUS) & 0x0fffffff) >= se->tx_depth; waited += 10) {
			uint32_t status = darwin_geni_se_rd(se, GENI_SE_M_IRQ_STATUS);

			if (status & GENI_SE_M_ERRORS) {
				return darwin_geni_uart_tx_failed(u, GENI_UART_SAYS_TX_ERROR, status);
			}
			if (waited >= GENI_UART_TX_ROOM_US) {
				return darwin_geni_uart_tx_failed(u, GENI_UART_SAYS_TX_FULL, status);
			}
			spin_us(10);
		}
		darwin_geni_se_wr(se, GENI_SE_TX_FIFO, word);
	}
	for (uint32_t waited = 0;; waited += 10) {
		uint32_t status = darwin_geni_se_rd(se, GENI_SE_M_IRQ_STATUS);

		if (status & GENI_SE_M_ERRORS) {
			return darwin_geni_uart_tx_failed(u, GENI_UART_SAYS_TX_ERROR, status);
		}
		if (status & GENI_SE_M_CMD_DONE) {
			darwin_geni_se_wr(se, GENI_SE_M_IRQ_CLEAR, status);
			return NULL;
		}
		if (waited >= us) {
			return darwin_geni_uart_tx_failed(u, GENI_UART_SAYS_TIMEOUT, status);
		}
		spin_us(10);
	}
}

/*
 * A byte the line gave, if there is one now: from the word last taken out of the RX FIFO, else from the
 * next. The read's errors are cleared and counted; a last word that says it holds more bytes than a word
 * does is taken out and thrown away (left there, it would stop every read after it). Never waits.
 */
static inline bool __attribute__((unused))
darwin_geni_uart_byte(struct darwin_geni_uart *u, uint8_t *byte)
{
	const struct darwin_geni_se *se = &u->se;

	if (!u->set_up) {
		return false;
	}
	for (unsigned tries = 0; tries < 4; tries++) {
		uint32_t errors, status, words;

		if (u->left > 0) {
			*byte = (uint8_t)u->word;
			u->word >>= 8;
			u->left--;
			return true;
		}
		errors = darwin_geni_se_rd(se, GENI_SE_S_IRQ_STATUS) & GENI_UART_S_ERRORS;
		if (errors != 0) {
			darwin_geni_se_wr(se, GENI_SE_S_IRQ_CLEAR, errors);
			if (u->rx_errors++ < 4) {
				darwin_say("geni-uart: %s: read error %#x\n", se->name, errors);
			}
		}
		status = darwin_geni_se_rd(se, GENI_SE_RX_FIFO_STATUS);
		words = status & 0x01ffffff;
		if (words == 0) {
			return false;
		}
		u->left = 4;
		if (words == 1 && (status & (1u << 31))) {
			unsigned valid = status >> 28 & 7;

			if (valid > 4) {
				(void)darwin_geni_se_rd(se, GENI_SE_RX_FIFO);
				u->left = 0;
				if (u->thrown++ < 4) {
					darwin_say("geni-uart: %s: the RX FIFO's last word said to hold %u bytes of 4: thrown away\n", se->name,
					    valid);
				}
				continue;
			}
			u->left = valid != 0 ? valid : 4;
		}
		u->word = darwin_geni_se_rd(se, GENI_SE_RX_FIFO);
	}
	return false;
}

/* The read stopped, the UART's registers and the engine's as they were found */
static inline void __attribute__((unused))
darwin_geni_uart_release(struct darwin_geni_uart *u)
{
	if (u->se.base == 0) {
		return;
	}
	if (u->set_up) {
		(void)darwin_geni_uart_stop_rx(u);
	}
	if (u->se.saved) {
		for (unsigned i = 0; i < GENI_UART_KEPT; i++) {
			darwin_geni_se_wr(&u->se, darwin_geni_uart_kept[i], u->kept[i]);
		}
	}
	darwin_geni_se_restore(&u->se);
	u->set_up = false;
}

#endif /* DARWIN_GENI_UART_H */

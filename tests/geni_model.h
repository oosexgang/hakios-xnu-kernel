/*
 * A model of a serial engine of Qualcomm's QUP (bsd/dev/board/soc/geni_se.h, geni_i2c.h) in its FIFO mode:
 * its registers by offset, what its firmware and FIFOs say of themselves, a command cancelled or aborted
 * (or only aborted, or neither, when it is deaf), and, for an engine whose firmware speaks I2C, a bus with one device on
 * it, as Linux's i2c-qcom-geni.c drives one:
 *
 *   0x26c, 0x270       the bytes a write, a read will have
 *   0x600 M_CMD0       [31:27] 1 write, 2 read; [15:9] the device's address; [2] no stop after it
 *   0x700 TX FIFO      a word, the first byte in its lowest; 0x780 RX FIFO likewise
 *   0x610 the status   done [0], failure [3], cancel [4], abort [5], NACK [10]; what 0x618 clears
 *
 * A command not acknowledged says NACK, and in 0x910 (GP length) the bytes that went before it: 0 when
 * the address was not, more when the device stopped taking data (`nack_at'). An error of the bus can be
 * made to come with the next command (`inject').
 *
 * The device takes the first byte of a write as the register it is to be read or written at, and the
 * rest as that register's and the next ones'; a read gives its registers from there. It can be away
 * (every command not acknowledged) or hold the bus (a command that never ends). The model counts the TX
 * FIFO's words not yet gone out and notices more than it holds, and a command started while one runs.
 */
#ifndef GENI_MODEL_H
#define GENI_MODEL_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define GENI_MODEL_BASE         0x00a90000u
#define GENI_MODEL_FIFO         64              /* the RX FIFO's words the model can hold */

static struct {
	uint32_t regs[0x4000 / 4];
	unsigned protocol, version, tx_depth, rx_depth, width;
	bool no_fifo;
	bool deaf;                      /* takes neither a cancel nor an abort */
	bool no_cancel;                 /* takes an abort, not a cancel */
	uint32_t inject;                /* status bits the next command ends with, failed */
	uint32_t short_by;              /* a read ends so many bytes early, as if done */
	bool tx_status_lies;            /* the TX FIFO's status reads all ones */
	unsigned slow, looks;           /* a slow line: the TX FIFO's words go out at one look in so many (0: two words every look) */
	/* with UART firmware: what went out, and the read on the secondary sequencer */
	uint8_t uart_out[512];
	uint32_t uart_sent;
	bool s_running, s_deaf, s_no_cancel;
	uint32_t s_status;
	unsigned s_starts, s_overruns, s_cancels, s_aborts;
	unsigned bad_last;              /* the last word's valid bytes said as this (0: as they are) */
	/* the command running */
	bool running;
	unsigned op, addr;
	bool stop;
	uint32_t length, done_bytes;    /* its bytes, and of them gone out or come in */
	uint32_t tx_words, most_tx_words, over_depth;
	uint32_t rx[GENI_MODEL_FIFO], rx_head, rx_tail, rx_last_bytes;
	uint32_t status;
	unsigned commands, while_running, cancels, aborts, stops, elsewhere, reads, writes;
	/* the device on the bus */
	struct {
		unsigned addr;
		bool away, holds;       /* not there; holds the bus: a command never ends */
		uint32_t nack_at;       /* a write's byte it does not acknowledge (0: every one) */
		bool pointed;           /* this write's first byte has been taken as its register */
		uint8_t at, reg[256];
		uint32_t written;
	} dev;
} geni;

static inline void
geni_model_reset(unsigned protocol)
{
	memset(&geni, 0, sizeof(geni));
	geni.protocol = protocol;
	geni.version = 0x12;
	geni.tx_depth = geni.rx_depth = 16;
	geni.width = 32;
	geni.dev.addr = 0x38;
}

static inline uint32_t *
geni_reg(uint32_t offset)
{
	return &geni.regs[(offset & 0x3fff) / 4];
}

/* the command goes on: the TX FIFO's bytes to the device, the device's into the RX FIFO while it has room */
static inline void
geni_wire(void)
{
	if (!geni.running || geni.dev.holds) {
		geni.tx_words = geni.running ? geni.tx_words : 0;
		return;
	}
	if (geni.op == 2) {
		uint32_t length = geni.length > geni.short_by ? geni.length - geni.short_by : 0;

		while (geni.done_bytes < length && geni.rx_tail - geni.rx_head < geni.rx_depth) {
			uint32_t word = 0, n = 0;

			while (n < 4 && geni.done_bytes < length) {
				word |= (uint32_t)geni.dev.reg[geni.dev.at++] << (8 * n++);
				geni.done_bytes++;
			}
			geni.rx[geni.rx_tail++ % GENI_MODEL_FIFO] = word;
			geni.rx_last_bytes = n;
		}
		if (geni.done_bytes == length) {
			geni.done_bytes = geni.length;  /* (done, short) */
		}
	} else {
		if (geni.slow == 0) {
			geni.tx_words = geni.tx_words > 2 ? geni.tx_words - 2 : 0;     /* (two words a look; their bytes were taken as they came) */
		} else if (++geni.looks % geni.slow == 0 && geni.tx_words > 0) {
			geni.tx_words--;
		}
	}
	if (geni.done_bytes == geni.length && geni.tx_words == 0) {
		geni.running = false;
		geni.status |= 1;
		geni.stops += geni.stop;
	}
}

static inline uint32_t
geni_model_rd(vm_offset_t address)
{
	uint32_t offset = (uint32_t)(address - GENI_MODEL_BASE);

	geni.reads++;
	if (address < GENI_MODEL_BASE || offset >= 0x4000) {
		geni.elsewhere++;
		return 0;
	}
	switch (offset) {
	case 0x040: return geni.running | (uint32_t)geni.s_running << 12;
	case 0x640: return geni.s_status;
	case 0x064: return geni.no_fifo;
	case 0x068: return geni.protocol << 8 | geni.version;
	case 0xe24: return geni.width << 24 | geni.tx_depth << 16;
	case 0xe28: return geni.width << 24 | geni.rx_depth << 16;
	case 0x610:
		geni_wire();
		return geni.status;
	case 0x800:
		geni_wire();
		return geni.tx_status_lies ? 0xffffffffu : geni.tx_words;
	case 0x804: {
		uint32_t words, status;

		geni_wire();
		words = geni.rx_tail - geni.rx_head;
		status = words;
		if (words > 0 && (geni.protocol == 2 || !geni.running) && (geni.rx_last_bytes % 4 != 0 || geni.bad_last)) {
			status |= 0x80000000u | (geni.bad_last ? geni.bad_last : geni.rx_last_bytes % 4) << 28;
		}
		return status;
	}
	case 0x780:
		return geni.rx_head < geni.rx_tail ? geni.rx[geni.rx_head++ % GENI_MODEL_FIFO] : 0;
	}
	return *geni_reg(offset);
}

static inline void
geni_model_wr(vm_offset_t address, uint32_t value)
{
	uint32_t offset = (uint32_t)(address - GENI_MODEL_BASE);

	geni.writes++;
	if (address < GENI_MODEL_BASE || offset >= 0x4000) {
		geni.elsewhere++;
		return;
	}
	*geni_reg(offset) = value;
	switch (offset) {
	case 0x600:
		geni.commands++;
		if (geni.running) {
			geni.while_running++;
			fprintf(stderr, "MODEL: a command started while one runs\n");
		}
		geni.op = value >> 27;
		geni.addr = value >> 9 & 0x7f;
		geni.stop = !(value & 4);
		geni.length = geni.op == 2 || geni.protocol == 2 ? *geni_reg(0x270) : *geni_reg(0x26c);
		geni.done_bytes = 0;
		if (geni.protocol != 2) {
			geni.rx_head = geni.rx_tail = 0;        /* (a UART's RX FIFO is its read's, not this command's) */
		}
		geni.dev.pointed = false;
		*geni_reg(0x910) = 0;
		if (geni.protocol == 3 && (geni.dev.away || geni.addr != geni.dev.addr)) {
			geni.status |= 1u << 10 | 1u << 3 | 1;  /* not acknowledged: NACK, failure, done */
			break;
		}
		if (geni.inject != 0) {
			geni.status |= geni.inject | 1u << 3 | 1;
			geni.inject = 0;
			break;
		}
		geni.running = true;
		break;
	case 0x618:
		geni.status &= ~value;
		break;
	case 0x630:                             /* the read started */
		if (geni.s_running) {
			geni.s_overruns++;
			geni.s_status |= 1u << 1;
			fprintf(stderr, "MODEL: a read started while one runs\n");
			break;
		}
		geni.s_running = true;
		geni.s_starts++;
		break;
	case 0x634:
		geni.s_cancels += (value & 4) != 0;
		geni.s_aborts += (value & 2) != 0;
		if (!geni.s_deaf && !((value & 4) && geni.s_no_cancel)) {
			geni.s_status |= value & 4 ? 1u << 4 : value & 2 ? 1u << 5 : 0;
			geni.s_running = false;
		}
		break;
	case 0x648:
		geni.s_status &= ~value;
		break;
	case 0x604:
		geni.cancels += (value & 4) != 0;
		geni.aborts += (value & 2) != 0;
		if (!geni.deaf && !((value & 4) && geni.no_cancel)) {
			geni.status |= value & 4 ? 1u << 4 : value & 2 ? 1u << 5 : 0;
			geni.running = false;
			geni.dev.holds = false;
		}
		break;
	case 0x700:
		if (!geni.running) {
			break;
		}
		if (++geni.tx_words > geni.tx_depth) {
			geni.over_depth++;
			fprintf(stderr, "MODEL: a word into a full TX FIFO\n");
		}
		if (geni.tx_words > geni.most_tx_words) {
			geni.most_tx_words = geni.tx_words;
		}
		for (int j = 0; j < 4 && geni.done_bytes < geni.length; j++, geni.done_bytes++) {
			uint8_t byte = (uint8_t)(value >> (8 * j));

			if (geni.protocol == 2) {
				if (geni.uart_sent < sizeof(geni.uart_out)) {
					geni.uart_out[geni.uart_sent] = byte;
				}
				geni.uart_sent++;
				continue;
			}

			if (geni.dev.nack_at != 0 && geni.done_bytes == geni.dev.nack_at) {
				*geni_reg(0x910) = geni.done_bytes;
				geni.status |= 1u << 10 | 1u << 3 | 1;
				geni.running = false;
				break;
			}

			if (!geni.dev.pointed) {
				geni.dev.at = byte;
				geni.dev.pointed = true;
			} else {
				geni.dev.reg[geni.dev.at++] = byte;
				geni.dev.written++;
			}
		}
		break;
	}
}

/* with UART firmware: bytes from the line into the RX FIFO, while the read runs; the last word a part one */
static inline void
geni_uart_feed(const uint8_t *bytes, uint32_t length)
{
	for (uint32_t i = 0; geni.s_running && i < length; i += 4) {
		uint32_t word = 0, n = 0;

		while (n < 4 && i + n < length) {
			word |= (uint32_t)bytes[i + n] << (8 * n);
			n++;
		}
		geni.rx[geni.rx_tail++ % GENI_MODEL_FIFO] = word;
		geni.rx_last_bytes = n;
	}
}

#endif /* GENI_MODEL_H */

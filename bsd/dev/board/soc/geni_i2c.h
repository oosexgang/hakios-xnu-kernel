/*
 * I2C through a serial engine of the QUP whose firmware speaks it, polled, the way Linux's
 * drivers/i2c/busses/i2c-qcom-geni.c drives one in its FIFO mode: the bus's rate from the engine's clock
 * (a divider and the SCL's high, low and cycle counts), and messages -- a write, a read -- each one command
 * of the engine, the bus held between them (a repeated start) and stopped after the last.
 *
 * A message's bytes go a word at a time into the TX FIFO, never more than it holds; a read's come out of
 * the RX FIFO as the engine fills it. A device that does not acknowledge its address is said apart from
 * one that stops acknowledging data (the engine's GP length: the bytes that went before); an error of the
 * bus (a start or stop where none belongs, arbitration lost), a command that fails, and one that does not
 * end in time are each said, and the command is cancelled, or aborted, unless it ended at the address. A
 * read the engine says is done before all its bytes came is said too, not taken as whole.
 *
 * The engine is set up (bsd/dev/board/soc/geni_se.h) when the bus is, and darwin_geni_i2c_release() puts back what
 * was there. Its clock is the driver's to switch on first, at `source_hz', the engine's preset rate
 * `clock_select': 19.2 or 32 MHz, the rates Linux has the SCL's counts for.
 */
#ifndef DARWIN_GENI_I2C_H
#define DARWIN_GENI_I2C_H

#include "geni_se.h"

#define GENI_I2C_TX_TRANS_LEN   0x26c
#define GENI_I2C_RX_TRANS_LEN   0x270
#define GENI_I2C_SCL_COUNTERS   0x278           /* [29:20] high, [19:10] low, [9:0] the cycle */
#define GENI_I2C_M_GP_LENGTH    0x910           /* the bytes a command moved before it stopped */

#define GENI_I2C_WRITE          1u              /* M_CMD0's operations */
#define GENI_I2C_READ           2u
#define GENI_I2C_STOP_STRETCH   (1u << 2)       /* no stop after this message: the bus is held for the next */

#define GENI_I2C_ERRORS         (GENI_SE_M_CMD_OVERRUN | GENI_SE_M_ILLEGAL_CMD | GENI_SE_M_CMD_FAILURE | GENI_SE_M_GP_IRQ(1) | \
	                         GENI_SE_M_GP_IRQ(3) | GENI_SE_M_GP_IRQ(4))     /* SE_I2C_ERR */
#define GENI_I2C_NACK           GENI_SE_M_GP_IRQ(1)
#define GENI_I2C_BUS_PROTO      GENI_SE_M_GP_IRQ(3)
#define GENI_I2C_ARB_LOST       GENI_SE_M_GP_IRQ(4)
#define GENI_I2C_LONGEST        0xffffffu       /* a message's bytes at most (TRANS_LEN's 24 bits) */

#define GENI_I2C_SAYS_RATE      "no SCL counts for that rate from that clock"
#define GENI_I2C_SAYS_NOT_SET_UP "the I2C bus is not set up"
#define GENI_I2C_SAYS_LENGTH    "a message of no bytes, or more than the engine counts"
#define GENI_I2C_SAYS_BUSY      "the serial engine runs a command already"
#define GENI_I2C_SAYS_ADDR_NACK "no device acknowledged the address"
#define GENI_I2C_SAYS_DATA_NACK "the device stopped acknowledging data"
#define GENI_I2C_SAYS_BUS_PROTO "a start or stop on the bus where none belongs"
#define GENI_I2C_SAYS_ARB_LOST  "arbitration lost: the clock line cannot be driven"
#define GENI_I2C_SAYS_FAILED    "the serial engine says the command failed"
#define GENI_I2C_SAYS_TIMEOUT   "the I2C command did not end in time"
#define GENI_I2C_SAYS_SHORT     "the serial engine ended a read short"

/* The SCL's counts for a bus rate from a source rate: Linux's geni_i2c_clk_map_19p2mhz and _32mhz */
struct darwin_geni_i2c_timing {
	uint32_t source_hz, bus_hz;
	uint16_t divider, high, low, cycle;
};

static const struct darwin_geni_i2c_timing darwin_geni_i2c_timings[] = {
	{ 19200000, 100000, 7, 10, 12, 26 }, { 19200000, 400000, 2, 5, 11, 22 }, { 19200000, 1000000, 1, 2, 8, 18 },
	{ 32000000, 100000, 12, 9, 10, 26 }, { 32000000, 400000, 4, 3, 9, 19 }, { 32000000, 1000000, 2, 3, 5, 15 },
};

struct darwin_geni_i2c {
	struct darwin_geni_se se;
	uint32_t        source_hz;      /* the engine's clock, at its preset rate ... */
	unsigned        clock_select;   /* ... number so many */
	const struct darwin_geni_i2c_timing *timing;    /* (darwin_geni_i2c_setup()) */
	uint32_t        found_scl;      /* SCL_COUNTERS as it was */
};

/* one message: `length' bytes to or from the device at `addr' (7 bits) */
struct darwin_geni_i2c_msg {
	uint8_t         addr;
	bool            read;
	uint8_t *       buf;
	uint32_t        length;
};

/*
 * The bus at `bus_hz' (100 kHz, 400 kHz or 1 MHz): the engine checked for I2C firmware and its FIFOs, set
 * up for FIFO mode and bytes most significant bit first as geni_i2c_init() sets it, its clock and the SCL's
 * counts as qcom_geni_i2c_conf() writes them. NULL, or what is wrong; nothing is written unless it is NULL.
 */
static inline const char * __attribute__((unused))
darwin_geni_i2c_setup(struct darwin_geni_i2c *i2c, uint32_t bus_hz)
{
	const struct darwin_geni_i2c_timing *t = NULL;
	const char *wrong;

	i2c->timing = NULL;
	for (unsigned i = 0; i < sizeof(darwin_geni_i2c_timings) / sizeof(darwin_geni_i2c_timings[0]); i++) {
		if (darwin_geni_i2c_timings[i].source_hz == i2c->source_hz && darwin_geni_i2c_timings[i].bus_hz == bus_hz) {
			t = &darwin_geni_i2c_timings[i];
		}
	}
	if (i2c->se.base == 0) {
		return GENI_SE_SAYS_NOT_MAPPED;
	}
	if (t == NULL || i2c->clock_select > 7) {
		darwin_say("geni-i2c: %s: no counts for %u Hz from %u Hz (preset %u)\n", i2c->se.name, bus_hz, i2c->source_hz,
		    i2c->clock_select);
		return GENI_I2C_SAYS_RATE;
	}
	wrong = darwin_geni_se_check(&i2c->se, GENI_SE_I2C);
	if (wrong != NULL) {
		return wrong;
	}
	if (!i2c->se.saved) {
		i2c->found_scl = darwin_geni_se_rd(&i2c->se, GENI_I2C_SCL_COUNTERS);
	}
	darwin_geni_se_init(&i2c->se, i2c->se.tx_depth - 1, i2c->se.tx_depth, GENI_SE_M_POLLED, 0);
	(void)darwin_geni_se_packing(&i2c->se, 8, 4, true, true, true);
	(void)darwin_geni_se_clock(&i2c->se, i2c->clock_select, t->divider, false);
	darwin_geni_se_wr(&i2c->se, GENI_I2C_SCL_COUNTERS, (uint32_t)t->high << 20 | (uint32_t)t->low << 10 | t->cycle);
	i2c->timing = t;
	return NULL;
}

/* what the engine says went wrong with the command, from its status: NULL when nothing did */
static inline const char *
darwin_geni_i2c_error(const struct darwin_geni_i2c *i2c, uint32_t status)
{
	if (status & GENI_I2C_NACK) {
		return darwin_geni_se_rd(&i2c->se, GENI_I2C_M_GP_LENGTH) == 0 ? GENI_I2C_SAYS_ADDR_NACK : GENI_I2C_SAYS_DATA_NACK;
	}
	if (status & GENI_I2C_BUS_PROTO) {
		return GENI_I2C_SAYS_BUS_PROTO;
	}
	if (status & GENI_I2C_ARB_LOST) {
		return GENI_I2C_SAYS_ARB_LOST;
	}
	if (status & GENI_I2C_ERRORS) {
		return GENI_I2C_SAYS_FAILED;
	}
	return NULL;
}

/* one message, one command: its bytes in and out of the FIFOs until it ends, fails, or the time is up */
static inline const char *
darwin_geni_i2c_one(struct darwin_geni_i2c *i2c, const struct darwin_geni_i2c_msg *m, bool last)
{
	const struct darwin_geni_se *se = &i2c->se;
	uint32_t param = (uint32_t)(m->addr & 0x7f) << 9 | (last ? 0 : GENI_I2C_STOP_STRETCH);
	/* nine clocks a byte, twice over, and a millisecond besides */
	uint32_t us = (uint32_t)(((uint64_t)m->length + 1) * 9 * 2000000 / i2c->timing->bus_hz) + 1000;
	uint32_t put = 0, got = 0, waited = 0;
	const char *wrong;
	bool over = false;              /* the command ended: nothing to cancel */

	darwin_geni_se_wr(se, m->read ? GENI_I2C_RX_TRANS_LEN : GENI_I2C_TX_TRANS_LEN, m->length);
	darwin_geni_se_wr(se, GENI_SE_M_CMD0, (m->read ? GENI_I2C_READ : GENI_I2C_WRITE) << 27 | param);
	for (;;) {
		uint32_t status = darwin_geni_se_rd(se, GENI_SE_M_IRQ_STATUS);

		if (status & GENI_I2C_ERRORS) {
			wrong = darwin_geni_i2c_error(i2c, status);
			over = (status & GENI_I2C_NACK) && darwin_geni_se_rd(se, GENI_I2C_M_GP_LENGTH) == 0;
			break;
		}
		if (m->read) {
			for (uint32_t words = darwin_geni_se_rd(se, GENI_SE_RX_FIFO_STATUS) & 0x01ffffff; words > 0; words--) {
				uint32_t word = darwin_geni_se_rd(se, GENI_SE_RX_FIFO);

				for (unsigned j = 0; j < 4 && got < m->length; j++) {
					m->buf[got++] = (uint8_t)(word >> (8 * j));
				}
			}
		} else {
			for (uint32_t room = se->tx_depth - (darwin_geni_se_rd(se, GENI_SE_TX_FIFO_STATUS) & 0x0fffffff);
			    room > 0 && room <= se->tx_depth && put < m->length; room--) {
				uint32_t word = 0;

				for (unsigned j = 0; j < 4 && put < m->length; j++) {
					word |= (uint32_t)m->buf[put++] << (8 * j);
				}
				darwin_geni_se_wr(se, GENI_SE_TX_FIFO, word);
			}
		}
		if ((status & GENI_SE_M_CMD_DONE) && m->read && got < m->length) {
			wrong = GENI_I2C_SAYS_SHORT;
			over = true;
			break;
		}
		if (status & GENI_SE_M_CMD_DONE) {
			darwin_geni_se_wr(se, GENI_SE_M_IRQ_CLEAR, status);
			return NULL;
		}
		if (waited >= us) {
			wrong = GENI_I2C_SAYS_TIMEOUT;
			break;
		}
		spin_us(10);
		waited += 10;
	}
	darwin_say("geni-i2c: %s: %s 0x%02x, %u of %u bytes: %s\n", se->name, m->read ? "reading from" : "writing to", m->addr,
	    m->read ? got : put, m->length, wrong);
	if (over) {
		darwin_geni_se_wr(se, GENI_SE_M_IRQ_CLEAR, 0xffffffff);         /* (at the address, or a read short) */
	} else {
		(void)darwin_geni_se_cancel(se);
	}
	return wrong;
}

/*
 * `count' messages, the bus held between them and stopped after the last (geni_i2c_fifo_xfer()). NULL,
 * or what went wrong: the messages after it are not sent. Nothing is written for a bus not set up, a
 * message of no bytes, or an engine that runs a command already.
 */
static inline const char * __attribute__((unused))
darwin_geni_i2c_transfer(struct darwin_geni_i2c *i2c, const struct darwin_geni_i2c_msg *msgs, unsigned count)
{
	if (i2c->timing == NULL || i2c->se.base == 0) {
		return GENI_I2C_SAYS_NOT_SET_UP;
	}
	for (unsigned i = 0; i < count; i++) {
		if (msgs[i].length == 0 || msgs[i].length > GENI_I2C_LONGEST || msgs[i].buf == NULL) {
			return GENI_I2C_SAYS_LENGTH;
		}
	}
	if (darwin_geni_se_rd(&i2c->se, GENI_SE_STATUS) & 1) {
		darwin_say("geni-i2c: %s runs a command already (status %#x)\n", i2c->se.name, darwin_geni_se_rd(&i2c->se, GENI_SE_STATUS));
		return GENI_I2C_SAYS_BUSY;
	}
	for (unsigned i = 0; i < count; i++) {
		const char *wrong = darwin_geni_i2c_one(i2c, &msgs[i], i + 1 == count);

		if (wrong != NULL) {
			return wrong;
		}
	}
	return NULL;
}

/* `length' bytes from the device's registers from `reg' on: the register written, then read, one transfer */
static inline const char * __attribute__((unused))
darwin_geni_i2c_read_reg(struct darwin_geni_i2c *i2c, uint8_t addr, uint8_t reg, uint8_t *buf, uint32_t length)
{
	struct darwin_geni_i2c_msg msgs[2] = { { addr, false, &reg, 1 }, { addr, true, buf, length } };

	return darwin_geni_i2c_transfer(i2c, msgs, 2);
}

/* `length' bytes (at most 31) into the device's registers from `reg' on */
static inline const char * __attribute__((unused))
darwin_geni_i2c_write_reg(struct darwin_geni_i2c *i2c, uint8_t addr, uint8_t reg, const uint8_t *buf, uint32_t length)
{
	uint8_t bytes[32];
	struct darwin_geni_i2c_msg msg = { addr, false, bytes, length + 1 };

	if (length == 0 || length >= sizeof(bytes)) {
		return GENI_I2C_SAYS_LENGTH;
	}
	bytes[0] = reg;
	for (uint32_t i = 0; i < length; i++) {
		bytes[i + 1] = buf[i];
	}
	return darwin_geni_i2c_transfer(i2c, &msg, 1);
}

/* the engine as it was found, the SCL's counts too */
static inline void __attribute__((unused))
darwin_geni_i2c_release(struct darwin_geni_i2c *i2c)
{
	if (i2c->se.base != 0 && i2c->se.saved) {
		darwin_geni_se_wr(&i2c->se, GENI_I2C_SCL_COUNTERS, i2c->found_scl);
	}
	darwin_geni_se_restore(&i2c->se);
	i2c->timing = NULL;
}

#endif /* DARWIN_GENI_I2C_H */

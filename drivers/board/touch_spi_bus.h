/*
 * The way to a touch controller on SPI that the drivers of several share (board/fts.c, board/touch_spi.c): its pins, its
 * supplies (RPMh), the clocks of its serial engine (GCC), a transfer through that engine (GENI) or on pins driven by
 * hand, and all of it given back when bring-up fails, when the polling gives up and at the run's end.
 *
 * Which serial engine, clocks, pins and supplies is the board file's touch { }. The file that includes this one has
 * defined TOUCH_BUS_NAME, the name its lines in the log start with; it has one controller, whose state this keeps.
 * (board/goodix.c, written before this was shared, has its own.)
 */
#ifndef DARWIN_TOUCH_SPI_BUS_H
#define DARWIN_TOUCH_SPI_BUS_H

static vm_offset_t tlmm, gcc, se, rsc, cmd_db;

/*
 * The thread and the run's end (touch_quiesce()): the thread holds `busy' around each transaction with the
 * controller and starts none once `leaving' is set; `in_transfer' is set while the chip is selected, so that the run's
 * end knows a transfer was cut off in its middle.
 */
static bool leaving, busy, in_transfer;

#define DARWIN_MMIO_SYNC
#include "kernel.h"
#include "board.h"
#include "mmio.h"
#include "time.h"

/* On the way out every wait spins: interrupts are off and the other cores stopped (as in board/bt_uart.c). */
static void
touch_wait_us(uint32_t us)
{
	if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		spin_us(us);
	} else {
		sleep_us(us);
	}
}
#define sleep_us touch_wait_us             /* (for RPMh's and the serial engine's waits, included below) */

/*
 * What the driver says goes to the loader's log as it is said, and to the kernel's: the kernel's own
 * reaches the loader only when a run is over, and a touch screen that does not answer is looked for
 * while the phone runs.
 */
#include "log.h"
#define printf darwin_say

static char sleep_event;
static void
touch_sleep_ms(uint32_t ms)
{
    /* Yield the CPU while polling/resetting; do not busy-spin for whole milliseconds. */
    assert_wait_timeout((event_t)&sleep_event, THREAD_UNINT, ms, NSEC_PER_MSEC);
    thread_block(THREAD_CONTINUE_NULL);
}

/* ---- pins (TLMM) ------------------------------------------------------------------------------- */

#define TLMM_PHYS               (darwin_board()->pins.tlmm)     /* the SoC file's pins { } */
#define DARWIN_TLMM             tlmm
#include "tlmm.h"                    /* a pin's two registers, and the four things done with them */

/* Which pins, which serial engine and which of its clocks: the board file's touch { } (board/board.h). */
#define WIRED                   (&darwin_board()->touch)
#define PIN_DATA0               ((unsigned)WIRED->data_in)
#define PIN_DATA1               ((unsigned)WIRED->data_out)
#define PIN_CLK                 ((unsigned)WIRED->clock)
#define PIN_CS                  ((unsigned)WIRED->chip_select)
#define PIN_INT                 ((unsigned)WIRED->interrupt)    /* low = the chip has a report */
#define PIN_RESET               ((unsigned)WIRED->reset)        /* low = in reset; only where HAS_RESET */
#define HAS_RESET               (WIRED->reset >= 0)
#define PIN_FUNCTION_SPI        1       /* the serial engine's function on its pins */

/* ---- the I/O supply (RPMh) ----------------------------------------------------------------------- */

#define CMD_DB_PHYS             (darwin_board()->rpmh.cmd_db)           /* the SoC file's rpmh { } */
#define CMD_DB_SIZE             (darwin_board()->rpmh.cmd_db_size)
#define RSC_PHYS                (darwin_board()->rpmh.rsc)      /* the application processor's "DRV 2" */
#define RSC_SIZE                0x10000UL
#define TCS(reg)                (rsc + darwin_board()->rpmh.tcs_offset + (reg))           /* command slot set 0, an "active" one */
#include "rpmh.h"                    /* a slot set's registers, and one request through it */

#define VRM_VOLTAGE             0               /* a regulator's registers, from its address: millivolts */
#define VRM_ENABLE              4
#define VRM_MODE                8
#define VRM_MODE_LDO_HPM        7

#include "cmd_db.h"

/* The RPMh address of a resource by its name in the command database the boot loader left; 0 = none. */
static uint32_t
rpmh_address(const char *name)
{
	const struct cmd_db_header *db = (const struct cmd_db_header *)cmd_db;

	if (db == NULL) {
		printf(TOUCH_BUS_NAME ": the command database is not mapped\n");
		return 0;
	}
	if (!darwin_cmd_db_valid(db)) {
		printf(TOUCH_BUS_NAME ": no command database (magic %02x %02x %02x %02x)\n", db->magic[0], db->magic[1], db->magic[2],
		    db->magic[3]);
		return 0;
	}
	return darwin_cmd_db_address(db, CMD_DB_SIZE, name);
}

/* Send up to three register writes to RPMh and wait until they are done (board/rpmh.h); what went wrong is said. */
static bool
rpmh_write_locked(const uint32_t *address, const uint32_t *data, unsigned count)
{
	const char *problem = darwin_rpmh_send_rsc(rsc, darwin_board()->rpmh.tcs_offset, address, data, count);

	if (problem != NULL) {
		printf(TOUCH_BUS_NAME ": RPMh: %s\n", problem);
	}
	return problem == NULL;
}

/* (not on the way out: the other cores are stopped, one of them perhaps holding the lock -- as in board/bt_uart.c) */
static bool
rpmh_write(const uint32_t *address, const uint32_t *data, unsigned count)
{
	bool locking = !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST), ok;

	if (locking) {
		darwin_rpmh_lock();
	}
	ok = rpmh_write_locked(address, data, count);
	if (locking) {
		darwin_rpmh_unlock();
	}
	return ok;
}

/* each supply's RPMh address once it has been asked for, whether the request went through or not; 0: not asked */
static uint32_t io_supply_at, analog_supply_at;

/* The board's two regulators (darwin: L2C = I/O at 1.8 V, L7C = analog at 3.3 V). */
static bool
supply_on(const char *name, uint32_t millivolts, uint32_t *asked)
{
    if (name == NULL) {
        return true;                    /* (not this driver's to switch: always on, or the panel's) */
    }

    uint32_t base = rpmh_address(name);
    uint32_t address[3] = { base + VRM_VOLTAGE, base + VRM_ENABLE, base + VRM_MODE };
    uint32_t data[3] = { millivolts, 1, VRM_MODE_LDO_HPM };

    if (base == 0 || (base >> 16 & 0xf) != 4) {
        printf(TOUCH_BUS_NAME ": no RPMh regulator %s (address %#x)\n", name, base);
        return false;
    }
    printf(TOUCH_BUS_NAME ": regulator %s at %#x: %u mV\n", name, base, millivolts);
    *asked = base;
    return rpmh_write(address, data, 3);
}

/* this driver's vote for a supply withdrawn, if it voted (only the enable, as board/bt_uart.c does: another may want it on) */
static void
supply_off(const char *name, uint32_t *asked)
{
    uint32_t address = *asked + VRM_ENABLE, off = 0;

    if (*asked == 0) {
        return;
    }
    *asked = 0;
    printf(TOUCH_BUS_NAME ": regulator %s: vote withdrawn\n", name);
    (void)rpmh_write(&address, &off, 1);
}

/* ---- clocks (GCC) -------------------------------------------------------------------------------- */

#define GCC_PHYS                (darwin_board()->clocks.gcc)    /* the SoC file's clocks { } */
#define GCC_SIZE                0x100000UL     /* (as far as tools/boards.py lets touch { } reach) */
#define GCC_VOTE                (gcc + WIRED->vote_register)    /* the application processor's votes */
/* the clocks of the touch controller's serial engine (SE) and of its group (QUP): which bits and offsets is the board's */
#define VOTE_QUP_CORE_2X        (1u << WIRED->vote[0])
#define VOTE_QUP_CORE           (1u << WIRED->vote[1])
#define VOTE_QUP_M_AHB          (1u << WIRED->vote[2])
#define VOTE_QUP_S_AHB          (1u << WIRED->vote[3])
#define VOTE_SE                 (1u << WIRED->vote[4])
#define GCC_QUP_M_AHB_CBCR      (gcc + WIRED->m_ahb_clock)      /* bit 31: the clock is off */
#define GCC_QUP_S_AHB_CBCR      (gcc + WIRED->s_ahb_clock)
#define GCC_SE_CBCR             (gcc + WIRED->se_clock)
/* the engine's rate generator follows its clock, at the same distances for every engine */
#define GCC_SE_CMD              (gcc + WIRED->se_clock + 0x04)  /* bit 0: take the new configuration */
#define GCC_SE_CFG              (gcc + WIRED->se_clock + 0x08)  /* [4:0] 2*divider-1, [10:8] source, [13:12] mode */
#define GCC_SE_DFSR             (gcc + WIRED->se_clock + 0x18)  /* bit 0: the engine chooses among preset rates itself */
#define GCC_SE_PERF_CFG(l)      (gcc + WIRED->se_clock + 0x20 + 4 * (l))
#define GCC_SE_PERF_M(l)        (gcc + WIRED->se_clock + 0x60 + 4 * (l))
#define GCC_SE_PERF_N(l)        (gcc + WIRED->se_clock + 0xa0 + 4 * (l))
#define CLOCK_OFF               (1u << 31)
#define XO_HZ                   19200000

#include "qcom_cc.h"

static uint32_t se_source_hz, se_clock_select;
static struct darwin_cc gcc_cc = { .name = "gcc" };
static struct darwin_cc_journal gcc_journal;    /* the votes bring-up found off and set (the only ones powering off drops),
                                                 * and the engine's RCG it set */

/* clk-branch.c skips the halt bit for an AHB branch in hardware gated mode:
 * it may report OFF while idle, even after our GCC vote was accepted.
 */
static bool
touch_ahb_clock_ready(uint32_t status)
{
	return darwin_cc_cbcr_ready(status);
}

#define GENI_SPI_NAME           TOUCH_BUS_NAME
#include "geni_spi.h"               /* the engine's registers, SPI set up, a transfer, a recovery;
                                         * the engine's clock's rate */

static bool
clocks_on(uint32_t target_hz)
{
	static const struct darwin_cc_rcg xo = { .source = 0, .halves = 2 };     /* the crystal, undivided */
	const uint32_t wrapper_votes = VOTE_QUP_CORE_2X | VOTE_QUP_CORE | VOTE_QUP_M_AHB | VOTE_QUP_S_AHB;

	/* (the wrapper's votes may be another engine's of the same wrapper already: those are left when this driver is done) */
	gcc_cc.base = gcc;
	(void)darwin_cc_votes_on(&gcc_journal, &gcc_cc, WIRED->vote_register, wrapper_votes, "qup wrapper");
	if (rd(GCC_SE_DFSR) & 1) {
		/* Pick a source no lower than the requested SPI frequency. */
		for (uint32_t level = 0; level < 8; level++) {
			uint32_t hz = rcg_rate(rd(GCC_SE_PERF_CFG(level)), rd(GCC_SE_PERF_M(level)),
			    rd(GCC_SE_PERF_N(level)));

			if (hz >= target_hz && (se_source_hz == 0 || hz < se_source_hz)) {
				se_source_hz = hz;
				se_clock_select = level;
			}
		}
		if (se_source_hz == 0) {
			printf(TOUCH_BUS_NAME ": no usable preset clock rate\n");
			return false;
		}
	} else {
		/* the crystal, undivided: nothing else has to be running */
		if (!darwin_cc_rcg_set(&gcc_journal, &gcc_cc, WIRED->se_clock + 0x04, &xo, 8, "se")) {
			printf(TOUCH_BUS_NAME ": the serial engine's clock does not take its configuration (%#x)\n", rd(GCC_SE_CMD));
			return false;
		}
		se_source_hz = XO_HZ;
		se_clock_select = 0;
	}
	(void)darwin_cc_votes_on(&gcc_journal, &gcc_cc, WIRED->vote_register, VOTE_SE, "se");
	const uint32_t votes = wrapper_votes | VOTE_SE;
	if ((rd(GCC_VOTE) & votes) != votes) {
		printf(TOUCH_BUS_NAME ": GCC clock votes not accepted (%#x)\n", rd(GCC_VOTE));
		return false;
	}
	for (int i = 0; i < 1000; i++) {
		if (touch_ahb_clock_ready(rd(GCC_QUP_M_AHB_CBCR)) &&
		    touch_ahb_clock_ready(rd(GCC_QUP_S_AHB_CBCR)) && !(rd(GCC_SE_CBCR) & CLOCK_OFF)) {
			return true;
		}
		sleep_us(10);
	}
	printf(TOUCH_BUS_NAME ": clocks stay off: %#x %#x %#x\n", rd(GCC_QUP_M_AHB_CBCR), rd(GCC_QUP_S_AHB_CBCR),
	    rd(GCC_SE_CBCR));
	return false;
}

/* ---- SPI through the serial engine (GENI) ---------------------------------------------------------- */

#define SE_PHYS                 ((vm_offset_t)WIRED->serial_engine)
#define SE_SIZE                 0x4000UL

/*
 * GPIO mode-0 fallback when boot firmware leaves GENI restricted to GPI DMA. Which data pin is which is the board's
 * (bus-pins: data in, the chip's MISO, then data out): the chip's output is only read, never driven against.
 */
#define bitbang_in              PIN_DATA0
#define bitbang_out             PIN_DATA1
static void
touch_bitbang_init(void)
{
    gpio_output(PIN_CS, true, PULL_NONE, 2);
    gpio_output(PIN_CLK, false, PULL_NONE, 2);
    gpio_output(bitbang_out, false, PULL_NONE, 2);
    gpio_configure(bitbang_in, 0, PULL_NONE, 2, false);
}

static bool
touch_bitbang_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
    gpio_set(PIN_CS, false);
    for (uint32_t i = 0; i < length; i++) {
        uint8_t out = tx ? tx[i] : 0, in = 0;
        for (int bit = 7; bit >= 0; bit--) {
            gpio_set(bitbang_out, (out >> bit) & 1);
            sleep_us(1);
            gpio_set(PIN_CLK, true);
            sleep_us(1);
            in = (uint8_t)((in << 1) | gpio_get(bitbang_in));
            gpio_set(PIN_CLK, false);
        }
        if (rx) { rx[i] = in; }
    }
    gpio_set(PIN_CS, true);
    return true;
}

static bool (*spi_transfer)(const uint8_t *, uint8_t *, uint32_t) = geni_transfer;

/* The six pins as bring-up found them, before it changed any: what powering off configures them back to. */
#define PINS                    6
static unsigned pin_number[PINS];
static uint32_t pin_found_cfg[PINS], pin_found_io[PINS];
static bool pins_found;
/* a controller that is one chip with the panel's own is not left in reset, which would be the picture's end too */
static bool chip_drives_panel;
static bool analog_switched;                    /* the analog supply's pin (analog-enable) driven high */

static void
pins_record(void)
{
    const unsigned pins[PINS] = { PIN_DATA0, PIN_DATA1, PIN_CLK, PIN_CS, PIN_INT, PIN_RESET };

    for (unsigned i = 0; i < PINS - !HAS_RESET; i++) {
        pin_number[i] = pins[i];
        pin_found_cfg[i] = rd(GPIO_CFG(pins[i]));
        pin_found_io[i] = rd(GPIO_IO(pins[i]));
    }
    __atomic_store_n(&pins_found, true, __ATOMIC_SEQ_CST);
}

/*
 * The controller powered off, as far as this driver powered it (nothing where it did not): bounded, and without sleeping on
 * the way out. The reset pin keeps its level low under the configuration it is given back.
 */
static void
touch_power_off(void)
{
    uint32_t dropped = 0;

    for (unsigned i = 0; i < gcc_journal.count; i++) {
        dropped |= gcc_journal.entry[i].kind == CC_KIND_VOTE ? gcc_journal.entry[i].bit : 0;
    }

    if (!__atomic_load_n(&pins_found, __ATOMIC_SEQ_CST)) {
        return;                         /* (nothing was touched, or it has been done already) */
    }
    if (HAS_RESET && !chip_drives_panel) {
        gpio_output(PIN_RESET, false, PULL_UP, 8);
    }
    if (analog_switched) {
        gpio_output((unsigned)WIRED->analog_enable, false, PULL_NONE, 2);
        analog_switched = false;
    }
    supply_off(WIRED->analog_supply, &analog_supply_at);
    supply_off(WIRED->io_supply, &io_supply_at);
    (void)darwin_cc_undo(&gcc_journal);
    for (unsigned i = 0; i < PINS - !HAS_RESET; i++) {
        if (!HAS_RESET || pin_number[i] != PIN_RESET) {
            wr(GPIO_IO(pin_number[i]), pin_found_io[i] & 2);    /* (the level first, as gpio_output()) */
        }
        wr(GPIO_CFG(pin_number[i]), pin_found_cfg[i]);
    }
    __atomic_store_n(&pins_found, false, __ATOMIC_SEQ_CST);
    printf(TOUCH_BUS_NAME ": powered off: %sclock votes %#x dropped, pins as found\n",
        HAS_RESET && !chip_drives_panel ? "in reset, " : "", dropped);
}

/* The six pins written down, the controller in reset, and its supplies on in their order; false: one did not come up. */
static bool
touch_power_on(void)
{
    printf(TOUCH_BUS_NAME ": serial engine at %#x; reset gpio%d, IRQ gpio%u; supplies %s and %s\n", WIRED->serial_engine,
        WIRED->reset, PIN_INT, WIRED->io_supply != NULL ? WIRED->io_supply : "none",
        WIRED->analog_supply != NULL ? WIRED->analog_supply : "none");
    pins_record();
    if (HAS_RESET) { gpio_output(PIN_RESET, false, PULL_UP, 8); }
    gpio_configure(PIN_INT, 0, PULL_UP, 8, false);
    touch_sleep_ms(1);
    if (!supply_on(WIRED->io_supply, 1800, &io_supply_at)) { return false; }
    touch_sleep_ms(1);
    if (!supply_on(WIRED->analog_supply, 3300, &analog_supply_at)) { return false; }
    if (WIRED->analog_enable >= 0) {
        gpio_output((unsigned)WIRED->analog_enable, true, PULL_NONE, 2);
        analog_switched = true;
    }
    touch_sleep_ms(15);
    return true;
}

/* The serial engine set up as SPI at that rate and given the bus's pins; what is wrong with it, or NULL. */
static const char *
touch_engine_on(uint32_t hz)
{
    const char *problem = "SPI clocks unavailable";

    if (clocks_on(hz)) {
        printf(TOUCH_BUS_NAME ": GENI firmware %#x, interface %#x, parameters %#x\n",
            rd(GENI_FW_REVISION_RO), rd(GENI_IF_DISABLE_RO), rd(SE_HW_PARAM_0));
        problem = geni_spi_init(hz);
    }
    if (problem != NULL) {
        return problem;
    }
    gpio_configure(PIN_DATA0, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
    gpio_configure(PIN_DATA1, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
    gpio_configure(PIN_CLK, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
    gpio_configure(PIN_CS, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
    spi_transfer = geni_transfer;
    uint32_t divider = (rd(GENI_SER_M_CLK_CFG) >> 4) & 0xfff;
    printf(TOUCH_BUS_NAME ": source %u Hz, select %u, divider %u, actual SPI %u Hz\n",
        se_source_hz, se_clock_select, divider, divider ? se_source_hz / divider : 0);
    return NULL;
}

static bool looking_only;              /* touchscreen=-1 */

/* The level that only looks: what the firmware left -- the votes, the engine's clocks, the pins -- read from the clock
 * controller and the pin controller, which are always reachable; the serial engine, behind its clocks, is not read */
static void
touch_look(void)
{
    printf(TOUCH_BUS_NAME ": as found (touchscreen=-1: looking only): votes %#x, clocks %#x %#x %#x, rate cfg %#x dfs %#x; pins"
        " cs/clk/data0/data1 cfg %#x %#x %#x %#x, reset %#x/%u, int %#x/%u\n", rd(GCC_VOTE), rd(GCC_QUP_M_AHB_CBCR),
        rd(GCC_QUP_S_AHB_CBCR), rd(GCC_SE_CBCR), rd(GCC_SE_CFG), rd(GCC_SE_DFSR), rd(GPIO_CFG(PIN_CS)), rd(GPIO_CFG(PIN_CLK)),
        rd(GPIO_CFG(PIN_DATA0)), rd(GPIO_CFG(PIN_DATA1)), HAS_RESET ? rd(GPIO_CFG(PIN_RESET)) : 0,
        HAS_RESET ? rd(GPIO_IO(PIN_RESET)) : 0,
        rd(GPIO_CFG(PIN_INT)), rd(GPIO_IO(PIN_INT)));
    printf(TOUCH_BUS_NAME ": touchscreen=-1: nothing powered, configured or sent\n");
}

/* The registers mapped; the serial engine, RPMh and its command database only to be used, not to be looked at. */
static bool
touch_map(void)
{
    tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
    gcc = ml_io_map(GCC_PHYS, GCC_SIZE);
    if (!looking_only) {
        se = ml_io_map(SE_PHYS, SE_SIZE);
        rsc = ml_io_map(RSC_PHYS, RSC_SIZE);
        cmd_db = ml_io_map_wcomb(CMD_DB_PHYS, CMD_DB_SIZE);
    }
    return tlmm && gcc && (looking_only || (se && rsc && cmd_db));
}

/* The controller is the thread's from here until it calls touch_done(); false once the run's end has it. */
static bool
touch_begin(void)
{
    __atomic_store_n(&busy, true, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
        return false;
    }
    return true;
}

static void
touch_done(void)
{
    __atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
}

/*
 * At the run's end and on a panic's way out (osfmk/arm64/loader_return.c, through the driver): no more polling, a transfer cut off in its
 * middle ended, and the controller powered off. Spins, with interrupts off, a bounded time.
 */
static void
touch_quiesce(void)
{
    __atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
    for (unsigned i = 0; i < 100 && __atomic_load_n(&busy, __ATOMIC_SEQ_CST); i++) {
        spin_us(1000);                  /* (the thread finishing a transaction: 100 ms at most, a stopped core's never ends) */
    }
    if (!__atomic_load_n(&pins_found, __ATOMIC_SEQ_CST)) {
        return;
    }
    if (__atomic_load_n(&in_transfer, __ATOMIC_SEQ_CST)) {
        if (spi_transfer == geni_transfer) {
            printf(TOUCH_BUS_NAME ": at the run's end: a transfer cut off: the serial engine's command cancelled\n");
            geni_recover();
        } else {
            printf(TOUCH_BUS_NAME ": at the run's end: a transfer cut off: chip select raised\n");
            gpio_set(PIN_CS, true);
        }
    }
    touch_power_off();
}

#endif /* DARWIN_TOUCH_SPI_BUS_H */

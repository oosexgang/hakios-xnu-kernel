/*
 * A FocalTech FT3658U touch screen on SPI (Android's fts_ts, running chip ID 0x5652).
 * Written from: OKX sm8350-kernel-OKX 08bbb0c150ea, renoir-sm7350.dtsi,
 * shima-qupv3.dtsi, pinctrl-shima.c and gcc-shima.c. Protocol facts:
 * focaltech_3658u/focaltech_spi.c and focaltech_core.{c,h}.
 * The way to it (pins, supplies, clocks, SPI) is bsd/dev/board/input/touch_spi_bus.h.
 * Only with touchscreen=1 on a board that lists "touch-ft3658u"; which serial engine, clocks, pins
 * and supplies is the board file's touch { } (the numbers named in comments are the first phone's).
 * touchscreen=-1 only looks: the clocks' and pins' state as the firmware left them, in the log, and
 * nothing powered, configured or sent.
 * No firmware flashing or bootloader
 * commands; the chip must boot its installed application firmware (0x5652).
 * Polling replaces Linux IRQ delivery; Linux IRQ283 is not a GIC interrupt ID.
 * The panel's size is the board's touch { } coordinates, 1080 x 2400 (the first phone's) where it says none.
 *
 * When bring-up fails, when the polling gives up, and at the run's end (and on a panic's way out) the controller is
 * powered off as far as this driver powered it: held in reset, the votes for its analog and then its I/O supply
 * withdrawn, the clock votes this driver added (only those) dropped, and its pins configured as bring-up found them.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/drivers.h>
#include <sys/board/input.h>
#include <sys/systm.h>

#define TOUCH_BUS_NAME          "fts"
#include "touch_spi_bus.h"          /* the pins, the supplies, the engine's clocks, a transfer, all of it off again */

/* ---- FT3658U application protocol --------------------------------------------------------------- */
#include "fts_protocol.h"

static uint8_t fts_tx[FTS_SPI_BYTES], fts_rx[FTS_SPI_BYTES];
static uint32_t flip, spi_hz = 12000000, trace;
static uint32_t panel_x = FTS_MAX_X, panel_y = FTS_MAX_Y;      /* the largest coordinates: the board's, or the first phone's */
static struct { bool down; uint32_t x, y; } contact[FTS_CONTACTS];
static struct { uint32_t polls, reports, bad, transfers_failed, positions; } seen;

/* Four header bytes, three dummy bytes, data and a two-byte LE CRC.
 * CS must remain asserted for the whole packet and high for >=150 us between attempts.
 */
static bool
fts_read(uint8_t address, uint8_t *data, uint32_t length)
{
    if (length == 0 || length > FTS_MAX_DATA) {
        return false;
    }
    memset(fts_tx, 0, sizeof(fts_tx));
    fts_tx[0] = address;
    fts_tx[1] = 0xa0;
    fts_tx[2] = (uint8_t)(length >> 8);
    fts_tx[3] = (uint8_t)length;
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
            return false;               /* (the run's end has the bus) */
        }
        memset(fts_rx, 0, sizeof(fts_rx));
        __atomic_store_n(&in_transfer, true, __ATOMIC_SEQ_CST);
        bool transferred = spi_transfer(fts_tx, fts_rx, FTS_READ_PREFIX + length + 2);
        __atomic_store_n(&in_transfer, false, __ATOMIC_SEQ_CST);
        sleep_us(150);
        if (!transferred || (fts_rx[3] & 0xa0)) {
            continue;
        }
        const uint8_t *payload = fts_rx + FTS_READ_PREFIX;
        uint16_t crc = (uint16_t)(payload[length] | payload[length + 1] << 8);
        if (fts_crc(payload, length) != crc) {
            continue;
        }
        memcpy(data, payload, length);
        return true;
    }
    seen.transfers_failed++;
    return false;
}

static void
fts_report(const struct fts_frame *frame)
{
    for (uint32_t id = 0; id < FTS_CONTACTS; id++) {
        if (!(frame->active & (1u << id))) {
            if (contact[id].down) {
                darwin_touch_post(DARWIN_TOUCH_UP, id, contact[id].x, contact[id].y);
                contact[id].down = false;
            }
            continue;
        }
        uint32_t x = (uint32_t)frame->x[id] * 65535 / panel_x;
        uint32_t y = (uint32_t)frame->y[id] * 65535 / panel_y;
        if (flip & 1) { x = 65535 - x; }
        if (flip & 2) { y = 65535 - y; }
        if (!contact[id].down) {
            if (trace && seen.positions < 40) {
                printf("fts: finger %u DOWN at %u,%u\n", id, frame->x[id], frame->y[id]);
            }
            darwin_touch_post(DARWIN_TOUCH_DOWN, id, x, y);
        } else if (contact[id].x != x || contact[id].y != y) {
            darwin_touch_post(DARWIN_TOUCH_MOVE, id, x, y);
        }
        contact[id].down = true;
        contact[id].x = x;
        contact[id].y = y;
        seen.positions++;
    }
}

static void
fts_release(void)
{
    const struct fts_frame empty = { 0 };
    fts_report(&empty);
}

static void
fts_reset(void)
{
    gpio_set(PIN_RESET, false);
    touch_sleep_ms(1);
    gpio_set(PIN_RESET, true);
    touch_sleep_ms(200);
}

static bool
fts_probe(void)
{
    uint8_t high = 0, low = 0, revision = 0, mode = 0xff;
    for (unsigned attempt = 0; attempt < 10 && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST); attempt++) {
        if (fts_read(0xa3, &high, 1) && fts_read(0x9f, &low, 1) && high == 0x56 && low == 0x52) {
            if (!fts_read(0x00, &mode, 1)) {
                /* (one read that failed is not the chip's mode: asked again as the ID was) */
                touch_sleep_ms(100);
                continue;
            }
            if ((mode & 0x70) != 0) {
                printf("fts: chip %#x%02x is not in application work mode (%#x)\n", high, low, mode);
                return false;
            }
            if (fts_read(0xa6, &revision, 1)) {
                printf("fts: FT3658U ID 0x%02x%02x, firmware %#x, SPI mode 0, %u Hz requested\n",
                    high, low, revision, spi_hz);
            }
            return true;
        }
        touch_sleep_ms(100);
    }
    printf("fts: no application ID 0x5652 (last 0x%02x%02x); no firmware is flashed\n", high, low);
    return false;
}

static bool
fts_bring_up(void)
{
    if (!touch_power_on()) { return false; }
    const char *problem = touch_engine_on(spi_hz);
    if (problem == NULL) {
        fts_reset();
        if (fts_probe()) { return true; }
    } else {
        printf("fts: %s; trying GPIO SPI mode 0\n", problem);
    }
    spi_transfer = touch_bitbang_transfer;
    /* CS stays high while the pins change; use the minimum 2 mA drive. */
    touch_bitbang_init();
    fts_reset();
    if (fts_probe()) {
        printf("fts: GPIO SPI ready: MISO gpio%u, MOSI gpio%u, CLK gpio%u, CS gpio%u\n",
            bitbang_in, bitbang_out, PIN_CLK, PIN_CS);
        return true;
    }
    gpio_set(PIN_CS, true);
    return false;
}

/*
 * A finger is lifted once the controller has said nothing believable for FTS_LIFT_US, however many polls failed in that
 * time: counted in polls, a transfer that fails slowly held it down for seconds to minutes. The resets counted are
 * forgotten after FTS_TROUBLE_FORGOTTEN_US without a failed poll: an idle phone reads few reports, and a count kept
 * until enough of them arrived would end the polling over troubles of hours before.
 */
#define FTS_LIFT_US             250000
#define FTS_TROUBLE_FORGOTTEN_US (60 * 1000000ull)

/* consecutive bad polls, recoveries made, and when the controller last said something believable and last failed */
static struct { unsigned failures, resets; uint64_t last_good_us, last_failure_us; } trouble;

static void
fts_heard(uint64_t now)
{
    trouble.failures = 0;
    trouble.last_good_us = now;
    if (trouble.resets != 0 && now - trouble.last_failure_us >= FTS_TROUBLE_FORGOTTEN_US) {
        trouble.resets = 0;
    }
}

/* One look at the controller; false: it is given up. */
static bool
fts_poll(unsigned tick)
{
    uint8_t report[FTS_REPORT_BYTES];
    struct fts_frame frame;
    /* Falling-edge IRQ can be a brief pulse: read periodically even if GPIO is high. */
    bool pending = !gpio_get(PIN_INT), active = false;
    for (unsigned id = 0; id < FTS_CONTACTS; id++) { active |= contact[id].down; }
    if (!pending && !active && tick % 10 != 0) {
        return true;
    }
    seen.polls++;
    bool read_ok = fts_read(0x01, report, sizeof(report));
    uint64_t now = now_us();
    /* This chip returns a CRC-valid all-ff frame while idle. Android reads
     * only on IRQ; our periodic fallback must not reset an idle controller.
     * (With a finger down it is decoded below: no finger, its lift posted.) */
    if (read_ok && !pending && !active && fts_report_empty(report, sizeof(report))) {
        fts_heard(now);
        return true;
    }
    if (read_ok && fts_decode(report, sizeof(report), panel_x, panel_y, &frame)) {
        fts_heard(now);
        seen.reports++;
        fts_report(&frame);
    } else {
        seen.bad++;
        trouble.last_failure_us = now;
        if (seen.bad <= 4) {
            if (read_ok) {
                printf("fts: rejected report: %02x %02x %02x %02x %02x %02x %02x %02x\n",
                    report[0], report[1], report[2], report[3], report[4], report[5], report[6], report[7]);
            } else {
                printf("fts: report SPI/status/CRC failure\n");
            }
        }
        if (active && now - trouble.last_good_us >= FTS_LIFT_US) {
            printf("fts: nothing believable for %u ms with a finger down: lifted\n",
                (unsigned)((now - trouble.last_good_us) / 1000));
            fts_release();
        }
        if (++trouble.failures >= 125) {
            fts_release();
            printf("fts: %u consecutive invalid reports (%u SPI failures); previous recoveries %u/3\n",
                trouble.failures, seen.transfers_failed, trouble.resets);
            if (trouble.resets++ >= 3) { return false; }
            fts_reset();
            if (!fts_probe()) { return false; }
            trouble.failures = 0;
        }
    }
    if (tick % (60 * 125) == 0) {
        printf("fts: polls %u, reports %u, invalid %u, failed SPI reads %u, positions %u, IRQ %s\n",
            seen.polls, seen.reports, seen.bad, seen.transfers_failed, seen.positions,
            gpio_get(PIN_INT) ? "high" : "low");
    }
    return true;
}

static void
fts_thread(__unused void *parameter, __unused wait_result_t result)
{
    bool mapped = touch_map();
    if (looking_only) {
        if (mapped) { touch_look(); }
        thread_terminate(current_thread());
        return;
    }
    if (!touch_begin()) {
        thread_terminate(current_thread());
        return;
    }
    if (!mapped || !fts_bring_up()) {
        printf("fts: touchscreen unavailable\n");
        touch_power_off();
        touch_done();
        darwin_touch_absent(DARWIN_HAS_TOUCH_FT3658U);  /* (another maker's controller on the same wires, perhaps) */
        thread_terminate(current_thread());
        return;
    }
    touch_done();
    printf("fts: touchscreen ready, %ux%u, ten contacts; polling at 125 Hz\n", panel_x, panel_y);
    trouble.last_good_us = now_us();
    for (unsigned tick = 1; touch_begin(); tick++) {
        if (!fts_poll(tick)) {
            fts_release();
            printf("fts: stopped after repeated controller errors\n");
            touch_power_off();
            touch_done();
            break;
        }
        touch_done();
        touch_sleep_ms(8);
    }
    /* (or the run's end has the controller: darwin_fts_quiesce() powers it off) */
    thread_terminate(current_thread());
}

void
darwin_fts_init(void)
{
    int32_t enabled = 0;
    thread_t thread;
    /* boot-arg touchscreen=1: the controller started, its touches posted to /dev/darwin-touch; -1: only looked at */
    if (!PE_parse_boot_argn("touchscreen", &enabled, sizeof(enabled)) || !enabled) { return; }
    looking_only = enabled == -1;
    /* (called only on a board that lists "touch-ft3658u": bsd/dev/board/core/drivers.c) */
    if (darwin_board()->pins.tlmm == 0 || darwin_board()->clocks.gcc == 0 || darwin_board()->rpmh.cmd_db == 0) {
        printf("fts: disabled: the SoC file does not say where the pins, the clock controller and RPMh are (pins { }, clocks { }, rpmh { })\n");
        return;
    }
    if (WIRED->serial_engine == 0 || WIRED->data_in < 0 || WIRED->data_out < 0 || WIRED->clock < 0 ||
        WIRED->chip_select < 0 || WIRED->interrupt < 0) {
        printf("fts: disabled: the board file does not say how the controller is wired (touch { })\n");
        return;
    }
    /* (a report carries 12 bits of a coordinate: a panel larger than that is one the board file has wrong) */
    panel_x = WIRED->max_x != 0 ? WIRED->max_x : FTS_MAX_X;
    panel_y = WIRED->max_y != 0 ? WIRED->max_y : FTS_MAX_Y;
    if (panel_x > FTS_COORDINATE_MAX || panel_y > FTS_COORDINATE_MAX) {
        printf("fts: disabled: touch { } coordinates %u x %u are more than a report can say (%u)\n", panel_x, panel_y,
            FTS_COORDINATE_MAX);
        return;
    }
    /*
     * touch_flip=N: bit 0 mirrors the touches left to right, bit 1 top to bottom.
     * fts_trace=1: the first 40 touches' positions as the controller gives them, in the log.
     * fts_spi_hz=N: the SPI clock, 1 to 12 MHz (default 12 MHz).
     */
    PE_parse_boot_argn("touch_flip", &flip, sizeof(flip));
    PE_parse_boot_argn("fts_trace", &trace, sizeof(trace));
    PE_parse_boot_argn("fts_spi_hz", &spi_hz, sizeof(spi_hz));
    if (spi_hz < 1000000 || spi_hz > 12000000) {
        printf("fts: invalid fts_spi_hz=%u (allowed 1..12 MHz)\n", spi_hz);
        return;
    }
    if (kernel_thread_start(fts_thread, NULL, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        printf("fts: cannot start touchscreen thread\n");
    }
}

/* At the run's end and on a panic's way out (osfmk/arm64/loader_return.c): the controller powered off (this file's head). */
void
darwin_fts_quiesce(void)
{
    touch_quiesce();
}

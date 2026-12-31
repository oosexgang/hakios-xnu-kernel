/*
 * What the display controller is doing, as it is read (bsd/dev/board/video/display_scan.c), against a model of its clocks, the panel's interface and
 * its two counters: nothing is read from a block without a clock, two clocks are turned on and nothing else is written, and a clock somebody
 * takes away later ends the reading for good.
 *
 *   display_scan_test SCENARIO
 */
#include "fakekernel.h"
#include <stdlib.h>

extern char log_text[];

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* where the test's phone's SoC file has them (tests/devices/phone-cmd) */
#define GCC_BUS         (0x00100000ul + 0x27004)
#define DISPLAY_CC      0x0af00000ul
#define POWER           (DISPLAY_CC + 0x3000)
#define REGISTERS       (DISPLAY_CC + 0x2080)
#define INTF            0x0ae6b800ul
#define DISPLAY         0x0ae00000ul

#define OFF             (1u << 31)
static uint32_t gcc_bus = OFF, power = 1u << 31, registers = OFF;
static bool registers_stay_off, bus_stays_off, restless;
static uint32_t timing_engine = 1, frames = 100, line_now = 7, pipe_clock = 0;
static unsigned frame_reads, writes, dead_reads, asked;

/* (a read of a block whose clock is off would stop the phone: counted) */
static uint32_t
answer(vm_offset_t address)
{
	if (address == GCC_BUS) {
		return gcc_bus;
	}
	if (address >= DISPLAY_CC && address < DISPLAY_CC + 0x4000) {
		dead_reads += !(gcc_bus & 1);
		return address == POWER ? power : address == REGISTERS ? registers : 0;
	}
	if (address >= DISPLAY && address < DISPLAY + 0x100000) {
		dead_reads += (registers & OFF) != 0 || !(power & 1u << 31);
		switch (address) {
		case INTF + 0x000: return timing_engine;
		case INTF + 0x008: return 476u << 16 | 8;
		case INTF + 0x00c: return 476 * 2432;
		case INTF + 0x01c: return 476 * 12;
		case INTF + 0x024: return 476 * 2412 - 1;
		case INTF + 0x0ac: frame_reads++; return restless && frame_reads < 100000 ? ++frames : frames;
		case INTF + 0x0b0: return line_now;
		}
		if (address >= DISPLAY + 0x5000 && address < DISPLAY + 0x6000) {        /* vig0: behind bit 0 of the top's 0x2ac */
			dead_reads += !(pipe_clock & 1);
		}
		return address == DISPLAY + 0x1000 + 0x2ac ? pipe_clock : 0;
	}
	asked++;
	return 0;
}

uint32_t darwin_test_rd(vm_offset_t address) { return answer(address); }

void
darwin_test_wr(vm_offset_t address, uint32_t value)
{
	writes++;
	if (address == GCC_BUS) {
		gcc_bus = bus_stays_off ? OFF : value | OFF;              /* (as seen: on, and "off" while nobody talks to the block) */
	} else if (address == REGISTERS) {
		registers = registers_stay_off ? value | OFF : value & ~OFF;
	} else if (address == DISPLAY + 0x1000 + 0x2ac) {
		pipe_clock = value;
	}
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
void darwin_mmio_watch(const char *name __unused, uint32_t physical __unused) {}

#pragma GCC diagnostic ignored "-Wformat"
#define DARWIN_MMIO_TEST 1
#include "board/board.c"
#undef say
#undef printf
#define get display_get
#include "board/display_scan.c"
#undef get
#undef printf

/* the two clocks turned on, and only they; then the counters, for as long as the registers have their clock */
static void
starts(void)
{
	uint32_t frame = 0, line = 0;

	CHECK(!darwin_display_scan(&frame, &line), "not before it has been started");
	CHECK(darwin_display_scan_start() && writes == 2 && dead_reads == 0, "%u writes, %u reads without a clock", writes, dead_reads);
	CHECK(darwin_display_scan_video(), "a panel whose interface has a timing of its own");
	CHECK(darwin_display_scan(&frame, &line) && frame == 100 && line == 7, "frame %u line %u", frame, line);
	CHECK(darwin_display_scan_start() && writes == 2, "started once");
	registers |= OFF;
	CHECK(!darwin_display_scan(&frame, &line) && dead_reads == 0, "the clock is gone: not read");
	registers &= ~OFF;
	CHECK(!darwin_display_scan(&frame, &line), "and not again, though it is back");
}

/* a clock that does not come, or no power: no */
static void
does_not_start(void)
{
	bus_stays_off = true;
	CHECK(!darwin_display_scan_start() && dead_reads == 0, "the clock controller without its bus clock: %u", dead_reads);
	bus_stays_off = false;
	power = 0;
	CHECK(!darwin_display_scan_start() && dead_reads == 0, "the display without power");
	power = 1u << 31;
	registers_stay_off = true;
	CHECK(!darwin_display_scan_start() && dead_reads == 0, "its registers without a clock");
	registers_stay_off = false;
	timing_engine = 0;
	CHECK(darwin_display_scan_start() && !darwin_display_scan_video(), "a panel that is sent a frame when it asks");
}

/* a board that does not say where its display controller is: no register, and the look says so */
static void
nowhere(void)
{
	board = "qemu-virt";
	CHECK(!darwin_display_scan_start(), "no");
	boot_args = "display_probe=1";
	darwin_display_scan_init();
	CHECK(strstr(log_text, "nothing read") != NULL && writes + asked + dead_reads == 0, "%s", log_text);
}

/* display_probe=1: to its end, every block read with its clock on, and the pipe's clock put back as it was */
static void
probes(void)
{
	boot_args = "display_probe=1 display_clocks=1";
	darwin_display_scan_init();
	CHECK(dead_reads == 0, "%u reads of blocks without a clock", dead_reads);
	CHECK(strstr(log_text, "2432 lines a frame, of which 2400 shown, 476 clocks a line") != NULL, "%s", log_text);
	CHECK(strstr(log_text, "lm0 stage_bg_alpha") != NULL, "to the end");
	CHECK(pipe_clock == 0, "the pipe's clock as it was: %#x", pipe_clock);
	CHECK(!quiet && bringup.fine == 0, "and the next one speaks as loud as before");
}

/* on an interface whose frame counter never holds still between two reads: it gives up, and does not hang */
static void
restless_counter(void)
{
	restless = true;
	boot_args = "display_probe=1";
	darwin_display_scan_init();
	CHECK(frame_reads < 1000, "the frame counter was read %u times", frame_reads);
	CHECK(strstr(log_text, "the interface's counters") != NULL, "and the probe got to its end: %s", log_text);
}

/* not asked for: not a register, not a word */
static void
not_asked(void)
{
	boot_args = "display_probe=0";
	darwin_display_scan_init();
	CHECK(writes == 0 && asked == 0 && dead_reads == 0 && log_text[0] == 0, "%u writes: %s", writes, log_text);
	boot_args = "display_clocks=1";
	darwin_display_scan_init();
	CHECK(writes == 0 && dead_reads == 0 && strstr(log_text, "that controller is not read") != NULL, "%u writes: %s", writes, log_text);
}

int
main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*run)(void);
	} scenarios[] = { { "starts", starts }, { "does-not-start", does_not_start }, { "nowhere", nowhere }, { "probes", probes },
			  { "restless-counter", restless_counter }, { "not-asked", not_asked } };

	board = "phone-cmd";
	boot_args = "";
	fake_delay_divisor = 100;
	bringup.pause_ms = 0;
	for (unsigned i = 0; argc == 2 && i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			return failures != 0;
		}
	}
	for (unsigned i = 0; argc == 1 && i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		puts(scenarios[i].name);
	}
	return argc != 1;
}

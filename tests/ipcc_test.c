/*
 * The doorbells' interrupt (bsd/dev/board/soc/ipcc.c): whoever rang is told to the driver that listens for that processor, and to no other; the
 * line is heard until nobody has rung, taken with the first listener and given back with the last. The register that names one ring at a time
 * is this test's.
 *
 *   ipcc_test SCENARIO
 */
#include "fakekernel.h"
#include <stdlib.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define IPCC_AT         0x00408000u
#define LINE            (229u + 32u)

static uint32_t marks[64];
static unsigned marked, cleared_wrong;

uint32_t
darwin_test_rd(vm_offset_t address)
{
	return address == IPCC_AT + 0x10 && marked != 0 ? marks[0] : 0xffffffffu;
}

void
darwin_test_wr(vm_offset_t address, uint32_t value)
{
	if (address != IPCC_AT + 0x1c || marked == 0 || marks[0] != value) {
		cleared_wrong++;
		return;
	}
	memmove(&marks[0], &marks[1], --marked * sizeof(marks[0]));
}

static bool no_window;
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return no_window ? 0 : phys; }

#define DARWIN_MMIO_TEST 1
#include "board/ipcc.c"

static struct darwin_board the_board = { .ipc = { .ipcc = IPCC_AT, .ipcc_interrupt = 229 } };
const struct darwin_board *darwin_board(void) { return &the_board; }

static void
ring(uint32_t client, uint32_t signal)
{
	marks[marked++] = client << 16 | signal;
}

static unsigned heard[2][4];
static void audio(uint32_t signal) { heard[0][signal & 3]++; }
static void modem(uint32_t signal) { heard[1][signal & 3]++; }

/* each driver hears its own processor's, and a stranger's is cleared: the line would never come down again */
static void
to_whom_it_belongs(void)
{
	CHECK(darwin_ipcc_listen(IPCC_LPASS, audio) == 0 && darwin_ipcc_listen(IPCC_MPSS, modem) == 0, "both listen");
	CHECK(darwin_ipcc_listen(IPCC_LPASS, modem) == EBUSY, "a processor has one listener");
	ring(IPCC_LPASS, IPCC_GLINK);
	ring(IPCC_WPSS, IPCC_GLINK);
	ring(IPCC_MPSS, IPCC_SMP2P);
	ring(IPCC_LPASS, IPCC_SMP2P);
	CHECK(fake_spi_raise(LINE) && marked == 0 && cleared_wrong == 0, "%u marks left, %u cleared that were not named", marked, cleared_wrong);
	CHECK(heard[0][0] == 1 && heard[0][2] == 1 && heard[1][2] == 1 && heard[1][0] == 0, "%u %u, %u %u", heard[0][0], heard[0][2],
	    heard[1][2], heard[1][0]);
	CHECK(strangers == 1, "%u strangers", strangers);
	/* one of them goes: the other still hears, and the line goes with the last */
	darwin_ipcc_unlisten(IPCC_LPASS);
	ring(IPCC_LPASS, IPCC_GLINK);
	ring(IPCC_MPSS, IPCC_GLINK);
	CHECK(fake_spi_raise(LINE) && heard[0][0] == 1 && heard[1][0] == 1, "%u, %u", heard[0][0], heard[1][0]);
	darwin_ipcc_unlisten(IPCC_MPSS);
	CHECK(!fake_spi_raise(LINE), "the line is given back");
	CHECK(darwin_ipcc_listen(IPCC_LPASS, audio) == 0 && fake_spi_raise(LINE), "and taken again for the next");
}

/* a processor that rings without an end does not hold the processor: the rest waits for the next interrupt */
static void
no_end_of_it(void)
{
	CHECK(darwin_ipcc_listen(IPCC_LPASS, audio) == 0, "listens");
	for (unsigned i = 0; i < 40; i++) {
		ring(IPCC_LPASS, IPCC_GLINK);
	}
	CHECK(fake_spi_raise(LINE) && heard[0][0] == RINGS_AT_ONCE && marked == 40 - RINGS_AT_ONCE, "%u heard", heard[0][0]);
	CHECK(fake_spi_raise(LINE) && heard[0][0] == 40 && marked == 0, "%u heard", heard[0][0]);
}

/* not asked for, not described, refused, no room: an error each, and nothing taken that is not given back */
static void
not_to_be_had(void)
{
	boot_args = "";
	CHECK(darwin_ipcc_listen(IPCC_LPASS, audio) == ENXIO, "without ipcc_irq=1");
	boot_args = "ipcc_irq=1";
	the_board.ipc.ipcc_interrupt = 0;
	CHECK(darwin_ipcc_listen(IPCC_LPASS, audio) == ENXIO, "a SoC file that does not say it");
	the_board.ipc.ipcc_interrupt = 229;
	no_window = true;
	CHECK(darwin_ipcc_listen(IPCC_LPASS, audio) == EIO, "no way to its registers");
	no_window = false;
	fake_spi_refuse = true;
	CHECK(darwin_ipcc_listen(IPCC_LPASS, audio) == EIO, "a line somebody else has");
	fake_spi_refuse = false;
	CHECK(!fake_spi_raise(LINE), "nothing is attached");
	for (unsigned c = 0; c < CLIENTS; c++) {
		CHECK(darwin_ipcc_listen(100 + c, audio) == 0, "listener %u", c);
	}
	CHECK(darwin_ipcc_listen(IPCC_LPASS, audio) == ENOSPC, "one too many");
	darwin_ipcc_unlisten(104);
	CHECK(darwin_ipcc_listen(IPCC_LPASS, audio) == 0, "the place of one that went");
	darwin_ipcc_unlisten(77);
	CHECK(fake_spi_raise(LINE), "one that never listened takes nobody's line away");
}

int
main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*run)(void);
	} scenarios[] = { { "to-whom-it-belongs", to_whom_it_belongs }, { "no-end-of-it", no_end_of_it }, { "not-to-be-had", not_to_be_had } };

	boot_args = "ipcc_irq=1";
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

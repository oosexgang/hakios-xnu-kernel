/*
 * A part brought up one step at a time (bsd/dev/board/core/bringup.h): what is said before and after each access, which steps wait and for
 * how long, where a run ends that meets a step that fails, and that nothing waits once the steps are over.
 *
 *   bringup_test SCENARIO
 */
#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static char told[4096];
static void __attribute__((format(printf, 1, 2)))
tell(const char *format, ...)
{
	va_list list;
	size_t at = strlen(told);

	va_start(list, format);
	vsnprintf(told + at, sizeof(told) - at, format, list);
	va_end(list);
}

/* eight registers, what was done to them last, and how far the log was then */
#define AT              0x1f40000u
static uint32_t registers[8];
static unsigned maps, waits, watched, watching;
static uint64_t waited_ms;
static size_t told_at_access;
static bool silent, leaving;

vm_offset_t
ml_io_map(vm_offset_t phys, vm_size_t size)
{
	maps++;
	CHECK(phys == AT && size == sizeof(registers), "%#lx, %lu bytes", (unsigned long)phys, (unsigned long)size);
	return phys;
}

uint32_t
darwin_test_rd(vm_offset_t address)
{
	CHECK(watching == 1, "an access nobody watches");
	told_at_access = strlen(told);
	return registers[(address - AT) / 4];
}

void
darwin_test_wr(vm_offset_t address, uint32_t value)
{
	CHECK(watching == 1, "an access nobody watches");
	told_at_access = strlen(told);
	registers[(address - AT) / 4] = value;
}

/* (a wait is counted, not waited for) */
#define delay_for_interval(interval, scale)     (waits++, waited_ms += (uint64_t)(interval) * (scale) / 1000000)
#define printf          tell
#define KERNEL          1
#define DARWIN_MMIO_TEST 1
#define DARWIN_MMIO_EXACT
#include "board/mmio.h"
#define BRINGUP_OF      "part"
#define BRINGUP_LEAVING leaving
#define BRINGUP_SILENT  silent
#define BRINGUP_WATCH(what, physical)   (watching++, watched++)
#define BRINGUP_WATCHED()               (watching--)
#define get             block_get        /* (the host's kernel has a get() of its own) */
#include "board/bringup.h"
#undef printf

static struct block block = { "clocks", AT, sizeof(registers), 0 };
static unsigned ran;

static bool
step_look(void)
{
	ran |= 1u << bringup.step;
	announce("look");
	return get(&block, "status", 4) == 7;
}

static bool
step_write(void)
{
	ran |= 1u << bringup.step;
	announce("write");
	put(&block, "enable", 8, 0x10);
	return registers[2] == 0x10;
}

static bool
step_fails(void)
{
	ran |= 1u << bringup.step;
	return false;
}

static bool (*const the_steps[])(void) = { step_look, step_write, step_fails, step_look };

/* the second step is new: it waits after its announcement, the first does not; and when the run is over, nothing does */
static void
a_new_step(void)
{
	uint32_t failed = 9, done;

	registers[1] = 7;
	bringup.new_from = 2;
	done = bringup_run(the_steps, 2, 0, &failed);
	CHECK(done == 2 && failed == 0 && ran == (1u << 1 | 1u << 2) && bringup.step == 2, "both done: %u, %u", done, failed);
	CHECK(waits == 1 && waited_ms == 2200, "one wait of 2200 ms: %u, %llu", waits, (unsigned long long)waited_ms);
	CHECK(maps == 1 && watched == 2 && watching == 0, "mapped once, both accesses watched: %u, %u", maps, watched);
	CHECK(strcmp(told, "part: step 1: look\npart: 1: clocks status (0x1f40004) = 0x7\npart: step 1: done\n"
	    "part: step 2: write\npart: 2: about to write clocks enable at 0x1f40008: 0x10\npart: step 2: done\n") == 0, "said: %s", told);
	CHECK(strcmp(bringup.last_write, "step 2 wrote 0x10 to clocks enable at 0x1f40008") == 0, "the last write: %s", bringup.last_write);
	waits = 0;
	announce("after");
	CHECK(waits == 0, "nothing waits after the last step");
}

/* before every access: said, and waited for, before the register is touched */
static void
every_access(void)
{
	bringup.fine = 1;
	bringup.new_from = 0;
	bringup.step = 5;
	(void)get(&block, "status", 4);
	CHECK(waits == 1 && strncmp(told, "part: 5: about to read clocks status at 0x1f40004\n", told_at_access) == 0 && told_at_access > 0,
	    "said before it is read: %s", told);
	put(&block, "enable", 8, 1);
	CHECK(waits == 2, "a write waits as well: %u", waits);
	/* repeated accesses, and the way out */
	told[0] = 0;
	silent = true;
	(void)get(&block, "status", 4);
	put(&block, "enable", 8, 3);
	CHECK(told[0] == 0 && waits == 2 && registers[2] == 3, "silent: %s", told);
	CHECK(strcmp(bringup.last_write, "step 5 wrote 0x1 to clocks enable at 0x1f40008") == 0, "and not the last write: %s", bringup.last_write);
	silent = false;
	leaving = true;
	announce("leave");
	CHECK(waits == 2, "nothing waits on the way out");
}

/* a step that fails ends it; one that is left out is not run */
static void
one_fails(void)
{
	uint32_t failed = 9, done;

	registers[1] = 7;
	bringup.pause_ms = 0;
	done = bringup_run(the_steps, 4, 1u << 2, &failed);
	CHECK(done == 1 && failed == 3 && ran == (1u << 1 | 1u << 3), "the third fails: %u done, %u failed, %#x run", done, failed, ran);
	CHECK(strstr(told, "part: step 3: FAILED; the steps after it are not attempted\n") != NULL, "said: %s", told);
	registers[1] = 0;
	CHECK(bringup_run(the_steps, 4, 0, &failed) == 0 && failed == 1 && bringup.step == 0, "the first fails: none done");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "a_new_step", a_new_step }, { "every_access", every_access }, { "one_fails", one_fails },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-18s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}

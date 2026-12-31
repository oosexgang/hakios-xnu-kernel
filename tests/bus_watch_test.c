/*
 * An access to a register that does not come back (bsd/dev/board/core/bus_watch.c): said once, from another thread, with its name; one that does
 * come back is never mentioned.
 *
 *   bus_watch_test SCENARIO
 */
#include "fakekernel.h"
#include <stdlib.h>
#include <unistd.h>

extern char log_text[];

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#include "board/bus_watch.c"

static unsigned
times(const char *what)
{
	unsigned n = 0;

	for (const char *at = log_text; (at = strstr(at, what)) != NULL; at++) {
		n++;
	}
	return n;
}

static void
hangs(void)
{
	darwin_mmio_watch("the pipe's clock", 0xae27000);
	usleep((WATCH_MS * 3) * 1000);
	CHECK(times("THE BUS HUNG: the access to the pipe's clock at 0xae27000") == 1, "once, whatever the time: %s", log_text);
	/* (in a test it comes back after all) the next that hangs is another */
	darwin_mmio_watch(NULL, 0);
	darwin_mmio_watch("another", 0xae29000);
	usleep((WATCH_MS * 2) * 1000);
	CHECK(times("THE BUS HUNG") == 2 && times("to another at 0xae29000") == 1, "%s", log_text);
}

static void
comes_back(void)
{
	for (unsigned i = 0; i < 30; i++) {
		darwin_mmio_watch("a register", 0x1000 + 4 * i);
		usleep(20000);
		darwin_mmio_watch(NULL, 0);
	}
	CHECK(log_text[0] == 0, "nothing to say: %s", log_text);
}

int
main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*run)(void);
	} scenarios[] = { { "hangs", hangs }, { "comes-back", comes_back } };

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

/*
 * The log the kernel keeps for its loader (arch/arm64/kernel/loader_log.c), compiled as it is: what is left of a long
 * session, in which order it is handed over, which lines are kept whatever is lost, and a lock whose holder is gone.
 *
 *   loader_log_test SCENARIO        one scenario a process: the log is one, in statics
 */
#include "fakekernel.h"

/* the fake kernel has a log of its own for the drivers' tests: here it is the kernel's that is tried */
#define loader_log_putc         tried_putc
#define loader_log_line         tried_line
#define DAIFSC_IRQF             2
#define DAIFSC_FIQF             1
#undef __builtin_arm_rsr64
#undef __builtin_arm_wsr64
#undef __builtin_arm_wsr
static uint64_t mpidr = 0x80000000;                     /* (bit 31 is always set in it; core 0) */
static unsigned masked;
#define __builtin_arm_rsr64(name)               (strcmp((name), "MPIDR_EL1") == 0 ? mpidr : 0)
#define __builtin_arm_wsr64(name, value)        ((void)(value), masked--)
#define __builtin_arm_wsr(name, value)          ((void)(value), masked++)
#include "../arch/arm64/kernel/loader_log.c"

struct msgbuf *msgbufp;

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static bool
log_has(const char *text)
{
	return memmem(loader_log, loader_log_len, text, strlen(text)) != NULL;
}

static void
numbered(unsigned from, unsigned to)
{
	char line[64];

	for (unsigned i = from; i < to; i++) {
		snprintf(line, sizeof(line), "line %08u of the session\n", i);
		tried_line(line);
	}
}

/* what fits is handed over as it was written, without the carriage returns of a console */
static void
short_run(void)
{
	tried_line("one\r\ntwo\n");
	tried_putc('3');
	tried_putc('\r');
	tried_putc('\n');
	loader_log_linearize();
	CHECK(loader_log_len == strlen("one\ntwo\n3\n") && memcmp(loader_log, "one\ntwo\n3\n", loader_log_len) == 0, "%u bytes", loader_log_len);
	CHECK(masked == 0, "interrupts are masked as often as they are let in");
}

/* of more than fits: the start, a note, and the latest, up to the last character, the oldest of it first */
static void
long_run(void)
{
	const unsigned lines = 200000, each = (unsigned)strlen("line 00000000 of the session\n");
	const char *note, *after;
	unsigned before = 0;

	numbered(0, lines);
	CHECK(loader_log_wrapped, "5.8 MB go round a ring of one");
	loader_log_linearize();
	CHECK(loader_log_len == LOADER_LOG_HEAD + LOADER_LOG_RING, "%u", loader_log_len);
	for (unsigned i = 0; i < LOADER_LOG_HEAD / each; i++) {
		before += (unsigned)strtoul(loader_log + i * each + 5, NULL, 10) == i;
	}
	CHECK(before == LOADER_LOG_HEAD / each, "%u lines of the start", before);
	note = memmem(loader_log, loader_log_len, "was dropped ...]\n\n", 18);
	CHECK(note != NULL, "no note of what is missing");
	after = note != NULL ? memmem(note, 200, "\nline ", 6) : NULL;
	CHECK(after != NULL, "no line after it");
	for (unsigned i = after != NULL ? (unsigned)strtoul(after + 6, NULL, 10) : 0; after != NULL && i < lines; i++, after += each) {
		if (strtoul(after + 6, NULL, 10) != i) {
			CHECK(false, "line %u is not where it belongs", i);
			break;
		}
	}
	CHECK(memcmp(loader_log + loader_log_len - each, "line 00199999 of the session\n", each) == 0, "the last line is the last");

	/* what comes now is appended, until there is no room at all */
	loader_log_puts("--- the end ---\n");
	CHECK(memcmp(loader_log + loader_log_len - 16, "--- the end ---\n", 16) == 0, "appended");
	numbered(0, 100000);
	CHECK(loader_log_len == LOADER_LOG_SIZE, "%u: full, and not a byte more", loader_log_len);
}

/* the lines worth keeping come after the log, though the ring lost them; the others do not */
static void
kept(void)
{
	static const char *const keep[] = { "dtouch: the chip answers\n", "darwin: crash backboardd[42] signal 11\n",
		"launchd: service SpringBoard exited with 9\n", "backboardd: *** Assertion failure\n",
		"SpringBoard[55]: ended by a watchdog\n", "dyld[60]: <...> /darwin/lib/libMetal.dylib\n", "the osterboard is there\n" };
	static const char *const leave[] = { "launchd: service apsd exited with 9\n", "SpringBoard[55]: all is well\n", "dtouch without a colon\n",
		"dyld[99]: <...> /usr/lib/libobjc.A.dylib\n" };
	char all[8192];

	boot_args = "keep_words=nothing,osterb";
	for (unsigned i = 0; i < sizeof(keep) / sizeof(keep[0]); i++) {
		tried_line(keep[i]);
	}
	for (unsigned i = 0; i < 6; i++) {
		tried_line("dyld[7]: <...> /usr/lib/one of the first six\n");
	}
	for (unsigned i = 0; i < sizeof(leave) / sizeof(leave[0]); i++) {
		tried_line(leave[i]);
	}
	loader_log_linearize();
	loader_log_len = 0;                     /* (all of it lost) */
	loader_log_append_kept();
	for (unsigned i = 0; i < sizeof(keep) / sizeof(keep[0]); i++) {
		CHECK(log_has(keep[i]), "lost: %s", keep[i]);
	}
	for (unsigned i = 0; i < sizeof(leave) / sizeof(leave[0]); i++) {
		CHECK(!log_has(leave[i]), "kept: %s", leave[i]);
	}
	snprintf(all, sizeof(all), "%.*s", (int)loader_log_len, loader_log);
	CHECK(strncmp(all, "\n--- kept lines", 15) == 0, "%s", all);
}

/* the kept lines into the running log, for a host that reads it live: they are not kept a second time for that */
static void
replayed(void)
{
	const uint32_t was = loader_keep_len;

	tried_line("dtouch: one\n");
	CHECK(loader_keep_len == was + 12, "%u", loader_keep_len);
	loader_log_replay_kept();
	CHECK(loader_keep_len == was + 12, "%u: kept again", loader_keep_len);
	CHECK(log_has("again ---\ndtouch: one\n--- end of kept lines ---\n"), "%.*s", (int)loader_log_len, loader_log);
	tried_line("dtouch: two\n");
	CHECK(loader_keep_len == was + 24, "%u: and it goes on", loader_keep_len);
}

/* nothing kept: nothing said of it */
static void
nothing_kept(void)
{
	loader_log_append_kept();
	CHECK(loader_log_len == 0, "%u", loader_log_len);
}

/* a processor that dies while it writes: it goes on at once itself, another waits once, says so, and nobody waits again */
static void
holder_gone(void)
{
	const uint32_t holder = 0x000300 + 1;

	loader_log_lock = holder;
	mpidr = 0x80000300;
	tried_line("the panic of the holder itself\n");
	CHECK(log_has("the panic of the holder itself\n") && !log_has("written without it"), "%.*s", (int)loader_log_len, loader_log);
	CHECK(loader_log_lock == holder, "the lock is let go of by whoever did not take it");

	mpidr = 0x80000100;
	tried_line("another processor\n");
	CHECK(log_has("was not let go of by MPIDR 0x300: written without it from now on]\nanother processor\n"), "%.*s", (int)loader_log_len, loader_log);
	tried_line("and again\n");
	CHECK(log_has("another processor\nand again\n"), "%.*s", (int)loader_log_len, loader_log);
	CHECK(masked == 0, "%u", masked);
}

/* the kernel's message buffer behind the log, its oldest character first; one that makes no sense is left out */
static void
message_buffer(void)
{
	char ring[16] = "BUFFERold new ";
	struct msgbuf buffer = { .msg_size = 14, .msg_bufx = 6, .msg_bufc = ring };

	loader_log_append_msgbuf();
	CHECK(loader_log_len == 0, "there is none");
	msgbufp = &buffer;
	buffer.msg_bufx = 15;
	loader_log_append_msgbuf();
	CHECK(loader_log_len == 0, "its end is outside of it");
	buffer.msg_bufx = 6;
	ring[9] = 0;                                    /* (a byte never written) */
	loader_log_append_msgbuf();
	CHECK(log_has("\n--- kernel message buffer ---\noldnew BUFFER") && loader_log_len == 31 + 13, "%u: %.*s", loader_log_len, (int)loader_log_len,
	    loader_log);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "short_run", short_run }, { "long_run", long_run }, { "kept", kept }, { "replayed", replayed },
		{ "nothing_kept", nothing_kept }, { "holder_gone", holder_gone }, { "message_buffer", message_buffer },
	};

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	return argc < 2 ? 0 : 2;
}

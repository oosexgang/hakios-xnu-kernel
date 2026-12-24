/*
 * The text of others made fit for the log (bsd/dev/board/core/text.h), as it is: what is printable stays, every other byte
 * is a '?', and nothing is read past the size given or written past the room there is.
 *
 *   text_test SCENARIO
 */
#include "fakekernel.h"
#include "board/text.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static void
bytes(void)
{
	char in[257], out[257];

	/* every byte there is but the zero, which ends the text */
	for (unsigned i = 0; i < 255; i++) {
		in[i] = (char)(i + 1);
	}
	in[255] = 0;
	CHECK(darwin_printable(out, sizeof(out), in, sizeof(in)) == out, "returns where it wrote");
	for (unsigned i = 0; i < 255; i++) {
		const unsigned byte = i + 1;
		const char want = byte >= 0x20 && byte <= 0x7e ? (char)byte : '?';

		CHECK(out[i] == want, "byte %#x became %#x", byte, (unsigned char)out[i]);
	}
	CHECK(out[255] == 0, "ended");
	/* an escape that would clear the console, and a line of its own */
	darwin_printable(out, sizeof(out), "\033[2Jgone\r\nmpss: up", 32);
	CHECK(strcmp(out, "?[2Jgone??mpss: up") == 0, "\"%s\"", out);
}

static void
room(void)
{
	char out[8];

	memset(out, 'x', sizeof(out));
	darwin_printable(out, 5, "abcdefgh", 8);
	CHECK(strcmp(out, "abcd") == 0 && out[5] == 'x', "four letters and the zero, nothing behind them");
	darwin_printable(out, 1, "abc", 3);
	CHECK(out[0] == 0, "room for the zero alone");
	memset(out, 'x', sizeof(out));
	darwin_printable(out, 0, "abc", 3);
	CHECK(out[0] == 'x', "no room: nothing written");
}

static void
sizes(void)
{
	const char name[4] = { 'c', 'o', 'r', 'e' };    /* (a name that fills its field has no zero) */
	char out[16], same[] = "a\tb\x80";

	CHECK(strcmp(darwin_printable(out, sizeof(out), name, sizeof(name)), "core") == 0, "no further than its field: \"%s\"", out);
	CHECK(strcmp(darwin_printable(out, sizeof(out), name, 0), "") == 0, "nothing of nothing");
	CHECK(strcmp(darwin_printable(out, sizeof(out), "ab\0cd", 5), "ab") == 0, "up to the zero");
	CHECK(strcmp(darwin_printable(same, sizeof(same), same, sizeof(same)), "a?b?") == 0, "onto itself: \"%s\"", same);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "bytes", bytes }, { "room", room }, { "sizes", sizes },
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
			fprintf(stderr, "%-10s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}

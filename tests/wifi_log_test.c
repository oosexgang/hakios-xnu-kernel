/*
 * What the Wi-Fi driver says (bsd/dev/board/net/wifi_log.c): what is kept back, what is said all the same, and the last of what was kept once
 * the radio has not come up.
 *
 *   wifi_log_test SCENARIO
 */
#include "fakekernel.h"
#include <stdlib.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* the kernel's own log, whose lines are only counted; the loader's is the harness's */
static unsigned kernel_lines;
static int
kernel_log(const char *format, ...)
{
	(void)format;
	return (int)++kernel_lines;
}
#define printf          kernel_log
#include "board/wifi_log.c"
#undef printf

extern char log_text[];
extern unsigned log_length;

/* nothing is kept until asked: both kinds go to both logs */
static void
aloud(void)
{
	CHECK(darwin_wifi_say("wifi: step %u\n", 1u) == 13 && darwin_wifi_tell("wifi: up\n") == 9, "a line's length is returned");
	CHECK(strstr(log_text, "wifi: step 1\nwifi: up\n") != NULL && kernel_lines == 2, "%u lines: %s", kernel_lines, log_text);
	CHECK(!darwin_wifi_log_kept(), "and nothing is kept");
}

/* kept: not to be seen until the radio has not come up, then in its order, and from then on lines are said again */
static void
kept_back(void)
{
	darwin_wifi_log_keep();
	CHECK(darwin_wifi_log_kept(), "it is said that lines are kept");
	CHECK(darwin_wifi_say("wifi: first\n") == 12, "its length all the same");
	darwin_wifi_tell("wifi: for all to see\n");
	darwin_wifi_say("wifi: second\n");
	CHECK(strstr(log_text, "first") == NULL && strstr(log_text, "for all to see") != NULL && kernel_lines == 1, "%s", log_text);
	darwin_wifi_log_show_kept();
	CHECK(strstr(log_text, "wifi: first\nwifi: second\n") != NULL, "%s", log_text);
	CHECK(!darwin_wifi_log_kept(), "nothing more is kept");
	darwin_wifi_say("wifi: after\n");
	CHECK(strstr(log_text, "wifi: after\n") != NULL, "%s", log_text);
}

/* more than there is room for: the last 24 KB of it, whole to the last character */
static void
round_and_round(void)
{
	const char *first, *last;
	unsigned a = 0, b = 0;

	darwin_wifi_log_keep();
	for (unsigned i = 0; i < 9000; i++) {
		darwin_wifi_say("wifi: line %05u\n", i);
	}
	darwin_wifi_log_show_kept();
	first = strstr(log_text, "wifi: line ");
	last = strstr(log_text, "wifi: line 08999\n");
	CHECK(first != NULL && last != NULL && last > first, "the end of it is there");
	if (first == NULL || last == NULL) {
		return;
	}
	CHECK(last + 17 - first <= SHOWN_MOST && last + 17 - first > SHOWN_MOST - 17, "%ld bytes of whole lines", (long)(last + 17 - first));
	a = (unsigned)strtoul(first + 11, NULL, 10);
	for (const char *at = first; at <= last; at += 17, a++) {
		b = (unsigned)strtoul(at + 11, NULL, 10);
		CHECK(a == b, "line %u where %u was to be", b, a);
		if (a != b) {
			return;
		}
	}
}

/* on the way back to the loader: nothing is kept, and the kernel's own log, which may not be written there, is not */
static void
leaves(void)
{
	darwin_wifi_log_keep();
	darwin_wifi_log_leave();
	darwin_wifi_say("wifi: the last word\n");
	darwin_wifi_tell("wifi: off\n");
	CHECK(strstr(log_text, "wifi: the last word\nwifi: off\n") != NULL && kernel_lines == 0, "%u: %s", kernel_lines, log_text);
}

int
main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*run)(void);
	} scenarios[] = { { "aloud", aloud }, { "kept-back", kept_back }, { "round-and-round", round_and_round }, { "leaves", leaves } };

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

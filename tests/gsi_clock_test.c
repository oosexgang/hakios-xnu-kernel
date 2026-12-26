/*
 * The time of day under darwin-launcher (gsi/host/clock.c), compiled as it is, on a phone whose clock, RTC and timers are the test's.
 * Each scene is a boot of its own: what is kept from the boot before, then what happens to the clock, hour by hour.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "clock.h"
#include "say.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static char said[8192];

void
say(const char *format, ...)
{
	const size_t at = strlen(said);
	va_list ap;

	va_start(ap, format);
	vsnprintf(said + at, sizeof(said) - at, format, ap);
	va_end(ap);
}

/* ---- the phone ---- */

#define BUILT   1700000000L             /* the launcher's build */
#define DAY     86400L

static char root[256];
static long linux_time, boottime;       /* the clock, and the time since the phone was started */
static int armed, cancelled;            /* the timer: made, and the clock set since */
#define TIMER   1000

static void
set_clock(long to)
{
	linux_time = to;
	cancelled = armed;
}

/* what happens next: an hour goes by, the clock is set to a time while the timer is waited for, or before it is made */
struct event {
	enum { END, HOUR, SET, SET_BETWEEN } what;
	long to;
};
static const struct event *next;
static jmp_buf over;                    /* the scene is: nothing wakes the thread any more */

static const char *
phones(const char *path)
{
	static char where[4][512];
	static unsigned n;
	char *const to = where[n++ % 4];

	snprintf(to, sizeof(where[0]), "%s%s", path[0] == '/' && strncmp(path, root, strlen(root)) != 0 ? root : "", path);
	return to;
}

static int
fake_gettime(clockid_t clock, struct timespec *ts)
{
	(void)clock;
	*ts = (struct timespec){ .tv_sec = boottime };
	return 0;
}

static int
fake_settime(clockid_t clock, const struct timespec *ts)
{
	(void)clock;
	set_clock(ts->tv_sec);
	return 0;
}

static time_t
fake_time(time_t *t)
{
	(void)t;
	return linux_time;
}

int
timerfd_create(int clock, int flags)
{
	(void)clock;
	(void)flags;
	if (next->what == SET_BETWEEN) {
		set_clock((next++)->to);
	}
	return TIMER;
}

int
timerfd_settime(int fd, int flags, const struct itimerspec *new_value, struct itimerspec *old_value)
{
	(void)old_value;
	CHECK(fd == TIMER && flags == (TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET), "%#x", flags);
	CHECK(new_value->it_value.tv_sec == linux_time + 3600, "%ld", (long)new_value->it_value.tv_sec);
	armed = 1;
	cancelled = 0;
	return 0;
}

static ssize_t
fake_read(int fd, void *to, size_t size)
{
	if (fd != TIMER) {
		return read(fd, to, size);
	}
	if (!cancelled && next->what == HOUR) {
		next++;
		linux_time += 3600;
		boottime += 3600;
		*(uint64_t *)to = 1;
		return sizeof(uint64_t);
	}
	if (!cancelled && next->what == SET) {
		set_clock((next++)->to);
	}
	if (!cancelled) {
		longjmp(over, 1);
	}
	errno = ECANCELED;
	return -1;
}

static int
fake_close(int fd)
{
	if (fd != TIMER) {
		return close(fd);
	}
	armed = 0;
	return 0;
}

static int
fake_thread(pthread_t *th, const pthread_attr_t *attr, void *(*run)(void *), void *arg)
{
	(void)th;
	(void)attr;
	if (setjmp(over) == 0) {
		run(arg);
	}
	return 0;
}

#define LAUNCHER_BUILT                  BUILT
#undef CLOCK_BOOTTIME
#define CLOCK_BOOTTIME                  CLOCK_MONOTONIC
#define open(path, ...)                 open(phones(path), __VA_ARGS__)
#define mkdir(path, mode)               mkdir(phones(path), mode)
#define rename(from, to)                rename(phones(from), phones(to))
#define lstat(path, st)                 lstat(phones(path), st)
#define opendir(path)                   opendir(phones(path))
#define read(fd, to, size)              fake_read(fd, to, size)
#define close(fd)                       fake_close(fd)
#define clock_gettime(clock, ts)        fake_gettime(clock, ts)
#define clock_settime(clock, ts)        fake_settime(clock, ts)
#define time(t)                         fake_time(t)
#define pthread_create                  fake_thread
#include "../gsi/host/clock.c"
#undef open
#undef mkdir
#undef rename
#undef read
#undef close

static void
put(const char *path, const char *text)
{
	FILE *f = fopen(phones(path), "w");

	CHECK(f != NULL, "%s: %s", path, strerror(errno));
	if (f != NULL) {
		fputs(text, f);
		fclose(f);
	}
}

/* what is kept: the time of day less the RTC's, and the latest known */
static void
kept_is(long offset, long last, const char *when)
{
	char is[64] = "", want[64];
	FILE *f = fopen(phones("/metadata/darwin/clock"), "r");

	if (f != NULL) {
		(void)!fgets(is, sizeof(is), f);
		fclose(f);
	}
	snprintf(want, sizeof(want), "%ld %ld\n", offset, last);
	CHECK(strcmp(is, want) == 0, "%s: kept %.*s, not %.*s\n%s", when, (int)strcspn(is, "\n"), is, (int)strcspn(want, "\n"), want,
	    said);
}

/* a boot: Linux's clock at its start, the RTC's (-1: none), what the boot before kept, what happens */
static void
boot(long now, long rtc, const char *was, const struct event *events)
{
	char text[32];

	said[0] = 0;
	linux_time = now;
	boottime = 60;
	armed = cancelled = 0;
	rtc_said = 0;
	next = events;
	snprintf(text, sizeof(text), "%ld\n", rtc);
	if (rtc >= 0) {
		put("/sys/class/rtc/rtc0/since_epoch", text);
	} else {
		(void)unlink(phones("/sys/class/rtc/rtc0/since_epoch"));
	}
	(void)unlink(phones("/metadata/darwin/clock"));
	if (was != NULL) {
		put("/metadata/darwin/clock", was);
	}
	(void)clock_start();
	CHECK(next->what == END, "not all of it happened");
}

int
main(void)
{
	static const struct event nothing[] = { { END, 0 } };
	const long today = BUILT + 100 * DAY;
	char was[64];

	snprintf(root, sizeof(root), "%s/gsi_clock_test.XXXXXX", getenv("TMPDIR") != NULL ? getenv("TMPDIR") : "/tmp");
	if (mkdtemp(root) == NULL) {
		perror(root);
		return 1;
	}
	const char *const dirs[] = { "/metadata", "/metadata/darwin", "/metadata/gsi", "/sys", "/sys/class", "/sys/class/rtc",
		"/sys/class/rtc/rtc0" };
	for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		(void)mkdir(phones(dirs[i]), 0700);
	}
	/* (DSU's installation, before the launcher was built) */
	struct timespec old[2] = { { .tv_sec = BUILT - DAY }, { .tv_sec = BUILT - DAY } };
	(void)utimensat(AT_FDCWD, phones("/metadata/gsi"), old, 0);

	/* a clock that is right stays, and is kept; every hour again */
	{
		static const struct event hours[] = { { HOUR, 0 }, { HOUR, 0 }, { END, 0 } };
		boot(today, 5000, NULL, hours);
		CHECK(linux_time == today + 7200, "%ld", linux_time);
		kept_is(today + 7200 - 5000, today + 7200, "after two hours");
	}
	/* an RTC that counts from anywhere: the offset kept makes the time of it */
	snprintf(was, sizeof(was), "%ld %ld\n", today - 5000, today);
	boot(5600, 5600, was, nothing);
	CHECK(linux_time == today + 600, "%ld", linux_time - today);
	/* ... no RTC, and one that started again: the latest known */
	boot(60, -1, was, nothing);
	CHECK(linux_time == today, "%ld", linux_time - today);
	boot(60, 60, was, nothing);
	CHECK(linux_time == today, "%ld", linux_time - today);
	/* nothing kept: the launcher's build */
	boot(60, 60, NULL, nothing);
	CHECK(linux_time == BUILT, "%ld", linux_time - BUILT);
	/* time_daemon sets the RTC's 1970: put back, and that is kept, without a word of its own */
	{
		static const struct event daemon[] = { { SET, 7 }, { END, 0 } };
		boot(today, 5000, NULL, daemon);
		CHECK(linux_time == today, "%ld", linux_time);
		CHECK(strstr(said, "put back to") != NULL && strstr(said, "clock: set to 2") == NULL, "%s", said);
	}
	/* ... again and again: not for ever */
	{
		static const struct event fight[] = { { SET, 1 }, { SET, 2 }, { SET, 3 }, { SET, 4 }, { SET, 5 }, { SET, 6 }, { SET, 7 },
			{ SET, 8 }, { SET, 9 }, { END, 0 } };
		boot(today, 5000, NULL, fight);
		CHECK(linux_time == 9 && strstr(said, "left (put back 8 times)") != NULL, "%ld %s", linux_time, said);
		kept_is(today - 5000, today, "after the fight");
	}
	/* the network's time, after a boot in which the clock was a year ahead: it is right, and the year ahead forgotten */
	{
		const struct event network[] = { { SET, today }, { HOUR, 0 }, { END, 0 } };
		snprintf(was, sizeof(was), "%ld %ld\n", today + 365 * DAY - 5000, today + 365 * DAY);
		boot(today + 365 * DAY, 5000, was, network);
		CHECK(linux_time == today + 3600, "%ld days ahead", (linux_time - today) / DAY);
		kept_is(today + 3600 - 5000, today + 3600, "after the network's time");
	}
	/* set while the timer is made anew after another: seen, not left for the hour */
	{
		const struct event twice[] = { { SET, today + 5 * DAY }, { SET_BETWEEN, today + 9 * DAY }, { END, 0 } };
		boot(today, 5000, NULL, twice);
		kept_is(today + 9 * DAY - 5000, today + 9 * DAY, "set twice");
	}

	(void)unlink(phones("/sys/class/rtc/rtc0/since_epoch"));
	(void)unlink(phones("/metadata/darwin/clock"));
	(void)unlink(phones("/metadata/darwin/clock.new"));
	for (unsigned i = sizeof(dirs) / sizeof(dirs[0]); i-- > 0;) {
		(void)rmdir(phones(dirs[i]));
	}
	(void)rmdir(root);
	fprintf(stderr, "gsi_clock_test: %d failed\n", failures);
	return failures != 0;
}

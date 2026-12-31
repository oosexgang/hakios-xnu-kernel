/*
 * Darwin GSI: the time of day. A kernel built for the GSI has no clock of its own: the launcher says what time it is
 * when it starts (/chosen/boot-epoch; iokit's GenericARMPE.cpp), and the kernel sets Linux's clock when Darwin sets its
 * own (gsi_set_time(): timed from the network, or Settings by hand).
 *
 * On a phone, Android's framework sets Linux's clock at every boot; in the GSI none runs, and Linux's clock is the
 * real-time clock's -- which on many phones (Qualcomm's) counts from anywhere, the time of day being an offset that
 * Android keeps in its own data. So this keeps one too, in /metadata/darwin/clock (/metadata: every phone DSU runs on
 * has it, and it outlives the GSI's data): "OFFSET LAST", the time of day less the RTC's, and the latest time of day
 * known.
 *
 * At the start, Linux's time if it is plausible: not before this launcher was built, before the newest file of
 * /metadata/gsi (where DSU's installer wrote, from a system that knew the time), or before LAST. Else the RTC's plus
 * OFFSET, if that is. Else the latest of those: a time that has passed, nearer than any other this knows. Linux is set
 * to it. Then a thread keeps the file: when the clock is set (by the kernel, or by a vendor's daemon), and every hour.
 * A time set that is not plausible is put back (a few times; not a fight): Qualcomm's time_daemon, starting beside
 * darwin-launcher with no offset of its own in the GSI's data, sets Linux's clock to the RTC's -- 1970. LAST does not count for that:
 * the clock may have been ahead (a date set by hand, for a day), and a time set back from it is then the right one.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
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

#ifndef LAUNCHER_BUILT
#define LAUNCHER_BUILT 0        /* (build.sh: the time it built the launcher) */
#endif

#define DIR_KEPT        "/metadata/darwin"
#define FILE_KEPT       DIR_KEPT "/clock"

static long floor_time;         /* no time of day before this is plausible: the launcher's build, DSU's installation */
static long wall_less_boot;     /* the time of day less CLOCK_BOOTTIME's, as last known plausible */
static int rtc_said;            /* (the RTC's absence said once) */

static long
boot_seconds(void)
{
	struct timespec ts;

	return clock_gettime(CLOCK_BOOTTIME, &ts) == 0 ? (long)ts.tv_sec : 0;
}

static const char *
utc(long secs, char at[32])
{
	time_t t = (time_t)secs;
	struct tm tm;

	strftime(at, 32, "%Y-%m-%d %H:%M:%S", gmtime_r(&t, &tm));
	return at;
}

/* the RTC's seconds; -1 without one */
static long
rtc_seconds(void)
{
	char buf[32];
	int fd = open("/sys/class/rtc/rtc0/since_epoch", O_RDONLY | O_CLOEXEC);
	ssize_t n = fd >= 0 ? read(fd, buf, sizeof(buf) - 1) : -1;

	if (fd >= 0) {
		close(fd);
	}
	if (n <= 0) {
		if (!rtc_said) {
			rtc_said = 1;
			say("darwin-launcher: clock: no RTC (/sys/class/rtc/rtc0): only the latest time known is kept\n");
		}
		return -1;
	}
	buf[n] = 0;
	return strtol(buf, NULL, 10);
}

/* the newest modification under PATH, DEPTH directories down */
static long
newest(const char *path, int depth)
{
	struct stat st;
	long t = 0;

	if (lstat(path, &st) != 0) {
		return 0;
	}
	t = st.st_mtime;
	if (S_ISDIR(st.st_mode) && depth > 0) {
		DIR *d = opendir(path);
		struct dirent *e;
		char sub[512];
		while (d != NULL && (e = readdir(d)) != NULL) {
			if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
				continue;
			}
			snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
			long s = newest(sub, depth - 1);
			t = s > t ? s : t;
		}
		if (d != NULL) {
			closedir(d);
		}
	}
	return t;
}

static int
kept(long *offset, long *last)
{
	char buf[64];
	int fd = open(FILE_KEPT, O_RDONLY | O_CLOEXEC);
	ssize_t n = fd >= 0 ? read(fd, buf, sizeof(buf) - 1) : -1;

	if (fd >= 0) {
		close(fd);
	}
	if (n <= 0) {
		return 0;
	}
	buf[n] = 0;
	return sscanf(buf, "%ld %ld", offset, last) == 2;
}

/* the time now into the file, if it is plausible */
static void
keep(void)
{
	static int failed;
	long now = (long)time(NULL), rtc = rtc_seconds(), offset = 0, last = 0;
	char buf[64];

	if (now < floor_time) {
		return;
	}
	if (rtc < 0) {
		(void)kept(&offset, &last);     /* (no RTC: the offset kept stays, for whatever it is worth) */
	} else {
		offset = now - rtc;
	}
	int n = snprintf(buf, sizeof(buf), "%ld %ld\n", offset, now);
	mkdir(DIR_KEPT, 0700);
	int fd = open(FILE_KEPT ".new", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0 || write(fd, buf, (size_t)n) != n || fsync(fd) != 0 || rename(FILE_KEPT ".new", FILE_KEPT) != 0) {
		if (!failed) {
			failed = 1;
			say("darwin-launcher: clock: %s: %s: the time is not kept\n", FILE_KEPT, strerror(errno));
		}
	} else {
		failed = 0;
	}
	if (fd >= 0) {
		close(fd);
	}
}

/* the clock was set: kept where it is plausible, else put back; what is put back comes here again, as EXPECTED */
static void
look(int *put_back, long *expected)
{
	const long now = (long)time(NULL);
	char at[32], to[32];

	if (now >= floor_time) {
		wall_less_boot = now - boot_seconds();
		if (*expected == 0 || now < *expected - 2 || now > *expected + 2) {
			say("darwin-launcher: clock: set to %s UTC\n", utc(now, at));
		}
		*expected = 0;
		keep();
	} else if (*put_back < 8) {
		++*put_back;
		*expected = boot_seconds() + wall_less_boot;
		struct timespec ts = { .tv_sec = *expected, .tv_nsec = 0 };
		int r = clock_settime(CLOCK_REALTIME, &ts);
		say("darwin-launcher: clock: set to %s UTC by another program, not plausible: %s %s UTC\n", utc(now, at),
		    r == 0 ? "put back to" : "could not put back", utc(*expected, to));
	} else {
		say("darwin-launcher: clock: set to %s UTC, not plausible: left (put back %d times)\n", utc(now, at), *put_back);
	}
}

static void *
keeper(void *arg)
{
	int put_back = 0, set = 0;
	long expected = 0;      /* what this set the clock to itself: (no line about it) */

	(void)arg;
	for (;;) {
		/* (the timer first, then the look at the clock: a time set between the two would be nobody's to notice) */
		int fd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC);
		if (fd < 0) {
			say("darwin-launcher: clock: timerfd: %s\n", strerror(errno));
			return NULL;
		}
		struct itimerspec it = { .it_interval = { 3600, 0 }, .it_value = { time(NULL) + 3600, 0 } };
		if (timerfd_settime(fd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &it, NULL) != 0) {
			say("darwin-launcher: clock: timerfd: %s\n", strerror(errno));
			close(fd);
			return NULL;
		}
		if (set) {
			look(&put_back, &expected);
		}
		for (;;) {
			uint64_t ticks;
			ssize_t r = read(fd, &ticks, sizeof(ticks));
			if (r == sizeof(ticks)) {
				keep();
				continue;
			}
			if (r < 0 && errno == EINTR) {
				continue;
			}
			break;  /* ECANCELED: the clock was set; the timer is made again */
		}
		close(fd);
		set = 1;
	}
}

long
clock_start(void)
{
	long now = (long)time(NULL), rtc = rtc_seconds(), offset = 0, last = 0;
	const int have = kept(&offset, &last);
	const char *from = "Linux's clock";
	long chosen = now;

	floor_time = LAUNCHER_BUILT;
	long gsi = newest("/metadata/gsi", 3);
	floor_time = gsi > floor_time ? gsi : floor_time;
	const long latest = have && last > floor_time ? last : floor_time;
	if (now < latest) {
		if (have && rtc >= 0 && rtc + offset >= latest) {
			chosen = rtc + offset;
			from = "the RTC and the offset kept in " FILE_KEPT;
		} else {
			chosen = latest;
			from = "the latest time known (the launcher's build, DSU's installation, " FILE_KEPT ")";
		}
		struct timespec ts = { .tv_sec = chosen, .tv_nsec = 0 };
		if (clock_settime(CLOCK_REALTIME, &ts) != 0) {
			say("darwin-launcher: clock: setting Linux's: %s\n", strerror(errno));
		}
	}
	char at[32];
	say("darwin-launcher: clock: %s UTC, from %s\n", utc(chosen, at), from);
	wall_less_boot = chosen - boot_seconds();
	keep();

	pthread_t th;
	pthread_attr_t attr;
	sigset_t all, old;
	/* (no signal of the kernel's is this thread's: it blocks every one, as display.c's) */
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	int r = pthread_create(&th, &attr, keeper, NULL);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (r != 0) {
		say("darwin-launcher: clock: the thread: %s\n", strerror(r));
	}
	return chosen;
}

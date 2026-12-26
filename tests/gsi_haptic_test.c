/*
 * What darwin-hapticd plays on a phone's motor of what Darwin plays on its actuator (gsi/daemons/hapticd/hapticd.c), compiled as
 * it is. The clock is the test's, as are the kernel's messages, each at its time, and the motor: an input device with force
 * feedback whose calls take as long as the test says.
 */
#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <linux/input.h>
#include "gsi_haptic.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- the clock, the kernel's messages, the motor ---- */

static uint64_t clock_us;
static unsigned call_us;                /* how long a call of the motor's takes */

#define MESSAGES        4096
static struct { uint64_t at; struct gsi_haptic_msg m; } sent[MESSAGES];
static unsigned nsent, nread;
static uint64_t end_at;                 /* darwin-launcher's end */

#define PLAYS           256
static struct { uint64_t at; int ms; int level; } plays[PLAYS];
static unsigned nplays;
static int uploaded_ms, uploaded_level;

static int
fake_clock_gettime(struct timespec *ts)
{
	ts->tv_sec = (time_t)(clock_us / 1000000);
	ts->tv_nsec = (long)(clock_us % 1000000 * 1000);
	return 0;
}

static int
fake_poll(struct pollfd *p, int ms)
{
	const uint64_t next = nread < nsent ? sent[nread].at : end_at;

	clock_us += 5;
	if (next > clock_us) {
		if (ms >= 0 && clock_us + (uint64_t)ms * 1000 < next) {
			clock_us += (uint64_t)ms * 1000;
			p->revents = 0;
			return 0;
		}
		clock_us = next;
	}
	p->revents = POLLIN;
	return 1;
}

static ssize_t
fake_recv(void *m, size_t size)
{
	clock_us += 5;
	if (nread < nsent && sent[nread].at <= clock_us) {
		memcpy(m, &sent[nread++].m, size);
		return (ssize_t)size;
	}
	if (nread == nsent && end_at <= clock_us) {
		return 0;
	}
	errno = EAGAIN;
	return -1;
}

static int
fake_ioctl(int fd, unsigned long what, void *of)
{
	(void)fd;
	if (what == EVIOCSFF) {
		const struct ff_effect *const e = of;

		uploaded_ms = e->replay.length;
		uploaded_level = e->u.constant.level;
	}
	return 0;
}

static ssize_t
fake_write(int fd, const void *of, size_t size)
{
	const struct input_event *const ev = of;

	(void)fd;
	if (ev->code != FF_GAIN && nplays < PLAYS) {
		plays[nplays].at = clock_us;
		plays[nplays].ms = ev->value ? uploaded_ms : 0;
		plays[nplays++].level = uploaded_level;
	}
	clock_us += call_us;
	return (ssize_t)size;
}

#define clock_gettime(which, ts)        fake_clock_gettime(ts)
#define poll(p, n, ms)                  fake_poll(p, ms)
#define recv(fd, m, size, flags)        fake_recv(m, size)
#define ioctl(fd, what, of)             fake_ioctl(fd, what, of)
#define write(fd, of, size)             fake_write(fd, of, size)
#define main                            hapticd_main
#include "../gsi/daemons/hapticd/hapticd.c"
#undef main

/* ---- Darwin ---- */

#define WRITE_US        5333                    /* 256 frames at 48 kHz */

static uint64_t
sends(uint64_t at, uint32_t op, uint32_t peak)
{
	sent[nsent].at = at;
	sent[nsent++].m = (struct gsi_haptic_msg){ GSI_HAPTIC_MAGIC, op, { peak, 256, 0, 0 } };
	return at + WRITE_US;
}

/* a waveform of so many milliseconds, and the silence after it */
static uint64_t
waveform(uint64_t at, unsigned ms, uint32_t peak)
{
	const uint64_t end = at + ms * 1000;

	while (at < end) {
		at = sends(at, GSI_HAPTIC_SOUND, peak);
	}
	return sends(at, GSI_HAPTIC_QUIET, 0);
}

static void
start(unsigned takes_us)
{
	call_us = takes_us;
	clock_us = 1000000;
	nsent = nread = nplays = 0;
	heard_us = quiet_us = onset_us = 0;
	heard_peak = onset_frames = 0;
	taps = vibrations = strange = 0;
	by = GSI_HAPTIC_BY_FF;
	ff_effect.type = FF_CONSTANT;
	ff_effect.id = 7;
	ff_gain = true;
}

static void
finish(uint64_t at)
{
	end_at = at;
	serve(3);
}

int
main(void)
{
	static const unsigned takes[] = { 0, 12000, 40000, 80000, 150000 };
	uint64_t at;

	freopen("/dev/null", "w", stderr);
	setvbuf(stdout, NULL, _IOLBF, 0);
	dup2(1, 2);
	for (unsigned i = 0; i < sizeof(takes) / sizeof(takes[0]); i++) {
		const unsigned t = takes[i];

		/* a tap is one tap, a soft one softer */
		start(t);
		at = waveform(1100000, 21, 32000);
		at = waveform(at + 500000, 21, 2000);
		finish(at + 1000000);
		CHECK(taps == 2 && vibrations == 0 && nplays == 2, "calls of %u us: %u taps, %u vibrations, %u plays", t, taps, vibrations,
		    nplays);
		CHECK(plays[0].ms == TAP_MS && plays[0].level == 0x7fff && plays[1].level < 0x7fff * 7 / 10, "levels %d, %d",
		    plays[0].level, plays[1].level);
		/* (the motor is told its strength first, which is a call too) */
		CHECK(plays[0].at - 1100000 < SETTLE_US + t, "%llu us after its first write", (unsigned long long)plays[0].at - 1100000);

		/* a vibration of five seconds: a tap, then the motor on all of the time, and off when it ends */
		start(t);
		at = waveform(1100000, 5000, 32000);
		finish(at + 1000000);
		CHECK(taps == 1 && vibrations == 1, "calls of %u us: %u taps, %u vibrations of one", t, taps, vibrations);
		for (unsigned p = 1; p + 1 < nplays; p++) {
			CHECK(plays[p].ms == VIBRATE_MS && plays[p + 1].at < plays[p].at + VIBRATE_MS * 1000ULL, "a gap after play %u", p);
		}
		CHECK(nplays > 2 && plays[nplays - 1].ms == 0 && plays[nplays - 1].at >= at - WRITE_US &&
		    plays[nplays - 1].at < at + ACTIVE_US + 2 * t + 5000, "off %lld us after its end", (long long)(plays[nplays - 1].at - at));

		/* darwin-launcher gone while the motor is on */
		start(t);
		at = 1100000;
		while (at < 1900000) {
			at = sends(at, GSI_HAPTIC_SOUND, 32000);
		}
		finish(at);
		CHECK(vibrations == 1 && plays[nplays - 1].ms == 0, "left on");
	}

	/* taps close to each other are each felt */
	start(12000);
	at = 1100000;
	for (int n = 0; n < 10; n++) {
		at = waveform(at, 10, 32000) + 80000;
	}
	finish(at);
	CHECK(taps == 10 && vibrations == 0, "%u of 10 taps, %u vibrations", taps, vibrations);
	printf("gsi_haptic_test: %s\n", failures ? "FAILED" : "ok");
	return failures != 0;
}

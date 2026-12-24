/*
 * Darwin arch/um: the satellite navigation receiver of the phone the kernel runs on, which Android drives
 * (osfmk/um/um_gnss.h).
 *
 * The source of kern.darwin.gnss and its kin (bsd/dev/board/mpss.c, sys/board/loc.h) in place of the modem's: a read
 * gives the last fix darwin-gnssd sent -- what Android's GNSS HAL reported --, valid while it is at most FRESH_MS
 * old (the HAL reports once a second while a session runs); gpsd's start and stop of a session are sent on (UMN_RUN),
 * and a position locationd knows is given to the receiver as Android's own framework gives it (UMN_HINT). What
 * darwin-gnssd says is read whenever a reader looks: no thread of its own.
 *
 * Without /um-gnss (no darwin-gnssd, or a phone whose Android has no GNSS HAL) the modem's receiver is the source, as
 * before -- here none, and kern.darwin.gnss answers ENODEV: gpsd's device knows there is no receiver.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <string.h>
#include <sys/board/loc.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "../../../osfmk/um/um_gnss.h"

extern long um_linux_syscall(long nr, long a, long b, long c, long d, long e, long f);
void darwin_um_gnss_init(void);

/* Linux's */
#define LNX_sendto              206
#define LNX_recvfrom            207
#define LNX_EINTR               4
#define LNX_EAGAIN              11
#define LNX_MSG_DONTWAIT        0x40
#define LNX_MSG_NOSIGNAL        0x4000

#define FRESH_MS                3000
#define TELL_MS                 2               /* a start or stop there was no room for is said again after this, */
#define TELL_TRIES              50              /* ... so often, and then at each look at a fix */

static LCK_GRP_DECLARE(umn_lck_grp, "um-gnss");
static LCK_MTX_DECLARE(umn_lock, &umn_lck_grp);

static int32_t umn_fd = -1;
static bool umn_gone, umn_has_hal;
static bool umn_wanted, umn_told;               /* gpsd's session: as it is to be, and as darwin-gnssd was last told */
static struct umn_msg umn_last;                 /* the last fix */
static uint64_t umn_last_ms;                    /* when it came (0: none yet) */
static uint32_t umn_used, umn_seen;             /* satellites used in the fix, in view */
static uint64_t umn_fixes;

static uint64_t
umn_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000;
}

/* (lock held) whether it was sent: a socket darwin-gnssd has not emptied has no room */
static bool
umn_send(const struct umn_msg *m)
{
	long r;

	if (umn_gone) {
		return false;
	}
	do {
		r = um_linux_syscall(LNX_sendto, umn_fd, (long)m, (long)sizeof(*m), LNX_MSG_DONTWAIT | LNX_MSG_NOSIGNAL, 0, 0);
	} while (r == -LNX_EINTR);
	if (r != (long)sizeof(*m) && r != -LNX_EAGAIN) {
		umn_gone = true;
		printf("um-gnss: darwin-gnssd is gone (%ld): no more fixes\n", r);
	}
	return r == (long)sizeof(*m);
}

/* (lock held) the session's start or stop, said until it was sent: a receiver nobody stopped goes on, and drains */
static void
umn_tell(void)
{
	struct umn_msg m = { .magic = UMN_MAGIC, .op = UMN_RUN, .a = { umn_wanted ? 1 : 0, 0 } };

	if (umn_told != umn_wanted && umn_send(&m)) {
		umn_told = umn_wanted;
	}
}

/* (lock held) what darwin-gnssd has said since the last look */
static void
umn_drain(void)
{
	struct umn_msg m;
	long r;

	while (!umn_gone) {
		r = um_linux_syscall(LNX_recvfrom, umn_fd, (long)&m, (long)sizeof(m), LNX_MSG_DONTWAIT, 0, 0);
		if (r == -LNX_EINTR) {
			continue;
		}
		if (r == -LNX_EAGAIN) {
			return;
		}
		if (r <= 0) {
			umn_gone = true;
			printf("um-gnss: darwin-gnssd is gone (%ld): no more fixes\n", r);
			return;
		}
		if (r != (long)sizeof(m) || m.magic != UMN_MAGIC) {
			continue;
		}
		if (m.op == UMN_HELLO) {
			umn_has_hal = m.a[0] != 0;
			if (m.a[0] >= 100) {
				printf("um-gnss: darwin-gnssd: Android's GNSS HAL (AIDL version %d)\n", m.a[0] - 100);
			} else if (m.a[0] > 0) {
				printf("um-gnss: darwin-gnssd: Android's GNSS HAL (HIDL %d.%d)\n", m.a[0] / 10, m.a[0] % 10);
			} else {
				printf("um-gnss: darwin-gnssd: no GNSS HAL\n");
			}
		} else if (m.op == UMN_FIX) {
			umn_last = m;
			umn_last_ms = umn_ms();
			if (umn_fixes++ == 0) {
				printf("um-gnss: the first fix from Android's receiver\n");
			}
		} else if (m.op == UMN_SATS) {
			umn_used = (uint32_t)m.a[0];
			umn_seen = (uint32_t)m.a[1];
		}
	}
}

static int
umn_fix(struct darwin_gnss_fix *fix)
{
	lck_mtx_lock(&umn_lock);
	umn_drain();
	umn_tell();
	if (umn_gone || !umn_has_hal) {
		lck_mtx_unlock(&umn_lock);
		return ENODEV;
	}
	fix->satellites = umn_used;
	if (umn_last_ms != 0 && umn_ms() - umn_last_ms <= FRESH_MS) {
		fix->valid = 1;
		fix->lat = umn_last.lat;
		fix->lon = umn_last.lon;
		fix->alt = umn_last.alt;
		fix->hacc = umn_last.hacc;
		fix->vacc = umn_last.vacc;
		fix->speed = umn_last.speed;
		fix->course = umn_last.course;
		fix->has = umn_last.has;
		fix->utc_ms = umn_last.utc_ms;
		fix->session_status = 0;        /* (success) */
	} else {
		fix->valid = 0;
		fix->session_status = 1;        /* (in progress) */
	}
	lck_mtx_unlock(&umn_lock);
	return 0;
}

static void
umn_run(int on)
{
	lck_mtx_lock(&umn_lock);
	umn_drain();
	if (on && !umn_wanted) {
		/* (what lay in the socket is the last session's: read now, it is as old as that, not new) */
		umn_last_ms = 0;
	}
	umn_wanted = on != 0;
	umn_tell();
	for (unsigned tries = 0; umn_told != umn_wanted && !umn_gone && tries < TELL_TRIES; tries++) {
		delay_for_interval(TELL_MS, NSEC_PER_MSEC);
		umn_tell();
	}
	lck_mtx_unlock(&umn_lock);
	printf("um-gnss: gpsd %s a session (%llu fixes so far, %u satellites in view)\n", on ? "starts" : "stops", umn_fixes,
	    umn_seen);
}

static void
umn_hint(const struct darwin_gnss_hint *hint)
{
	struct umn_msg m = { .magic = UMN_MAGIC, .op = UMN_HINT, .lat = hint->lat, .lon = hint->lon, .hacc = hint->hacc,
		.utc_ms = hint->utc_ms };

	lck_mtx_lock(&umn_lock);
	(void)umn_send(&m);
	lck_mtx_unlock(&umn_lock);
}

static const struct darwin_gnss_source umn_source = {
	.name = "Android's (darwin-gnssd)", .fix = umn_fix, .run = umn_run, .hint = umn_hint,
};

void
darwin_um_gnss_init(void)
{
	DTEntry node;
	void const *value;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/um-gnss", &node) != kSuccess) {
		printf("um-gnss: the launcher gave no receiver (no darwin-gnssd)\n");
		return;
	}
	if (SecureDTGetProperty(node, "fd", &value, &size) != kSuccess || size < 4) {
		return;
	}
	umn_fd = *(const int32_t *)value;
	umn_has_hal = true;     /* (until darwin-gnssd says otherwise) */
	darwin_gnss_set_source(&umn_source);
}

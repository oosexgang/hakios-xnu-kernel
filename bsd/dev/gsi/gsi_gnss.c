/*
 * Darwin GSI: the satellite navigation receiver of the phone the kernel runs on, which Android drives
 * (osfmk/gsi/gsi_gnss.h).
 *
 * The source of kern.darwin.gnss and its kin (bsd/dev/board/mpss.c, sys/board/loc.h) in place of the modem's: a read
 * gives the last fix darwin-gnssd sent -- what Android's GNSS HAL reported --, valid while it is at most FRESH_MS
 * old (the HAL reports once a second while a session runs); gpsd's start and stop of a session are sent on
 * (GSI_GNSS_RUN), and a position locationd knows is given to the receiver as Android's own framework gives it
 * (GSI_GNSS_HINT). What darwin-gnssd says is read whenever a reader looks: no thread of its own.
 *
 * Without /gsi-gnss (no darwin-gnssd, or a phone whose Android has no GNSS HAL) the modem's receiver is the source, as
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

#include "../../../osfmk/gsi/gsi_gnss.h"

extern long gsi_linux_syscall(long nr, long a, long b, long c, long d, long e, long f);
void darwin_gsi_gnss_init(void);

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

static LCK_GRP_DECLARE(gsi_gnss_lck_grp, "gsi-gnss");
static LCK_MTX_DECLARE(gsi_gnss_lock, &gsi_gnss_lck_grp);

static int32_t gsi_gnss_fd = -1;
static bool gsi_gnss_gone, gsi_gnss_has_hal;
static bool gsi_gnss_wanted, gsi_gnss_told;     /* gpsd's session: as it is to be, and as darwin-gnssd was last told */
static struct gsi_gnss_msg gsi_gnss_last;       /* the last fix */
static uint64_t gsi_gnss_last_ms;               /* when it came (0: none yet) */
static uint32_t gsi_gnss_used, gsi_gnss_seen;   /* satellites used in the fix, in view */
static uint64_t gsi_gnss_fixes;

static uint64_t
gsi_gnss_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000;
}

/* (lock held) whether it was sent: a socket darwin-gnssd has not emptied has no room */
static bool
gsi_gnss_send(const struct gsi_gnss_msg *m)
{
	long r;

	if (gsi_gnss_gone) {
		return false;
	}
	do {
		r = gsi_linux_syscall(LNX_sendto, gsi_gnss_fd, (long)m, (long)sizeof(*m), LNX_MSG_DONTWAIT | LNX_MSG_NOSIGNAL, 0, 0);
	} while (r == -LNX_EINTR);
	if (r != (long)sizeof(*m) && r != -LNX_EAGAIN) {
		gsi_gnss_gone = true;
		printf("gsi-gnss: darwin-gnssd is gone (%ld): no more fixes\n", r);
	}
	return r == (long)sizeof(*m);
}

/* (lock held) the session's start or stop, said until it was sent: a receiver nobody stopped goes on, and drains */
static void
gsi_gnss_tell(void)
{
	struct gsi_gnss_msg m = { .magic = GSI_GNSS_MAGIC, .op = GSI_GNSS_RUN, .a = { gsi_gnss_wanted ? 1 : 0, 0 } };

	if (gsi_gnss_told != gsi_gnss_wanted && gsi_gnss_send(&m)) {
		gsi_gnss_told = gsi_gnss_wanted;
	}
}

/* (lock held) what darwin-gnssd has said since the last look */
static void
gsi_gnss_drain(void)
{
	struct gsi_gnss_msg m;
	long r;

	while (!gsi_gnss_gone) {
		r = gsi_linux_syscall(LNX_recvfrom, gsi_gnss_fd, (long)&m, (long)sizeof(m), LNX_MSG_DONTWAIT, 0, 0);
		if (r == -LNX_EINTR) {
			continue;
		}
		if (r == -LNX_EAGAIN) {
			return;
		}
		if (r <= 0) {
			gsi_gnss_gone = true;
			printf("gsi-gnss: darwin-gnssd is gone (%ld): no more fixes\n", r);
			return;
		}
		if (r != (long)sizeof(m) || m.magic != GSI_GNSS_MAGIC) {
			continue;
		}
		if (m.op == GSI_GNSS_HELLO) {
			gsi_gnss_has_hal = m.a[0] != 0;
			if (m.a[0] >= 100) {
				printf("gsi-gnss: darwin-gnssd: Android's GNSS HAL (AIDL version %d)\n", m.a[0] - 100);
			} else if (m.a[0] > 0) {
				printf("gsi-gnss: darwin-gnssd: Android's GNSS HAL (HIDL %d.%d)\n", m.a[0] / 10, m.a[0] % 10);
			} else {
				printf("gsi-gnss: darwin-gnssd: no GNSS HAL\n");
			}
		} else if (m.op == GSI_GNSS_FIX) {
			gsi_gnss_last = m;
			gsi_gnss_last_ms = gsi_gnss_ms();
			if (gsi_gnss_fixes++ == 0) {
				printf("gsi-gnss: the first fix from Android's receiver\n");
			}
		} else if (m.op == GSI_GNSS_SATS) {
			gsi_gnss_used = (uint32_t)m.a[0];
			gsi_gnss_seen = (uint32_t)m.a[1];
		}
	}
}

static int
gsi_gnss_fix(struct darwin_gnss_fix *fix)
{
	lck_mtx_lock(&gsi_gnss_lock);
	gsi_gnss_drain();
	gsi_gnss_tell();
	if (gsi_gnss_gone || !gsi_gnss_has_hal) {
		lck_mtx_unlock(&gsi_gnss_lock);
		return ENODEV;
	}
	fix->satellites = gsi_gnss_used;
	if (gsi_gnss_last_ms != 0 && gsi_gnss_ms() - gsi_gnss_last_ms <= FRESH_MS) {
		fix->valid = 1;
		fix->lat = gsi_gnss_last.lat;
		fix->lon = gsi_gnss_last.lon;
		fix->alt = gsi_gnss_last.alt;
		fix->hacc = gsi_gnss_last.hacc;
		fix->vacc = gsi_gnss_last.vacc;
		fix->speed = gsi_gnss_last.speed;
		fix->course = gsi_gnss_last.course;
		fix->has = gsi_gnss_last.has;
		fix->utc_ms = gsi_gnss_last.utc_ms;
		fix->session_status = 0;        /* (success) */
	} else {
		fix->valid = 0;
		fix->session_status = 1;        /* (in progress) */
	}
	lck_mtx_unlock(&gsi_gnss_lock);
	return 0;
}

static void
gsi_gnss_run(int on)
{
	lck_mtx_lock(&gsi_gnss_lock);
	gsi_gnss_drain();
	if (on && !gsi_gnss_wanted) {
		/* (what lay in the socket is the last session's: read now, it is as old as that, not new) */
		gsi_gnss_last_ms = 0;
	}
	gsi_gnss_wanted = on != 0;
	gsi_gnss_tell();
	for (unsigned tries = 0; gsi_gnss_told != gsi_gnss_wanted && !gsi_gnss_gone && tries < TELL_TRIES; tries++) {
		delay_for_interval(TELL_MS, NSEC_PER_MSEC);
		gsi_gnss_tell();
	}
	lck_mtx_unlock(&gsi_gnss_lock);
	printf("gsi-gnss: gpsd %s a session (%llu fixes so far, %u satellites in view)\n", on ? "starts" : "stops", gsi_gnss_fixes,
	    gsi_gnss_seen);
}

static void
gsi_gnss_hint(const struct darwin_gnss_hint *hint)
{
	struct gsi_gnss_msg m = { .magic = GSI_GNSS_MAGIC, .op = GSI_GNSS_HINT, .lat = hint->lat, .lon = hint->lon, .hacc = hint->hacc,
		.utc_ms = hint->utc_ms };

	lck_mtx_lock(&gsi_gnss_lock);
	(void)gsi_gnss_send(&m);
	lck_mtx_unlock(&gsi_gnss_lock);
}

static const struct darwin_gnss_source gsi_gnss_source = {
	.name = "Android's (darwin-gnssd)", .fix = gsi_gnss_fix, .run = gsi_gnss_run, .hint = gsi_gnss_hint,
};

void
darwin_gsi_gnss_init(void)
{
	DTEntry node;
	void const *value;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/gsi-gnss", &node) != kSuccess) {
		printf("gsi-gnss: the launcher gave no receiver (no darwin-gnssd)\n");
		return;
	}
	if (SecureDTGetProperty(node, "fd", &value, &size) != kSuccess || size < 4) {
		return;
	}
	gsi_gnss_fd = *(const int32_t *)value;
	gsi_gnss_has_hal = true; /* (until darwin-gnssd says otherwise) */
	darwin_gnss_set_source(&gsi_gnss_source);
}

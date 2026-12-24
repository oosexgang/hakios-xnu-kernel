/*
 * The modem's GNSS receiver for the GPS daemon: what is between its location service (QMI LOC: bsd/dev/board/modem/loc.c) and the programs.
 *
 * gpsd's device (userland/darwin/userland/gnss_device.cpp) writes kern.darwin.gnss_run 1 when gpsd starts a session and 0 when it stops it, reads
 * kern.darwin.gnss once a second while it runs, and gives what it knows of the place and the time through kern.darwin.gnss_inject.
 * xtra_fetch (userland/darwin/userland/xtra_fetch.m) reads kern.darwin.gnss_xtra_info and writes the predicted orbits into kern.darwin.gnss_xtra.
 * All of them answer ENODEV while the modem's location service is not there, so that gpsd's device knows there is no receiver rather than
 * no fix; kern.darwin.gnss_state is a line for people.
 *
 * Nothing is sent to the modem from a program's call: that is done by the modem's own thread (bsd/dev/board/modem/mpss.c, nas_thread()),
 * which calls darwin_gnss_advance() every two seconds, and at once when darwin_gnss_hurry() says that something has been asked for.
 */
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <sys/board/loc.h>
#include <sys/board/qrtr.h>
#include "kernel.h"
#include "mpss.h"
#include "time.h"

/*
 * The receiver goes on for a while after gpsd's session ends. locationd tries GNSS in short sessions -- three seconds, again a few
 * seconds later, while the phone lies still --, and the modem's receiver needs from twenty seconds to a minute and a half after it
 * starts to have the satellites (a fix of 8 satellites after 90 s, the first 3 after 20, on a test here). Stopped and started again at
 * every short session it never got there; kept on between them it does, and the next session has a fix at once.
 */
#define GNSS_LINGER_US          (60ull * 1000 * 1000)

#define GNSS_XTRA_MAX           (256 * 1024)            /* a file of them; those seen have 50 to 64 KB */
#define GNSS_XTRA_PART          1024u                   /* of one request, where the receiver names no smaller */
#define GNSS_XTRA_WAIT_US       (5ull * 1000 * 1000)    /* for the receiver's word on a part */

static LCK_GRP_DECLARE(gnss_lock_group, "darwin-gnss");
static LCK_MTX_DECLARE(gnss_lock, &gnss_lock_group);    /* over what the programs' calls and the two threads of the modem share */

static struct darwin_loc_client loc;
static bool loc_opened;
static struct darwin_loc_state gnss_seen;               /* the last that the receiver said; under the lock */
static volatile bool gnss_wanted;                       /* gpsd has a session */
static volatile uint64_t gnss_linger_until;             /* now_us(): the receiver is kept on until then */
static volatile bool gnss_poke;                         /* darwin_gnss_advance() is wanted now */
/* a receiver other than the modem's, where there is one (sys/board/loc.h; the GSI's: bsd/dev/gsi/gsi_gnss.c) */
static const struct darwin_gnss_source *gnss_source;

void
darwin_gnss_set_source(const struct darwin_gnss_source *source)
{
	gnss_source = source;
	printf("loc: the receiver is %s\n", source != NULL ? source->name : "the modem's");
}

/* help for the receiver: the latest of each kind, until it is sent; under the lock */
static struct gnss_help {
	struct darwin_gnss_hint hint;
	bool pending;
} gnss_position, gnss_time;

/* A file of predicted orbits on its way to the receiver. The first two under the lock, the rest the modem's thread's own. */
static struct {
	uint8_t *data;                                  /* NULL: none */
	uint32_t size;
	uint32_t part_size, parts, next;                /* the part to send next, 1 to parts; 0: none has been */
	uint32_t answers_before, refused_before;        /* the receiver's counts when the last one went ... */
	uint64_t sent_us;                               /* ... and when that was */
} xtra;
static bool xtra_asked;                                 /* the receiver has been asked what it has, since its service came */

static bool
gnss_there(void)
{
	return loc_opened && loc.connected;
}

static struct darwin_loc_state
gnss_look(void)
{
	struct darwin_loc_state state;

	lck_mtx_lock(&gnss_lock);
	state = gnss_seen;
	lck_mtx_unlock(&gnss_lock);
	return state;
}

/* The whole part of a float given as its bits, 0 for a negative one (the kernel uses no floating point). */
static uint32_t
gnss_whole(uint32_t bits)
{
	const int exponent = (int)((bits >> 23) & 0xff) - 127;
	const uint32_t mantissa = (bits & 0x7fffff) | 0x800000;

	if ((bits & 0x80000000u) != 0 || exponent < 0) {
		return 0;
	}
	if (exponent > 30) {
		return UINT32_MAX;
	}
	return exponent >= 23 ? mantissa << (exponent - 23) : mantissa >> (23 - exponent);
}

/* ---- what the receiver says, in the log ---------------------------------------------------------------------------------- */

/* `now' into `*told', and whether that is another than what has been said. */
#define GNSS_NEWS(told, now)    ((told) != (now) && (((told) = (now)), true))

static void
gnss_tell_state(const struct darwin_loc_state *state)
{
	static int32_t engine = -1, error, mode = -1, position = -1, time = -1;

	if (GNSS_NEWS(engine, state->engine)) {
		darwin_mpss_say("loc: the GNSS engine is %s\n", engine == 1 ? "ON" : engine == 2 ? "off" : "?");
	}
	if (GNSS_NEWS(error, state->last_error)) {
		darwin_mpss_say("loc: a request was refused: QMI error %d\n", error);
	}
	if (GNSS_NEWS(mode, state->mode_status)) {
		darwin_mpss_say("loc: standalone operation: %s (status %d)\n", mode == 0 ? "set" : "REFUSED", mode);
	}
	if (GNSS_NEWS(position, state->position_status)) {
		darwin_mpss_say("loc: the rough position: %s (status %d)\n", position == 0 ? "taken" : "REFUSED", position);
	}
	if (GNSS_NEWS(time, state->time_status)) {
		darwin_mpss_say("loc: the time: %s (status %d)\n", time == 0 ? "taken" : "REFUSED", time);
	}
}

/* The satellites: the first three reports, every thirtieth, and when the first is tracked or the last is lost. No places in the log. */
static void
gnss_tell_sky(const struct darwin_loc_state *state)
{
	static uint32_t reports;
	static bool tracking;
	const struct darwin_loc_sky *const k = &state->sky;

	if (state->sky_reports == reports || (state->sky_reports > 3 && state->sky_reports % 30 != 0 && (k->tracked != 0) == tracking)) {
		return;
	}
	reports = state->sky_reports;
	tracking = k->tracked != 0;
	darwin_mpss_say("loc: satellites %u: %u listed, %u heard, %u tracked, the strongest %u dB-Hz; heard by system: GPS %u, Galileo %u, "
	    "GLONASS %u, BeiDou %u, QZSS %u, SBAS %u (list of %u bytes)\n", reports, k->listed, k->heard, k->tracked, gnss_whole(k->best_snr),
	    k->by_system[1], k->by_system[2], k->by_system[5], k->by_system[6] + k->by_system[4], k->by_system[7], k->by_system[3],
	    state->sky_tlv_size);
}

/* The predicted orbits. True: it has said something of a part, and the next may go. */
static bool
gnss_tell_xtra(const struct darwin_loc_xtra *x)
{
	static uint32_t taken, part, servers, requests, hours;
	static int32_t part_status = -1, validity = -1;
	static uint64_t from;
	bool news = GNSS_NEWS(taken, x->parts_taken);

	news |= GNSS_NEWS(part, x->part_number);
	news |= GNSS_NEWS(part_status, x->part_status);
	if (x->validity_status != validity || x->valid_from != from || x->valid_hours != hours) {
		validity = x->validity_status;
		from = x->valid_from;
		hours = x->valid_hours;
		darwin_mpss_say("loc: XTRA the receiver has: from %llu (s since 1970) for %u hours (status %d)\n", from, hours, validity);
	}
	if (x->servers != servers || x->requests != requests) {
		servers = x->servers;
		requests = x->requests;
		darwin_mpss_say("loc: XTRA: %u server%s named, the first %s; files of %u bytes at most, parts of %u; asked for %u time%s\n",
		    servers, servers == 1 ? "" : "s", servers != 0 ? x->server[0] : "-", x->max_file, x->max_part, requests,
		    requests == 1 ? "" : "s");
	}
	return news;
}

/* The reports: the first five, every sixtieth, and the first with a position. */
static void
gnss_tell_report(const struct darwin_loc_state *state)
{
	static uint32_t reports;

	if (state->reports == reports || (state->reports > 5 && state->reports % 60 != 0 && !(state->fixes == 1 && state->fix.valid))) {
		return;
	}
	reports = state->reports;
	darwin_mpss_say("loc: position report %u: session status %u, %s, %u satellites, technology %#x (%u with a position)\n", reports,
	    state->fix.session_status, state->fix.valid ? "A POSITION" : "no position", state->fix.satellites, state->technology,
	    state->fixes);
}

/* From the link's thread, when what the receiver says has changed. */
static void
gnss_changed(__unused void *context, const struct darwin_loc_state *state)
{
	lck_mtx_lock(&gnss_lock);
	gnss_seen = *state;
	lck_mtx_unlock(&gnss_lock);
	gnss_tell_state(state);
	gnss_tell_sky(state);
	if (gnss_tell_xtra(&state->xtra)) {
		gnss_poke = true;
	}
	gnss_tell_report(state);
}

/* ---- the predicted orbits, a part at a time ------------------------------------------------------------------------------- */

/* The file is over, taken or not: another may come. */
static void
gnss_xtra_forget(void)
{
	lck_mtx_lock(&gnss_lock);
	if (xtra.data != NULL) {
		kfree_data(xtra.data, xtra.size);
	}
	xtra.data = NULL;
	xtra.size = xtra.next = 0;
	lck_mtx_unlock(&gnss_lock);
}

/* What has become of the part sent last: NULL, and *wait, until the receiver has said it; NULL and the next may go; or how it ended. */
static const char *
gnss_xtra_answer(const struct darwin_loc_state *s, bool *wait)
{
	*wait = false;
	/* (a word of its own on this part: what it said of the same part of a file before stands in the state until then) */
	if (s->xtra_answers != xtra.answers_before && s->xtra.part_number == xtra.next - 1) {
		return s->xtra.part_status != 0 ? "the receiver REFUSED a part" : xtra.next > xtra.parts ? "the receiver took every part" : NULL;
	}
	if (s->xtra.refused != xtra.refused_before) {
		return "the receiver REFUSED the request";
	}
	if (now_us() - xtra.sent_us > GNSS_XTRA_WAIT_US) {
		return "the receiver said NOTHING of a part";
	}
	*wait = true;
	return NULL;
}

static const char *
gnss_xtra_send(const struct darwin_loc_state *s)
{
	const uint32_t at = (xtra.next - 1) * xtra.part_size, size = MIN(xtra.size - at, xtra.part_size);

	xtra.answers_before = s->xtra_answers;
	xtra.refused_before = s->xtra.refused;
	xtra.sent_us = now_us();
	if (darwin_loc_client_xtra_part(&loc, xtra.size, (uint16_t)xtra.parts, (uint16_t)xtra.next, xtra.data + at, (uint16_t)size) != 0) {
		return "a part could not be sent";
	}
	xtra.next++;
	return NULL;
}

static void
gnss_xtra_advance(void)
{
	struct darwin_loc_state s;
	const struct darwin_loc_xtra *const x = &s.xtra;
	const char *end = NULL;
	bool have, wait = false;

	lck_mtx_lock(&gnss_lock);
	s = gnss_seen;
	have = xtra.data != NULL;
	lck_mtx_unlock(&gnss_lock);
	if (!xtra_asked) {
		xtra_asked = true;
		(void)darwin_loc_client_xtra_query(&loc);
	}
	if (!have) {
		return;
	}
	if (xtra.next != 0) {
		end = gnss_xtra_answer(&s, &wait);
		if (wait) {
			return;
		}
	} else {
		xtra.next = 1;
		xtra.part_size = x->max_part != 0 ? MIN(x->max_part, GNSS_XTRA_PART) : GNSS_XTRA_PART;
		xtra.parts = howmany(xtra.size, xtra.part_size);
		if (xtra.parts > UINT16_MAX) {
			end = "too many parts";
		}
	}
	if (end == NULL) {
		end = gnss_xtra_send(&s);
	}
	if (end != NULL) {
		darwin_mpss_say("loc: XTRA of %u bytes in %u parts of %u: %s (part %u, status %d; QMI error %d)\n", xtra.size, xtra.parts,
		    xtra.part_size, end, x->part_number, x->part_status, x->refused_error);
		gnss_xtra_forget();
		(void)darwin_loc_client_xtra_query(&loc);       /* what the receiver has now */
	}
}

/* ---- the modem's thread ---------------------------------------------------------------------------------------------------- */

/* The latest help of a kind, once. */
static bool
gnss_help_take(struct gnss_help *help, struct darwin_gnss_hint *hint)
{
	bool pending;

	lck_mtx_lock(&gnss_lock);
	pending = help->pending;
	*hint = help->hint;
	help->pending = false;
	lck_mtx_unlock(&gnss_lock);
	return pending;
}

void
darwin_gnss_advance(void)
{
	struct darwin_gnss_hint hint;
	bool wanted;
	int error;

	if (!gnss_there()) {
		xtra_asked = false;
		return;
	}
	gnss_xtra_advance();
	if (gnss_help_take(&gnss_time, &hint)) {
		error = darwin_loc_client_hint(&loc, &hint);
		darwin_mpss_say("loc: the time is given to the receiver (to %u ms): %s\n", hint.unc_ms, error == 0 ? "sent" : "NOT SENT");
	}
	if (gnss_help_take(&gnss_position, &hint)) {
		/* (no coordinates in the log) */
		error = darwin_loc_client_hint(&loc, &hint);
		darwin_mpss_say("loc: a rough position is given to the receiver (from %s, to %u m): %s\n",
		    hint.source == DARWIN_GNSS_HINT_FROM_WIFI ? "Wi-Fi" : "elsewhere", gnss_whole(hint.hacc), error == 0 ? "sent" : "NOT SENT");
	}
	wanted = gnss_wanted || now_us() < gnss_linger_until;
	if (wanted && !loc.running) {
		error = darwin_loc_client_start(&loc);
		darwin_mpss_say("loc: a session is asked for: %s\n", error == 0 ? "started" : "the request could not be sent");
	} else if (!wanted && loc.running) {
		(void)darwin_loc_client_stop(&loc);
		darwin_mpss_say("loc: the session is stopped\n");
	}
}

bool
darwin_gnss_hurry(void)
{
	return gnss_poke && __atomic_exchange_n(&gnss_poke, false, __ATOMIC_SEQ_CST);
}

bool
darwin_gnss_start(struct darwin_qrtr_router *router)
{
	if (!loc_opened) {
		if (darwin_loc_client_open(&loc, &router->ops, gnss_changed, NULL) != 0) {
			return false;
		}
		lck_mtx_lock(&gnss_lock);
		gnss_seen = loc.state;          /* (nothing said yet, which is not the same as all zeroes: a status of 0 is a success) */
		lck_mtx_unlock(&gnss_lock);
		loc_opened = true;
	}
	return loc_opened;
}

void
darwin_gnss_stop(void)
{
	if (!loc_opened) {
		return;
	}
	if (loc.running) {
		(void)darwin_loc_client_stop(&loc);
	}
	loc_opened = false;                     /* (first: a program's call from here on finds no receiver) */
	darwin_loc_client_close(&loc);
	gnss_xtra_forget();
	xtra_asked = false;
}

/* ---- the programs -------------------------------------------------------------------------------------------------------------- */

SYSCTL_DECL(_kern_darwin);

static int
sysctl_gnss SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	struct darwin_gnss_fix fix;

	if (gnss_source != NULL) {
		int error;

		bzero(&fix, sizeof(fix));
		if ((error = gnss_source->fix(&fix)) != 0) {
			return error;
		}
		fix.version = 2;
		return SYSCTL_OUT(req, &fix, sizeof(fix));
	}
	if (!gnss_there()) {
		return ENODEV;
	}
	fix = gnss_look().fix;
	fix.version = 2;
	return SYSCTL_OUT(req, &fix, sizeof(fix));
}

static int
sysctl_gnss_run SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	int value = gnss_wanted, error;

	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (gnss_wanted && value == 0) {
		gnss_linger_until = now_us() + GNSS_LINGER_US;
	}
	gnss_wanted = value != 0;
	gnss_poke = true;
	if (gnss_source != NULL) {
		gnss_source->run(value != 0);
	}
	return 0;
}

static int
sysctl_gnss_inject SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	struct darwin_gnss_hint hint;
	struct gnss_help *help;
	int error;

	if (req->newptr == USER_ADDR_NULL || req->newlen != sizeof(hint)) {
		return EINVAL;
	}
	error = SYSCTL_IN(req, &hint, sizeof(hint));
	if (error != 0) {
		return error;
	}
	help = hint.kind == DARWIN_GNSS_HINT_POSITION ? &gnss_position : hint.kind == DARWIN_GNSS_HINT_TIME ? &gnss_time : NULL;
	if (hint.version != 1 || help == NULL) {
		return EINVAL;
	}
	if (gnss_source != NULL) {
		if (hint.kind == DARWIN_GNSS_HINT_POSITION && gnss_source->hint != NULL) {
			gnss_source->hint(&hint);
		}
		return 0;
	}
	lck_mtx_lock(&gnss_lock);
	help->hint = hint;
	help->pending = true;
	lck_mtx_unlock(&gnss_lock);
	gnss_poke = true;
	return 0;
}

static int
sysctl_gnss_state SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const struct darwin_loc_state s = gnss_look();
	char line[640];
	int length;

	/* (scnprintf(): what it returns is what is in the line; snprintf()'s is what would have been, and would have gone out past its end) */
	length = scnprintf(line, sizeof(line), "service %s, session %s (wanted %d), engine %d, reports %u, with a position %u, last: "
	    "status %u, %u satellites, technology %#x, valid %u; last error %d; sky %u: %u listed, %u heard, %u tracked, best %u dB-Hz; "
	    "mode %d, position given %u (status %d), time given %u (status %d)", gnss_there() ? "there" : "not there",
	    loc.running ? "running" : "stopped", gnss_wanted, s.engine, s.reports, s.fixes, s.fix.session_status, s.fix.satellites,
	    s.technology, s.fix.valid, s.last_error, s.sky_reports, s.sky.listed, s.sky.heard, s.sky.tracked, gnss_whole(s.sky.best_snr),
	    s.mode_status, s.positions_given, s.position_status, s.times_given, s.time_status);
	return SYSCTL_OUT(req, line, (size_t)length + 1);
}

static int
sysctl_gnss_xtra SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const size_t size = req->newlen;
	uint8_t *data;
	int error;

	if (req->newptr == USER_ADDR_NULL) {
		return EINVAL;
	}
	if (!gnss_there()) {
		return ENODEV;
	}
	if (size == 0 || size > GNSS_XTRA_MAX) {
		return EINVAL;
	}
	data = kalloc_data(size, Z_WAITOK);
	if (data == NULL) {
		return ENOMEM;
	}
	error = SYSCTL_IN(req, data, size);
	if (error == 0) {
		lck_mtx_lock(&gnss_lock);
		if (!loc_opened) {
			error = ENODEV;         /* (the modem was stopped while the file came in) */
		} else if (xtra.data != NULL) {
			error = EBUSY;
		} else {
			xtra.data = data;
			xtra.size = (uint32_t)size;
			data = NULL;
		}
		lck_mtx_unlock(&gnss_lock);
	}
	if (data != NULL) {
		kfree_data(data, size);
	}
	gnss_poke |= error == 0;
	return error;
}

static int
sysctl_gnss_xtra_info SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	struct darwin_loc_xtra x;

	if (!gnss_there()) {
		return ENODEV;
	}
	x = gnss_look().xtra;
	return SYSCTL_OUT(req, &x, sizeof(x));
}

SYSCTL_PROC(_kern_darwin, OID_AUTO, gnss, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    sysctl_gnss, "S,darwin_gnss_fix", "the modem's last GNSS position report (struct darwin_gnss_fix, version 2)");
SYSCTL_PROC(_kern_darwin, OID_AUTO, gnss_run, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    sysctl_gnss_run, "I", "1: a GNSS session is wanted (gpsd's device writes it)");
SYSCTL_PROC(_kern_darwin, OID_AUTO, gnss_inject, CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    sysctl_gnss_inject, "S,darwin_gnss_hint", "help for the receiver: a rough position or the time (struct darwin_gnss_hint, version 1)");
SYSCTL_PROC(_kern_darwin, OID_AUTO, gnss_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sysctl_gnss_state, "A", "the modem's location service, its session and its reports");
SYSCTL_PROC(_kern_darwin, OID_AUTO, gnss_xtra, CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_LOCKED, NULL, 0,
    sysctl_gnss_xtra, "S", "an XTRA file (Qualcomm's predicted orbits) for the receiver");
SYSCTL_PROC(_kern_darwin, OID_AUTO, gnss_xtra_info, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    sysctl_gnss_xtra_info, "S,darwin_loc_xtra", "what the receiver says of XTRA (struct darwin_loc_xtra, version 1)");

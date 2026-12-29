/*
 * The phone's sensors, from Qualcomm's sensor hub (SSC, "Snapdragon Sensor Core"): boot-arg sensors=1, with the
 * audio DSP up (adsp=1), on whose router the hub is QMI service 400. The hub knows them once its sensors' domain has
 * read its registry from us (bsd/dev/board/soc/fastrpc.c).
 *
 * On this phone (redwood) the accelerometer and gyroscope (Bosch BMI3x0), the magnetometer and the rest hang on a bus
 * of the DSP's own; the application processor reaches them only through the hub, as Android does (sensors.ssc.so).
 * The hub speaks QMI with one request and two indications (libqmi's description of the service: data/
 * qmi-service-ssc.json):
 *   Control 0x20      in:  0x01 the request, bytes with a 16-bit count; 0x10 the report type (1: large)
 *                     out: the result (0x02), the client id (0x10), the hub's answer (0x11)
 *   Report 0x21/0x22  0x01 the client id; 0x02 the events, bytes with a 16-bit count
 * and what travels in those bytes is protobuf (proto2) of the hub's own (the shapes as the open libssc has them,
 * data/ssc-*.proto, under its names):
 *   request   1 the sensor's id {1 low, 2 high: fixed64}, 2 the message id (fixed32), 3 who asks {1 processor:
 *             1 = the application processor, 2 suspend mode: 0 = wake it}, 4 the body {2 the message's own bytes}
 *   events    1 the sensor's id, 2 each event {1 message id (fixed32), 2 the hub's time (fixed64), 3 its bytes}
 * A sensor is found by its data type ("accel", "gyro", "mag") from the hub's lookup sensor, whose id is fixed
 * (0xabab...ab twice): message 512 {1 the type, 2 updates: no, 3 the default one only: yes}, answered by event 768
 * {1 the type, 2 the ids}. Its attributes: message 1, answered by event 128 {1 each: {1 id, 2 values {1 each: {2 a
 * string, 3 a float, 4 an integer, 5 a boolean}}}}. A stream: message 513 {1 the rate, Hz, float}, answered by event
 * 768 {1 the rate it runs at, 5 the mode} and then event 1025 for every sample {1 each value (float), 2 accuracy}.
 * A sensor that reports on change (the light sensor, the proximity sensor: their attribute 16, stream type, is 1) is
 * started by message 514 with no body; the proximity sensor's events are 769 {1 near (1) or far (0), 2 its raw
 * reading}, or on Xiaomi's phones 1025 {1 bytes: floats, the first 1.0 near and 0.0 far, the second its reading}.
 * Message 10 stops what this client asked of a sensor.
 *
 * Nothing here is in floating point (the kernel is built without it): rates go out as their IEEE bits, values are
 * kept as their bits (sys/board/motion.h), and printed through integers.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/board/display.h>
#include <sys/board/motion.h>
#include <sys/board/qrtr.h>

#include "kernel.h"
#include "log.h"
#include "time.h"

/* the panel's automatic brightness (bsd/dev/board/video/backlight.c): the light sensor's every reading goes there */

#define QMI_SSC                 400u
#define SSC_CONTROL             0x20u
#define SSC_REPORT_SMALL        0x21u
#define SSC_REPORT_LARGE        0x22u

#define SSC_LOOKUP_ID           0xababababababababull   /* the lookup sensor's id, low and high alike */
#define MSG_ATTRIBUTES          1u
#define MSG_LOOKUP              512u
#define MSG_STREAM              513u
#define MSG_DISABLE             10u
#define MSG_ON_CHANGE           514u
#define EVENT_ATTRIBUTES        128u
#define EVENT_LOOKUP            768u            /* from the lookup sensor */
#define EVENT_CONFIG            768u            /* from a sensor: the stream as it runs */
#define EVENT_SAMPLE            1025u
#define EVENT_PROXIMITY         769u

#define RATE_50_HZ              0x42480000u     /* 50.0f */

static LCK_GRP_DECLARE(ssc_lock_group, "darwin-ssc");
static LCK_MTX_DECLARE(ssc_lock, &ssc_lock_group);       /* what the receive side writes and the rest reads */

static const struct {
	const char *type;               /* the hub's data type */
	const char *name;               /* ours, for the log */
	bool on_change;                 /* reports when its value changes (514), not at a rate (513) */
} kinds[DARWIN_MOTION_SENSORS] = {
	[DARWIN_MOTION_ACCEL] = { "accel", "accelerometer", false },
	[DARWIN_MOTION_GYRO] = { "gyro", "gyroscope", false },
	[DARWIN_MOTION_MAG] = { "mag", "magnetometer", false },
	[DARWIN_MOTION_LIGHT] = { "ambient_light", "light sensor", true },
	[DARWIN_MOTION_PROXIMITY] = { "proximity", "proximity sensor", true },
	[DARWIN_MOTION_STEPS] = { "pedometer", "step counter", true },
	[DARWIN_MOTION_PICKUP] = { "pickup", "pick-up gesture", true },
};

/* what streams: the sensors' users say (kern.darwin.sensors_wanted); the orientation and the brightness at the start */
static volatile uint32_t wanted = 1u << DARWIN_MOTION_ACCEL | 1u << DARWIN_MOTION_LIGHT | 1u << DARWIN_MOTION_STEPS |
    1u << DARWIN_MOTION_PICKUP;
static uint32_t active;                 /* what streams now (follow_wanted()); a single-shot sensor's bit is cleared when it fires */
static uint32_t single_shot;            /* the sensors whose stream type (attribute 16) is 2: one event, then off */

static struct {
	const struct darwin_qrtr_ops *transport;
	struct darwin_qrtr_port *port;
	uint32_t node, peer;            /* the hub's node and port; peer 0: not there */
	uint16_t transaction;
	volatile bool wanted, runs;
	uint32_t answers, refusals, reports, events, bad;
	struct {
		uint64_t low, high;
		bool found;             /* its id is known */
		uint32_t lookups;       /* answers to its lookup */
		bool told;              /* its attributes were said */
		uint32_t raw_said;      /* its unknown events said in full so far */
		char name[40], vendor[40];
	} sensor[DARWIN_MOTION_SENSORS];
	struct darwin_motion motion;
	struct darwin_motion_ring ring;
} ssc;

static void say_raw(unsigned s, uint32_t message, const uint8_t *data, size_t length);

static uint32_t ring_waiters;           /* readers waiting in kern.darwin.motion_wait (with ssc_lock) */

/* A sample into the latest and into the ring, and whoever waits for one woken. With ssc_lock held. */
static uint32_t
keep_sample(unsigned s, uint64_t hub_time, const uint32_t v[3], int32_t accuracy)
{
	uint32_t count = ++ssc.motion.sample[s].count, at = (count - 1) % DARWIN_MOTION_RING;
	uint64_t now = mach_absolute_time();

	ssc.motion.sample[s].time = now;
	ssc.motion.sample[s].hub_time = hub_time;
	memcpy(ssc.motion.sample[s].v, v, sizeof(ssc.motion.sample[s].v));
	ssc.motion.sample[s].accuracy = accuracy;
	ssc.ring.count[s] = count;
	ssc.ring.sample[s][at].time = now;
	memcpy(ssc.ring.sample[s][at].v, v, sizeof(ssc.ring.sample[s][at].v));
	ssc.ring.sample[s][at].accuracy = accuracy;
	if (ring_waiters != 0) {
		thread_wakeup(&ssc.ring);
	}
	return count;
}

/* A line to the loader's log (what the run's log keeps) and to the kernel's own. */
DARWIN_DEFINE_LOG(tell, DARWIN_LOG_BOTH)

static long long
magnitude(long long v)
{
	return v < 0 ? -v : v;
}

/* A float's bits as thousandths, through integers: what printf can say (|value| below 2^31 / 1000). */
static long long
milli(uint32_t bits)
{
	int exponent = (int)((bits >> 23) & 0xff) - 127;
	uint64_t mantissa = (bits & 0x7fffff) | 0x800000;
	long long value;

	if (((bits >> 23) & 0xff) == 0) {
		return 0;
	}
	if (exponent > 30) {
		value = 2147483647;
	} else {
		/* value = mantissa * 2^(exponent - 23); times 1000 */
		int shift = exponent - 23;

		value = (long long)(shift >= 0 ? (mantissa * 1000) << shift : (mantissa * 1000) >> -shift);
	}
	return (bits & 0x80000000u) ? -value : value;
}

static const char *
sign_of(long long v)
{
	return v < 0 ? "-" : "";
}

#define MILLI(bits) sign_of(milli(bits)), (magnitude(milli(bits)) / 1000), (int)(magnitude(milli(bits)) % 1000)

/* ---- protobuf, as much of it as the hub's messages use ------------------------------------------------- */

struct pb {
	uint8_t *at;
	size_t room, length;
	bool overflow;
};

static void
pb_byte(struct pb *p, uint8_t b)
{
	if (p->length < p->room) {
		p->at[p->length++] = b;
	} else {
		p->overflow = true;
	}
}

static void
pb_varint(struct pb *p, uint64_t v)
{
	do {
		pb_byte(p, (uint8_t)((v & 0x7f) | (v > 0x7f ? 0x80 : 0)));
		v >>= 7;
	} while (v != 0);
}

static void
pb_tag(struct pb *p, unsigned field, unsigned wire)
{
	pb_varint(p, (uint64_t)field << 3 | wire);
}

static void
pb_fixed(struct pb *p, unsigned field, uint64_t v, unsigned bytes)
{
	pb_tag(p, field, bytes == 8 ? 1 : 5);
	for (unsigned i = 0; i < bytes; i++) {
		pb_byte(p, (uint8_t)(v >> (8 * i)));
	}
}

static void
pb_bytes(struct pb *p, unsigned field, const void *data, size_t n)
{
	pb_tag(p, field, 2);
	pb_varint(p, n);
	for (size_t i = 0; i < n; i++) {
		pb_byte(p, ((const uint8_t *)data)[i]);
	}
}

struct pr {
	const uint8_t *at, *end;
};

static bool
pr_varint(struct pr *r, uint64_t *v)
{
	*v = 0;
	for (unsigned shift = 0; shift < 64 && r->at < r->end; shift += 7) {
		uint8_t b = *r->at++;

		*v |= (uint64_t)(b & 0x7f) << shift;
		if ((b & 0x80) == 0) {
			return true;
		}
	}
	return false;
}

/* The next field: its number and wire type, and its value (0, 1, 5) or its bytes (2). False at the end, or if broken. */
static bool
pr_field(struct pr *r, unsigned *field, unsigned *wire, uint64_t *value, const uint8_t **data, size_t *length)
{
	uint64_t key;

	if (r->at >= r->end || !pr_varint(r, &key)) {
		return false;
	}
	*field = (unsigned)(key >> 3);
	*wire = (unsigned)(key & 7);
	*value = 0;
	*data = NULL;
	*length = 0;
	switch (*wire) {
	case 0:
		return pr_varint(r, value);
	case 1:
	case 5: {
		unsigned bytes = *wire == 1 ? 8 : 4;

		if ((size_t)(r->end - r->at) < bytes) {
			return false;
		}
		for (unsigned i = 0; i < bytes; i++) {
			*value |= (uint64_t)r->at[i] << (8 * i);
		}
		r->at += bytes;
		return true;
	}
	case 2:
		if (!pr_varint(r, value) || *value > (uint64_t)(r->end - r->at)) {
			return false;
		}
		*data = r->at;
		*length = (size_t)*value;
		r->at += *length;
		return true;
	default:
		return false;
	}
}

/* An id message {1 low, 2 high}. */
static bool
pr_id(const uint8_t *data, size_t length, uint64_t *low, uint64_t *high)
{
	struct pr r = { data, data + length };
	unsigned field, wire;
	uint64_t value;
	const uint8_t *bytes;
	size_t n;
	unsigned seen = 0;

	while (pr_field(&r, &field, &wire, &value, &bytes, &n)) {
		if (field == 1 && wire == 1) {
			*low = value;
			seen |= 1;
		} else if (field == 2 && wire == 1) {
			*high = value;
			seen |= 2;
		}
	}
	return seen == 3;
}

/* ---- requests ------------------------------------------------------------------------------------------ */

/* One request to the hub: message MESSAGE to the sensor (LOW, HIGH), with BODY's bytes as its own. */
static int
ssc_request(uint64_t low, uint64_t high, uint32_t message, const uint8_t *body, size_t body_length)
{
	uint8_t id[24], who[8], wrapped[96], request[192], frame[224];
	struct pb pid = { id, sizeof(id), 0, false }, pwho = { who, sizeof(who), 0, false };
	struct pb pwrapped = { wrapped, sizeof(wrapped), 0, false }, preq = { request, sizeof(request), 0, false };
	size_t n;

	if (ssc.peer == 0) {
		return ENXIO;
	}
	pb_fixed(&pid, 1, low, 8);
	pb_fixed(&pid, 2, high, 8);
	pb_tag(&pwho, 1, 0);
	pb_varint(&pwho, 1);                    /* the application processor */
	pb_tag(&pwho, 2, 0);
	pb_varint(&pwho, 0);                    /* wake it for these */
	if (body_length != 0) {
		pb_bytes(&pwrapped, 2, body, body_length);
	}
	pb_bytes(&preq, 1, id, pid.length);
	pb_fixed(&preq, 2, message, 4);
	pb_bytes(&preq, 3, who, pwho.length);
	pb_bytes(&preq, 4, wrapped, pwrapped.length);
	if (pid.overflow || pwho.overflow || pwrapped.overflow || preq.overflow) {
		return EMSGSIZE;
	}
	/* the QMI frame: header (request, transaction, message, length), the request's bytes (TLV 0x01: a 16-bit count
	 * and the bytes), the report type (TLV 0x10: large) */
	n = 7;
	frame[n++] = 0x01;
	frame[n++] = (uint8_t)(preq.length + 2);
	frame[n++] = (uint8_t)((preq.length + 2) >> 8);
	frame[n++] = (uint8_t)preq.length;
	frame[n++] = (uint8_t)(preq.length >> 8);
	memcpy(frame + n, request, preq.length);
	n += preq.length;
	frame[n++] = 0x10;
	frame[n++] = 1;
	frame[n++] = 0;
	frame[n++] = 1;
	ssc.transaction = ssc.transaction == 0xffff ? 1 : ssc.transaction + 1;
	frame[0] = 0;
	frame[1] = (uint8_t)ssc.transaction;
	frame[2] = (uint8_t)(ssc.transaction >> 8);
	frame[3] = (uint8_t)SSC_CONTROL;
	frame[4] = 0;
	frame[5] = (uint8_t)(n - 7);
	frame[6] = (uint8_t)((n - 7) >> 8);
	return ssc.transport->send(ssc.port, ssc.node, ssc.peer, frame, n);
}

/* The lookup of data type TYPE: the default sensor of it; UPDATES: the hub tells again when that changes. */
static int
ask_lookup(const char *type, bool updates)
{
	uint8_t body[48];
	struct pb p = { body, sizeof(body), 0, false };

	pb_bytes(&p, 1, type, strlen(type));
	pb_tag(&p, 2, 0);
	pb_varint(&p, updates ? 1 : 0);
	pb_tag(&p, 3, 0);
	pb_varint(&p, 1);                       /* the default one only */
	return p.overflow ? EMSGSIZE : ssc_request(SSC_LOOKUP_ID, SSC_LOOKUP_ID, MSG_LOOKUP, body, p.length);
}

static int
ask_attributes(unsigned s)
{
	uint8_t body[4];
	struct pb p = { body, sizeof(body), 0, false };

	pb_tag(&p, 2, 0);
	pb_varint(&p, 0);                       /* no updates */
	return ssc_request(ssc.sensor[s].low, ssc.sensor[s].high, MSG_ATTRIBUTES, body, p.length);
}

static int
ask_stream(unsigned s, uint32_t rate_bits)
{
	uint8_t body[8];
	struct pb p = { body, sizeof(body), 0, false };

	if (kinds[s].on_change) {
		return ssc_request(ssc.sensor[s].low, ssc.sensor[s].high, MSG_ON_CHANGE, NULL, 0);
	}
	pb_fixed(&p, 1, rate_bits, 4);
	return ssc_request(ssc.sensor[s].low, ssc.sensor[s].high, MSG_STREAM, body, p.length);
}

/* ---- what the hub sends -------------------------------------------------------------------------------- */

/* Which of ours the id is, or -1. */
static int
sensor_of(uint64_t low, uint64_t high)
{
	for (unsigned s = 0; s < DARWIN_MOTION_SENSORS; s++) {
		if (ssc.sensor[s].found && ssc.sensor[s].low == low && ssc.sensor[s].high == high) {
			return (int)s;
		}
	}
	return -1;
}

/* The lookup's answer {1 the type, 2 the ids}: the first id is the type's sensor. */
static void
lookup_event(const uint8_t *data, size_t length)
{
	struct pr r = { data, data + length };
	unsigned field, wire;
	uint64_t value, low = 0, high = 0;
	const uint8_t *bytes, *type = NULL;
	size_t n, type_length = 0;
	unsigned ids = 0;

	while (pr_field(&r, &field, &wire, &value, &bytes, &n)) {
		if (field == 1 && wire == 2) {
			type = bytes;
			type_length = n;
		} else if (field == 2 && wire == 2 && ids++ == 0) {
			pr_id(bytes, n, &low, &high);
		}
	}
	{
		/* (every answer said once per type and count: the probes of other types as well as ours) */
		static struct { char type[24]; unsigned ids; } said[16];
		char name[24];
		size_t k = type_length < sizeof(name) - 1 ? type_length : sizeof(name) - 1;
		bool known = false;

		memcpy(name, type != NULL ? (const char *)type : "", type != NULL ? k : 0);
		name[type != NULL ? k : 0] = 0;
		for (unsigned i = 0; i < 16; i++) {
			if (said[i].type[0] != 0 && strcmp(said[i].type, name) == 0) {
				known = said[i].ids == ids;
				said[i].ids = ids;
				break;
			}
			if (said[i].type[0] == 0) {
				strlcpy(said[i].type, name, sizeof(said[i].type));
				said[i].ids = ids;
				break;
			}
		}
		if (!known) {
			tell("ssc: lookup \"%s\": %u sensor(s)%s\n", name, ids, ids ? "" : " (none)");
		}
	}
	for (unsigned s = 0; s < DARWIN_MOTION_SENSORS && type != NULL; s++) {
		if (strlen(kinds[s].type) == type_length && memcmp(kinds[s].type, type, type_length) == 0) {
			ssc.sensor[s].lookups++;
			if (ids != 0 && !ssc.sensor[s].found) {
				ssc.sensor[s].low = low;
				ssc.sensor[s].high = high;
				ssc.sensor[s].found = true;
			}
			if (ids != 0) {
				tell("ssc: the hub's %s (\"%s\"): id %#llx %#llx\n", kinds[s].name, kinds[s].type, low, high);
			}
		}
	}
}

/* A string attribute's text into TO (NAME and VENDOR are wanted for the log). */
static void
attribute_string(const uint8_t *values, size_t length, char *to, size_t room)
{
	struct pr r = { values, values + length };
	unsigned field, wire;
	uint64_t value;
	const uint8_t *bytes;
	size_t n;

	while (pr_field(&r, &field, &wire, &value, &bytes, &n)) {
		if (field == 1 && wire == 2) {
			struct pr v = { bytes, bytes + n };
			unsigned f, w;
			uint64_t x;
			const uint8_t *b;
			size_t m;

			while (pr_field(&v, &f, &w, &x, &b, &m)) {
				if (f == 2 && w == 2) {
					size_t k = m < room - 1 ? m : room - 1;

					memcpy(to, b, k);
					to[k] = 0;
					return;
				}
			}
		}
	}
}

/* Attributes {1 each: {1 id, 2 values}}: the name and the vendor, said once. */
static void
attributes_event(unsigned s, const uint8_t *data, size_t length)
{
	struct pr r = { data, data + length };
	unsigned field, wire;
	uint64_t value;
	const uint8_t *bytes;
	size_t n, count = 0;

	while (pr_field(&r, &field, &wire, &value, &bytes, &n)) {
		struct pr a;
		unsigned f, w;
		uint64_t x, id = ~0ull;
		const uint8_t *b, *values = NULL;
		size_t m, values_length = 0;

		if (field != 1 || wire != 2) {
			continue;
		}
		count++;
		a = (struct pr){ bytes, bytes + n };
		while (pr_field(&a, &f, &w, &x, &b, &m)) {
			if (f == 1 && w == 0) {
				id = x;
			} else if (f == 2 && w == 2) {
				values = b;
				values_length = m;
			}
		}
		if (id == 16 && values != NULL) {
			/* the stream type: 0 at a rate, 1 on change, 2 one event and off (a gesture) */
			struct pr v = { values, values + values_length };
			unsigned f2, w2;
			uint64_t x2;
			const uint8_t *b2;
			size_t m2;

			while (pr_field(&v, &f2, &w2, &x2, &b2, &m2)) {
				if (f2 == 1 && w2 == 2) {
					struct pr e = { b2, b2 + m2 };
					unsigned f3, w3;
					uint64_t x3;
					const uint8_t *b3;
					size_t m3;

					while (pr_field(&e, &f3, &w3, &x3, &b3, &m3)) {
						if (f3 == 4 && w3 == 1) {
							single_shot = x3 == 2 ? single_shot | 1u << s : single_shot & ~(1u << s);
						}
					}
				}
			}
		}
		if (id == 0 && values != NULL) {
			attribute_string(values, values_length, ssc.sensor[s].name, sizeof(ssc.sensor[s].name));
		} else if (id == 1 && values != NULL) {
			attribute_string(values, values_length, ssc.sensor[s].vendor, sizeof(ssc.sensor[s].vendor));
		}
	}
	if (!ssc.sensor[s].told) {
		ssc.sensor[s].told = true;
		tell("ssc: the %s is \"%s\" of \"%s\" (%zu attributes)\n", kinds[s].name, ssc.sensor[s].name, ssc.sensor[s].vendor, count);
	}
}

/* The stream as it runs {1 the rate, 5 the mode}. */
static void
config_event(unsigned s, const uint8_t *data, size_t length)
{
	struct pr r = { data, data + length };
	unsigned field, wire;
	uint64_t value;
	const uint8_t *bytes;
	size_t n;
	char mode[24] = "";

	while (pr_field(&r, &field, &wire, &value, &bytes, &n)) {
		if (field == 1 && wire == 5) {
			lck_mtx_lock(&ssc_lock);
			ssc.motion.rate[s] = (uint32_t)value;
			ssc.motion.streaming |= 1u << s;
			lck_mtx_unlock(&ssc_lock);
		} else if (field == 5 && wire == 2) {
			size_t k = n < sizeof(mode) - 1 ? n : sizeof(mode) - 1;

			memcpy(mode, bytes, k);
			mode[k] = 0;
		}
	}
	tell("ssc: the %s streams at %s%lld.%03d Hz%s%s\n", kinds[s].name, MILLI(ssc.motion.rate[s]), mode[0] ? ", mode " : "", mode);
}

/* A sample {1 each value: a float, one by one or packed; 2 accuracy}. */
static void
sample_event(unsigned s, uint64_t hub_time, const uint8_t *data, size_t length)
{
	struct pr r = { data, data + length };
	unsigned field, wire, k = 0;
	uint64_t value;
	const uint8_t *bytes;
	size_t n;
	uint32_t v[3] = { 0, 0, 0 };
	int32_t accuracy = -1;
	uint32_t count;

	while (pr_field(&r, &field, &wire, &value, &bytes, &n)) {
		if (field == 1 && wire == 5 && k < 3) {
			v[k++] = (uint32_t)value;
		} else if (field == 1 && wire == 2) {
			for (size_t i = 0; i + 4 <= n && k < 3; i += 4) {
				v[k++] = (uint32_t)bytes[i] | (uint32_t)bytes[i + 1] << 8 | (uint32_t)bytes[i + 2] << 16 | (uint32_t)bytes[i + 3] << 24;
			}
		} else if (field == 2 && wire == 0) {
			accuracy = (int32_t)value;
		}
	}
	if (s == DARWIN_MOTION_PROXIMITY && k >= 2) {
		/* (Xiaomi's: the event's bytes are floats, near as 1.0, then its reading: kept as whole numbers) */
		v[0] = milli(v[0]) >= 500 ? 1 : 0;
		v[1] = (uint32_t)(milli(v[1]) / 1000);
	} else if (k < (s == DARWIN_MOTION_LIGHT || s == DARWIN_MOTION_STEPS ? 1u : 3u)) {
		say_raw(s, EVENT_SAMPLE, data, length);
		ssc.bad++;
		return;
	}
	lck_mtx_lock(&ssc_lock);
	count = keep_sample(s, hub_time, v, accuracy);
	lck_mtx_unlock(&ssc_lock);
	if (s == DARWIN_MOTION_LIGHT) {
		long long millilux = milli(v[0]);

		darwin_als_report(millilux < 0 ? 0 : millilux > 0xffffffffll ? 0xffffffffu : (uint32_t)millilux, "stk3a5x");
	}
	if (count <= 2 && s == DARWIN_MOTION_PROXIMITY) {
		tell("ssc: proximity %u: %s (reading %u)\n", count, v[0] ? "near" : "far", v[1]);
	} else if (count <= 2) {
		tell("ssc: %s sample %u: %s%lld.%03d %s%lld.%03d %s%lld.%03d, accuracy %d (hub time %llu, ours %llu)\n", kinds[s].name, count,
		    MILLI(v[0]), MILLI(v[1]), MILLI(v[2]), accuracy, hub_time, mach_absolute_time());
	}
}

/* An event said in full, the first few of each sensor's that are not understood (to learn them). */
static void
say_raw(unsigned s, uint32_t message, const uint8_t *data, size_t length)
{
	char hex[3 * 48 + 1];
	size_t n = 0;

	if (ssc.sensor[s].raw_said++ >= 4) {
		return;
	}
	for (size_t i = 0; i < length && i < 48; i++) {
		n += (size_t)snprintf(hex + n, sizeof(hex) - n, "%02x ", data[i]);
	}
	hex[n] = 0;
	tell("ssc: the %s's event %u, %zu bytes: %s\n", kinds[s].name, message, length, hex);
}

/* A gesture's event (the pick-up): one more of them; a single-shot sensor is started again by follow_wanted(). */
static void
gesture_event(unsigned s, uint32_t message, uint64_t hub_time, const uint8_t *data, size_t length)
{
	uint32_t v[3] = { message, 0, 0 }, count;

	say_raw(s, message, data, length);
	lck_mtx_lock(&ssc_lock);
	count = keep_sample(s, hub_time, v, 3);
	if (single_shot & 1u << s) {
		active &= ~(1u << s);
	}
	lck_mtx_unlock(&ssc_lock);
	if (count <= 8) {
		tell("ssc: the %s fired (%u)\n", kinds[s].name, count);
	}
}

/* The proximity sensor's own event {1 near (1) or far (0), 2 its raw reading}. */
static void
proximity_event(uint64_t hub_time, const uint8_t *data, size_t length)
{
	struct pr r = { data, data + length };
	unsigned field, wire;
	uint64_t value;
	const uint8_t *bytes;
	size_t n;
	uint32_t near = 0, raw = 0, count;

	while (pr_field(&r, &field, &wire, &value, &bytes, &n)) {
		if (field == 1 && wire == 0) {
			near = value == 1;
		} else if (field == 2 && wire == 0) {
			raw = (uint32_t)value;
		}
	}
	{
		uint32_t v[3] = { near, raw, 0 };

		lck_mtx_lock(&ssc_lock);
		count = keep_sample(DARWIN_MOTION_PROXIMITY, hub_time, v, 3);
		lck_mtx_unlock(&ssc_lock);
	}
	if (count <= 4) {
		tell("ssc: proximity %u: %s (reading %u)\n", count, near ? "near" : "far", raw);
	}
}

/* The events of one report {1 the sensor's id, 2 each event {1 message, 2 time, 3 bytes}}. */
static void
report(const uint8_t *data, size_t length)
{
	struct pr r = { data, data + length };
	unsigned field, wire;
	uint64_t value, low = 0, high = 0;
	const uint8_t *bytes;
	size_t n;
	bool have_id = false;

	ssc.reports++;
	while (pr_field(&r, &field, &wire, &value, &bytes, &n)) {
		if (field == 1 && wire == 2) {
			have_id = pr_id(bytes, n, &low, &high);
		} else if (field == 2 && wire == 2 && have_id) {
			struct pr e = { bytes, bytes + n };
			unsigned f, w;
			uint64_t x, message = ~0ull, hub_time = 0;
			const uint8_t *b, *body = NULL;
			size_t m, body_length = 0;
			int s;

			while (pr_field(&e, &f, &w, &x, &b, &m)) {
				if (f == 1 && w == 5) {
					message = x;
				} else if (f == 2 && w == 1) {
					hub_time = x;
				} else if (f == 3 && w == 2) {
					body = b;
					body_length = m;
				}
			}
			ssc.events++;
			if (low == SSC_LOOKUP_ID && high == SSC_LOOKUP_ID && message == EVENT_LOOKUP && body != NULL) {
				lookup_event(body, body_length);
			} else if ((s = sensor_of(low, high)) >= 0 && body != NULL) {
				if (s == DARWIN_MOTION_PICKUP && message != EVENT_CONFIG && message != EVENT_ATTRIBUTES && message != 1022) {
					gesture_event((unsigned)s, (uint32_t)message, hub_time, body, body_length);
				} else if (message == EVENT_PROXIMITY && s == DARWIN_MOTION_PROXIMITY) {
					proximity_event(hub_time, body, body_length);
				} else if (message == EVENT_SAMPLE) {
					sample_event((unsigned)s, hub_time, body, body_length);
				} else if (message == EVENT_ATTRIBUTES) {
					attributes_event((unsigned)s, body, body_length);
				} else if (message == EVENT_CONFIG) {
					config_event((unsigned)s, body, body_length);
				} else if (s == DARWIN_MOTION_STEPS || s == DARWIN_MOTION_PICKUP) {
					say_raw((unsigned)s, (uint32_t)message, body, body_length);
				} else if (ssc.events <= 200) {
					tell("ssc: the %s says event %llu (%zu bytes)\n", kinds[s].name, message, body_length);
				}
			} else if (ssc.events <= 200) {
				tell("ssc: event %llu of sensor %#llx %#llx (%zu bytes): not one of ours\n", message, low, high, body_length);
			}
		}
	}
}

/* A QMI frame from the hub: an answer to a request, or a report. From the DSP link's thread. */
static void
ssc_receive(__unused void *context, __unused uint32_t node, __unused uint32_t port, const void *data, size_t length)
{
	const uint8_t *frame = data;
	size_t at = 7, end;
	uint16_t message, result = 0, error = 0;
	uint32_t answer = 0;
	bool answered = false;

	if (length < 7) {
		return;
	}
	message = (uint16_t)(frame[3] | frame[4] << 8);
	end = 7 + (size_t)(frame[5] | frame[6] << 8);
	end = end < length ? end : length;
	while (at + 3 <= end) {
		uint8_t type = frame[at];
		size_t size = (size_t)(frame[at + 1] | frame[at + 2] << 8);
		const uint8_t *value = frame + at + 3;

		if (at + 3 + size > end) {
			break;
		}
		if (frame[0] == 2 && type == 0x02 && size >= 4) {
			result = (uint16_t)(value[0] | value[1] << 8);
			error = (uint16_t)(value[2] | value[3] << 8);
			answered = true;
		} else if (frame[0] == 2 && type == 0x11 && size >= 4) {
			answer = (uint32_t)value[0] | (uint32_t)value[1] << 8 | (uint32_t)value[2] << 16 | (uint32_t)value[3] << 24;
		} else if (frame[0] == 4 && type == 0x02 && size >= 2) {
			size_t n = (size_t)(value[0] | value[1] << 8);

			if (n + 2 <= size && (message == SSC_REPORT_SMALL || message == SSC_REPORT_LARGE)) {
				report(value + 2, n);
			}
		}
		at += 3 + size;
	}
	if (answered) {
		ssc.answers++;
		if (result != 0 || answer != 0) {
			ssc.refusals++;
			if (ssc.refusals <= 16) {
				tell("ssc: the hub refused a request: result %u, error %u, its answer %u\n", result, error, answer);
			}
		}
	}
}

static void
ssc_server(__unused void *context, bool arrived, uint32_t service, __unused uint32_t revision, __unused uint32_t instance,
    uint32_t node, uint32_t port)
{
	if (service != QMI_SSC) {
		return;
	}
	if (arrived && ssc.peer == 0) {
		ssc.node = node;
		ssc.peer = port;
		tell("ssc: the sensor hub is there (node %u port %u)\n", node, port);
	} else if (!arrived && node == ssc.node && port == ssc.peer) {
		ssc.peer = 0;
		lck_mtx_lock(&ssc_lock);
		ssc.motion.streaming = 0;
		lck_mtx_unlock(&ssc_lock);
		tell("ssc: the sensor hub has gone\n");
	}
}

/* ---- the thread: the hub found, the sensors found and started, a word on them now and then ------------- */

static void
say_state(const char *when)
{
	struct darwin_motion m;

	lck_mtx_lock(&ssc_lock);
	m = ssc.motion;
	lck_mtx_unlock(&ssc_lock);
	tell("ssc: %s: streaming %#x of %#x (wanted %#x); accelerometer %u (%s%lld.%03d %s%lld.%03d %s%lld.%03d m/s2), gyroscope %u, "
	    "magnetometer %u (%s%lld.%03d %s%lld.%03d %s%lld.%03d uT), light %u (%s%lld.%03d lux), proximity %u (%s, %u), steps %u "
	    "(%s%lld.%03d), pick-ups %u; %u reports, %u answers, %u refused, %u odd\n", when, m.streaming, m.found, wanted,
	    m.sample[0].count, MILLI(m.sample[0].v[0]), MILLI(m.sample[0].v[1]), MILLI(m.sample[0].v[2]), m.sample[1].count,
	    m.sample[2].count, MILLI(m.sample[2].v[0]), MILLI(m.sample[2].v[1]), MILLI(m.sample[2].v[2]), m.sample[3].count,
	    MILLI(m.sample[3].v[0]), m.sample[4].count, m.sample[4].v[0] ? "near" : "far", m.sample[4].v[1], m.sample[5].count,
	    MILLI(m.sample[5].v[0]), m.sample[6].count, ssc.reports, ssc.answers, ssc.refusals, ssc.bad);
}

/* What streams follows what is wanted: a sensor started (at 50 Hz, or on change) or stopped, each as it changes. */
static void
follow_wanted(uint32_t *now_active)
{
	uint32_t *active_bits = now_active;

	uint32_t want = darwin_motion_wanted();

	for (unsigned s = 0; s < DARWIN_MOTION_SENSORS; s++) {
		bool on = (*active_bits >> s) & 1, should = ((want >> s) & 1) && ssc.sensor[s].found;

		if (on == should || ssc.peer == 0) {
			continue;
		}
		if (should) {
			if (!ssc.sensor[s].told) {
				ask_attributes(s);
				sleep_ms(20);
			}
			ask_stream(s, RATE_50_HZ);
			lck_mtx_lock(&ssc_lock);
			*active_bits |= 1u << s;
			lck_mtx_unlock(&ssc_lock);
		} else {
			ssc_request(ssc.sensor[s].low, ssc.sensor[s].high, MSG_DISABLE, NULL, 0);
			lck_mtx_lock(&ssc_lock);
			*active_bits &= ~(1u << s);
			ssc.motion.streaming &= ~(1u << s);
			lck_mtx_unlock(&ssc_lock);
		}
		if (!(single_shot & 1u << s) || ssc.sensor[s].raw_said == 0) {
			tell("ssc: the %s %s\n", kinds[s].name, should ? (kinds[s].on_change ? "started (on change)" : "started at 50 Hz") : "stopped");
		}
	}
}

static void
ssc_thread(__unused void *parameter, __unused wait_result_t result)
{
	unsigned waited, found = 0, round = 0;
	uint64_t last_said = 0, last_lookup = 0;

	for (waited = 0; waited < 1000 && ssc.peer == 0 && ssc.wanted; waited++) {
		sleep_ms(10);
	}
	if (ssc.peer == 0) {
		tell("ssc: no sensor hub (service %u) on the audio DSP's router after %u ms: no sensors\n", QMI_SSC, waited * 10);
		goto out;
	}
	/*
	 * The hub knows its sensors only once its registry is read (bsd/dev/board/soc/fastrpc.c: some 35 s after the DSP is up, here):
	 * they are looked up every 5 s for 3 minutes, with updates on, until all are found. Each that is found streams as
	 * soon as it is wanted.
	 */
	while (ssc.wanted) {
		if (found < DARWIN_MOTION_SENSORS && round < 36 && (last_lookup == 0 || now_ns() - last_lookup > 5000000000ull)) {
			last_lookup = now_ns();
			round++;
			for (unsigned s = 0; s < DARWIN_MOTION_SENSORS; s++) {
				if (!ssc.sensor[s].found) {
					ask_lookup(kinds[s].type, true);
				}
			}
		}
		found = 0;
		for (unsigned s = 0; s < DARWIN_MOTION_SENSORS; s++) {
			found += ssc.sensor[s].found;
			if (ssc.sensor[s].found && !((ssc.motion.found >> s) & 1)) {
				lck_mtx_lock(&ssc_lock);
				ssc.motion.found |= 1u << s;
				lck_mtx_unlock(&ssc_lock);
				tell("ssc: the %s is there (after %u s)\n", kinds[s].name, round * 5);
			}
		}
		follow_wanted(&active);
		if (last_said == 0 || now_ns() - last_said > 60000000000ull) {
			say_state(last_said == 0 ? "the first word" : "now");
			last_said = now_ns();
		}
		sleep_ms(100);
	}
	for (unsigned s = 0; s < DARWIN_MOTION_SENSORS && ssc.peer != 0; s++) {
		if ((active >> s) & 1) {
			ssc_request(ssc.sensor[s].low, ssc.sensor[s].high, MSG_DISABLE, NULL, 0);
		}
	}
	say_state("stopped");
out:
	ssc.runs = false;
	thread_terminate(current_thread());
}

void
darwin_ssc_dsp_up(const struct darwin_qrtr_ops *transport)
{
	uint32_t on = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("sensors", &on, sizeof(on)) || on == 0) {
		return;
	}
	if (transport == NULL || ssc.runs) {
		return;
	}
	ssc.transport = transport;
	ssc.port = transport->open(transport, ssc_receive, ssc_server, NULL);
	if (ssc.port == NULL || transport->lookup(ssc.port, QMI_SSC, 1, 0) != 0) {
		tell("ssc: no port on the audio DSP's router: no sensors\n");
		return;
	}
	ssc.motion.version = DARWIN_MOTION_VERSION;
	ssc.wanted = true;
	ssc.runs = true;
	if (kernel_thread_start(ssc_thread, NULL, &thread) != KERN_SUCCESS) {
		ssc.runs = false;
		return;
	}
	thread_deallocate(thread);
}

void
darwin_ssc_dsp_down(void)
{
	if (!ssc.runs && ssc.port == NULL) {
		return;
	}
	ssc.wanted = false;
	for (unsigned ms = 0; ms < 2000 && ssc.runs; ms += 10) {
		sleep_ms(10);
	}
	if (ssc.port != NULL) {
		ssc.transport->close(ssc.port);
		ssc.port = NULL;
	}
	ssc.peer = 0;
}

/* ---- another source than the hub (sys/board/motion.h: the GSI's) ---------------------------------------------- */

void
darwin_motion_found(unsigned s, uint32_t rate_bits)
{
	if (s >= DARWIN_MOTION_SENSORS) {
		return;
	}
	lck_mtx_lock(&ssc_lock);
	ssc.motion.version = DARWIN_MOTION_VERSION;
	ssc.motion.found |= 1u << s;
	ssc.motion.rate[s] = rate_bits;
	lck_mtx_unlock(&ssc_lock);
}

void
darwin_motion_streaming(unsigned s, bool on)
{
	if (s >= DARWIN_MOTION_SENSORS) {
		return;
	}
	lck_mtx_lock(&ssc_lock);
	if (on) {
		ssc.motion.streaming |= 1u << s;
	} else {
		ssc.motion.streaming &= ~(1u << s);
	}
	lck_mtx_unlock(&ssc_lock);
}

void
darwin_motion_input(unsigned s, const uint32_t v[3], int32_t accuracy)
{
	uint32_t count;

	if (s >= DARWIN_MOTION_SENSORS) {
		return;
	}
	lck_mtx_lock(&ssc_lock);
	count = keep_sample(s, 0, v, accuracy);
	lck_mtx_unlock(&ssc_lock);
	if (s == DARWIN_MOTION_LIGHT) {
		long long millilux = milli(v[0]);

		darwin_als_report(millilux < 0 ? 0 : millilux > 0xffffffffll ? 0xffffffffu : (uint32_t)millilux, "Android's");
	}
	if (count <= 2 && s == DARWIN_MOTION_PROXIMITY) {
		tell("sensors: proximity %u: %s (reading %u)\n", count, v[0] ? "near" : "far", v[1]);
	} else if (count <= 2) {
		tell("sensors: %s sample %u: %s%lld.%03d %s%lld.%03d %s%lld.%03d, accuracy %d\n", kinds[s].name, count, MILLI(v[0]),
		    MILLI(v[1]), MILLI(v[2]), accuracy);
	}
}

uint32_t
darwin_motion_wanted(void)
{
	uint32_t want = wanted;

	if ((want >> DARWIN_MOTION_LIT_ONLY) & 1) {
		want &= ~(1u << DARWIN_MOTION_LIT_ONLY);
		if (!darwin_backlight_lit()) {
			want &= ~(1u << DARWIN_MOTION_ACCEL | 1u << DARWIN_MOTION_LIGHT);
		}
	}
	return want;
}

static int
sysctl_motion SYSCTL_HANDLER_ARGS
{
	struct darwin_motion m;

#pragma unused(oidp, arg1, arg2)
	lck_mtx_lock(&ssc_lock);
	m = ssc.motion;
	lck_mtx_unlock(&ssc_lock);
	m.version = DARWIN_MOTION_VERSION;
	return SYSCTL_OUT(req, &m, sizeof(m));
}

/* Which sensors stream: a bit per sensor (DARWIN_MOTION_*), set by their users (backboardd's services, inject.c). */
static int
sysctl_sensors_wanted SYSCTL_HANDLER_ARGS
{
	int value = (int)wanted, error;

#pragma unused(oidp, arg1, arg2)
	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (value < 0 || value >= (1 << (DARWIN_MOTION_LIT_ONLY + 1))) {
		return EINVAL;
	}
	wanted = (uint32_t)value;
	return 0;
}

static int
sysctl_motion_ring SYSCTL_HANDLER_ARGS
{
	struct darwin_motion_ring *r = kalloc_data(sizeof(*r), Z_WAITOK);
	int error;

#pragma unused(oidp, arg1, arg2)
	if (r == NULL) {
		return ENOMEM;
	}
	lck_mtx_lock(&ssc_lock);
	*r = ssc.ring;
	lck_mtx_unlock(&ssc_lock);
	r->version = DARWIN_MOTION_VERSION;
	error = SYSCTL_OUT(req, r, sizeof(*r));
	kfree_data(r, sizeof(*r));
	return error;
}

/*
 * The ring once the caller has something new in it (struct darwin_motion_wait): its reader waits for the sensors, not
 * on a timer that looks at them whether they have anything or not -- backboardd's, fifty times a second, had been all
 * its work with the display dark.
 */
static int
sysctl_motion_wait SYSCTL_HANDLER_ARGS
{
	struct darwin_motion_wait w;
	struct darwin_motion_ring *r;
	uint64_t deadline;
	int error;

#pragma unused(oidp, arg1, arg2)
	if (req->newptr == USER_ADDR_NULL || req->newlen != sizeof(w)) {
		return EINVAL;
	}
	if ((error = SYSCTL_IN(req, &w, sizeof(w))) != 0) {
		return error;
	}
	if (w.version != DARWIN_MOTION_VERSION) {
		return EINVAL;
	}
	if ((r = kalloc_data(sizeof(*r), Z_WAITOK)) == NULL) {
		return ENOMEM;
	}
	clock_interval_to_deadline(MIN(w.timeout_ms, 10000u), NSEC_PER_MSEC, &deadline);
	lck_mtx_lock(&ssc_lock);
	for (;;) {
		bool news = false;

		for (unsigned s = 0; s < DARWIN_MOTION_SENSORS; s++) {
			news |= ((w.mask >> s) & 1) && ssc.ring.count[s] != w.count[s];
		}
		if (news || mach_absolute_time() >= deadline) {
			break;
		}
		ring_waiters++;
		wait_result_t waited = lck_mtx_sleep_deadline(&ssc_lock, LCK_SLEEP_DEFAULT, (event_t)&ssc.ring, THREAD_INTERRUPTIBLE,
		    deadline);
		ring_waiters--;
		if (waited == THREAD_INTERRUPTED) {
			error = EINTR;
			break;
		}
	}
	*r = ssc.ring;
	lck_mtx_unlock(&ssc_lock);
	r->version = DARWIN_MOTION_VERSION;
	if (error == 0) {
		error = SYSCTL_OUT(req, r, sizeof(*r));
	}
	kfree_data(r, sizeof(*r));
	return error;
}

SYSCTL_DECL(_kern_darwin);
SYSCTL_PROC(_kern_darwin, OID_AUTO, motion_wait, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    sysctl_motion_wait, "S,darwin_motion_ring", "every sensor's last samples once the caller has some it has not seen (struct "
    "darwin_motion_wait, sys/board/motion.h)");
SYSCTL_PROC(_kern_darwin, OID_AUTO, motion_ring, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    sysctl_motion_ring, "S,darwin_motion_ring", "every sensor's last samples (struct darwin_motion_ring, sys/board/motion.h)");
SYSCTL_PROC(_kern_darwin, OID_AUTO, sensors_wanted, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    sysctl_sensors_wanted, "I", "the sensors that are to stream, a bit each, and DARWIN_MOTION_LIT_ONLY (sys/board/motion.h)");
SYSCTL_PROC(_kern_darwin, OID_AUTO, motion, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    sysctl_motion, "S,darwin_motion", "the motion sensors' latest samples (struct darwin_motion, sys/board/motion.h)");

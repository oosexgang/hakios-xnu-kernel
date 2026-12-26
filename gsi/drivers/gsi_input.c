/*
 * Darwin GSI: the touch screen and the keys of the phone the kernel runs on, from Linux's input devices.
 *
 * The launcher finds them (gsi/host/input.c: the touch screen is the first device with multi-touch positions,
 * the keys those with the power or a volume key), takes them from Android (EVIOCGRAB) and lists them in the device
 * tree, /gsi-input/inputN: "fd" (its descriptor, the launcher's, which the kernel's threads share), "kind" (1 a touch
 * screen, 2 keys) and for a touch screen "x-min", "x-max", "y-min", "y-max", the range its positions have.
 *
 * A thread of Linux's (gsi_clone_thread(), as the timer's) waits on all of them in ppoll() and reads their events:
 * the touch screen's by the multi-touch protocol's slots (Documentation/input/multi-touch-protocol.rst), a contact's
 * landing, moves and lifting said once a report (SYN_REPORT) for what changed in it; a key's press and release. Where
 * Linux says it lost events (SYN_DROPPED: nobody read them in time), what is down now is asked of the device. A device that
 * goes -- a headset's keys, as it is switched off -- has everything lifted and is waited for no more. What
 * it makes of them goes into a ring, and the first processor is interrupted (GSI_IRQ_INPUT); a thread call then posts
 * them as a phone's touch driver does (darwin_touch_post(): /dev/darwin-touch, which backboardd reads).
 * Positions are 0 to 65535 over the touch screen's range, as the phones' drivers give them.
 */
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/board/input.h>
#include <sys/systm.h>
#include <machine/atomic.h>

extern long gsi_linux_syscall(long nr, long a, long b, long c, long d, long e, long f);
extern long gsi_clone_thread(void *stack, void (*fn)(void *), void *arg);
extern void gsi_cpu_raise_master(uint32_t bits);
#define GSI_IRQ_INPUT           0x4     /* (osfmk/gsi/gsi_cpu.h) */

#define LNX_ioctl               29
#define LNX_read                63
#define LNX_ppoll               73
#define LNX_rt_sigprocmask      135
#define LNX_EINTR               4
#define LNX_EAGAIN              11
#define LNX_POLLIN              1

/* Linux's (include/uapi/linux/input.h, input-event-codes.h) */
struct lnx_input_event {
	int64_t         sec, usec;
	uint16_t        type, code;
	int32_t         value;
};
struct lnx_pollfd {
	int32_t         fd;
	int16_t         events, revents;
};
struct lnx_input_absinfo {
	int32_t         value, minimum, maximum, fuzz, flat, resolution;
};
#define EVIOC_READ(nr, size)    (2ul << 30 | (unsigned long)(size) << 16 | 'E' << 8 | (nr))
#define EVIOCGMTSLOTS(size)     EVIOC_READ(0x0a, size)
#define EVIOCGKEY(size)         EVIOC_READ(0x18, size)
#define EVIOCGABS(axis)         EVIOC_READ(0x40 + (axis), sizeof(struct lnx_input_absinfo))
#define EV_SYN                  0x00
#define EV_KEY                  0x01
#define EV_ABS                  0x03
#define SYN_REPORT              0
#define SYN_DROPPED             3
#define KEY_VOLUMEDOWN          114
#define KEY_VOLUMEUP            115
#define KEY_POWER               116
#define BTN_TOUCH               0x14a
#define ABS_X                   0x00
#define ABS_Y                   0x01
#define ABS_MT_SLOT             0x2f
#define ABS_MT_POSITION_X       0x35
#define ABS_MT_POSITION_Y       0x36
#define ABS_MT_TRACKING_ID      0x39

#define GSI_INPUT_DEVICES       8
#define GSI_INPUT_SLOTS         10
#define GSI_INPUT_RING          512
#define GSI_INPUT_KEPT          64              /* of it, for landings, liftings and keys: moves alone never fill it */
#define GSI_INPUT_KIND_TOUCH    1
#define GSI_INPUT_KIND_KEYS     2
#define GSI_INPUT_GONE          ~0u             /* (a record's type: device `finger' is gone, for the log) */

struct gsi_input_device {
	int32_t         fd;
	uint32_t        kind;
	int32_t         x_min, x_max, y_min, y_max;
	/* the touch screen's contacts, by slot */
	int32_t         slot;
	struct {
		int32_t         id;             /* the tracking ID, -1 if none */
		int32_t         x, y;
		uint32_t        at_x, at_y;     /* where it was last posted */
		bool            down;           /* posted as down */
		bool            changed;
		bool            another;        /* the finger posted as down is lifted, and this is the next one's */
	} c[GSI_INPUT_SLOTS];
	bool            dropped;                /* events were lost: what comes until the report's end is of before */
	uint32_t        keys;                   /* the buttons posted as down, by their place in gsi_input_keys */
	bool            single_down;            /* (a touch screen without slots: ABS_X, ABS_Y, BTN_TOUCH) */
};

struct gsi_input_record {
	uint32_t        type, finger, x, y;
};

static const struct {
	uint16_t        code;
	uint16_t        button;
} gsi_input_keys[] = {
	{ KEY_POWER, DARWIN_BUTTON_LOCK }, { KEY_VOLUMEUP, DARWIN_BUTTON_VOLUME_UP }, { KEY_VOLUMEDOWN, DARWIN_BUTTON_VOLUME_DOWN },
};
#define GSI_INPUT_KEYS          (sizeof(gsi_input_keys) / sizeof(gsi_input_keys[0]))

static struct gsi_input_device umi[GSI_INPUT_DEVICES];
static int gsi_input_count;
static struct gsi_input_record gsi_input_ring[GSI_INPUT_RING];
static volatile uint32_t gsi_input_head, gsi_input_tail; /* the thread call takes at head, Linux's thread puts at tail */
static uint32_t gsi_input_lost;
static thread_call_t gsi_input_call;
static uint8_t gsi_input_stack[64 * 1024] __attribute__((aligned(16)));

void darwin_gsi_input_init(void);
void gsi_input_irq(void);

/* (Linux's thread) */
static void
gsi_input_put(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	uint32_t tail = gsi_input_tail;

	/* (a move not posted is made good by the next; a lifting not posted leaves a finger on the screen for good) */
	if (tail - os_atomic_load(&gsi_input_head, acquire) >= (type == DARWIN_TOUCH_MOVE ? GSI_INPUT_RING - GSI_INPUT_KEPT : GSI_INPUT_RING)) {
		gsi_input_lost++;
		return;
	}
	gsi_input_ring[tail % GSI_INPUT_RING] = (struct gsi_input_record){ type, finger, x, y };
	os_atomic_store(&gsi_input_tail, tail + 1, release);
}

static uint32_t
gsi_input_scale(int32_t v, int32_t lo, int32_t hi)
{
	if (hi <= lo || v <= lo) {
		return 0;
	}
	if (v >= hi) {
		return 65535;
	}
	return (uint32_t)((uint64_t)((int64_t)v - lo) * 65535 / (uint64_t)((int64_t)hi - lo));
}

static void
gsi_input_report(struct gsi_input_device *d)
{
	for (int s = 0; s < GSI_INPUT_SLOTS; s++) {
		__typeof__(d->c[0]) *c = &d->c[s];
		const uint32_t x = gsi_input_scale(c->x, d->x_min, d->x_max), y = gsi_input_scale(c->y, d->y_min, d->y_max);

		if (!c->changed) {
			continue;
		}
		c->changed = false;
		if (c->another) {
			/* (lifted and landed between two reports: two touches, not one that jumped) */
			c->another = false;
			c->down = false;
			gsi_input_put(DARWIN_TOUCH_UP, (uint32_t)s, c->at_x, c->at_y);
		}
		c->at_x = x;
		c->at_y = y;
		if (c->id >= 0 && !c->down) {
			c->down = true;
			gsi_input_put(DARWIN_TOUCH_DOWN, (uint32_t)s, x, y);
		} else if (c->id >= 0) {
			gsi_input_put(DARWIN_TOUCH_MOVE, (uint32_t)s, x, y);
		} else if (c->down) {
			c->down = false;
			gsi_input_put(DARWIN_TOUCH_UP, (uint32_t)s, x, y);
		}
	}
}

static void
gsi_input_key(struct gsi_input_device *d, unsigned key, bool down)
{
	if (((d->keys >> key) & 1) != down) {
		d->keys ^= 1u << key;
		gsi_input_put(down ? DARWIN_BUTTON_DOWN : DARWIN_BUTTON_UP, gsi_input_keys[key].button, 0, 0);
	}
}

/* the contact in slot S is finger ID's from here on (-1: nobody's) */
static void
gsi_input_track(struct gsi_input_device *d, int s, int32_t id)
{
	if (id >= 0 && id != d->c[s].id && d->c[s].down) {
		d->c[s].another = true;
	}
	d->c[s].id = id;
	d->c[s].changed = true;
}

/* everything of the device's lifted and let go */
static void
gsi_input_lift(struct gsi_input_device *d)
{
	for (int s = 0; s < GSI_INPUT_SLOTS; s++) {
		gsi_input_track(d, s, -1);
	}
	d->single_down = false;
	gsi_input_report(d);
	for (unsigned k = 0; k < GSI_INPUT_KEYS; k++) {
		gsi_input_key(d, k, false);
	}
}

/*
 * Events were lost: what the device has down now, asked of it. A finger that stays where it is says nothing by itself, and
 * neither does the slot the next events are of.
 */
static void
gsi_input_ask(struct gsi_input_device *d)
{
	struct {
		uint32_t        code;
		int32_t         v[GSI_INPUT_SLOTS];
	} id = { .code = ABS_MT_TRACKING_ID }, x = { .code = ABS_MT_POSITION_X }, y = { .code = ABS_MT_POSITION_Y };
	struct lnx_input_absinfo slot;

	if (d->kind == GSI_INPUT_KIND_KEYS) {
		uint8_t down[(KEY_POWER | 7) / 8 + 1] = { 0 };

		if (gsi_linux_syscall(LNX_ioctl, d->fd, (long)EVIOCGKEY(sizeof(down)), (long)down, 0, 0, 0) < 0) {
			gsi_input_lift(d);
			return;
		}
		for (unsigned k = 0; k < GSI_INPUT_KEYS; k++) {
			gsi_input_key(d, k, (down[gsi_input_keys[k].code / 8] >> (gsi_input_keys[k].code % 8)) & 1);
		}
		return;
	}
	for (int s = 0; s < GSI_INPUT_SLOTS; s++) {
		id.v[s] = -1;           /* (a slot the device has not) */
		x.v[s] = d->c[s].x;
		y.v[s] = d->c[s].y;
	}
	if (gsi_linux_syscall(LNX_ioctl, d->fd, (long)EVIOCGMTSLOTS(sizeof(id)), (long)&id, 0, 0, 0) < 0 ||
	    gsi_linux_syscall(LNX_ioctl, d->fd, (long)EVIOCGMTSLOTS(sizeof(x)), (long)&x, 0, 0, 0) < 0 ||
	    gsi_linux_syscall(LNX_ioctl, d->fd, (long)EVIOCGMTSLOTS(sizeof(y)), (long)&y, 0, 0, 0) < 0 ||
	    gsi_linux_syscall(LNX_ioctl, d->fd, (long)EVIOCGABS(ABS_MT_SLOT), (long)&slot, 0, 0, 0) < 0) {
		gsi_input_lift(d);      /* (one without slots: the finger is found at its next landing) */
		return;
	}
	for (int s = 0; s < GSI_INPUT_SLOTS; s++) {
		gsi_input_track(d, s, id.v[s]);
		d->c[s].x = x.v[s];
		d->c[s].y = y.v[s];
	}
	d->slot = slot.value;
	gsi_input_report(d);
}

static void
gsi_input_event(struct gsi_input_device *d, const struct lnx_input_event *e)
{
	if (e->type == EV_SYN && e->code == SYN_DROPPED) {
		d->dropped = true;
		return;
	}
	if (d->dropped) {
		/* (Documentation/input/event-codes.rst: up to the next report's end, what comes is of before) */
		if (e->type == EV_SYN && e->code == SYN_REPORT) {
			d->dropped = false;
			gsi_input_ask(d);
		}
		return;
	}
	if (d->kind == GSI_INPUT_KIND_KEYS) {
		for (unsigned k = 0; k < GSI_INPUT_KEYS; k++) {
			if (e->type == EV_KEY && e->code == gsi_input_keys[k].code && e->value != 2) {
				gsi_input_key(d, k, e->value != 0);
			}
		}
		return;
	}
	__typeof__(d->c[0]) *c = d->slot >= 0 && d->slot < GSI_INPUT_SLOTS ? &d->c[d->slot] : NULL;

	switch (e->type) {
	case EV_ABS:
		switch (e->code) {
		case ABS_MT_SLOT:
			d->slot = e->value;
			break;
		case ABS_MT_TRACKING_ID:
			if (c != NULL) {
				gsi_input_track(d, d->slot, e->value);
			}
			break;
		case ABS_MT_POSITION_X:
			if (c != NULL) {
				c->x = e->value;
				c->changed = true;
			}
			break;
		case ABS_MT_POSITION_Y:
			if (c != NULL) {
				c->y = e->value;
				c->changed = true;
			}
			break;
		case ABS_X:
			/* (one contact, no slots: slot 0's, down while BTN_TOUCH is) */
			d->c[0].x = e->value;
			d->c[0].changed = d->single_down;
			break;
		case ABS_Y:
			d->c[0].y = e->value;
			d->c[0].changed = d->single_down;
			break;
		}
		break;
	case EV_KEY:
		if (e->code == BTN_TOUCH && d->x_max > 0 && !d->c[0].down && e->value == 1 && d->c[0].id < 0) {
			d->single_down = true;
			d->c[0].id = 0;
			d->c[0].changed = true;
		} else if (e->code == BTN_TOUCH && e->value == 0 && d->single_down) {
			d->single_down = false;
			d->c[0].id = -1;
			d->c[0].changed = true;
		}
		break;
	case EV_SYN:
		if (e->code == SYN_REPORT) {
			gsi_input_report(d);
		}
		break;
	}
}

static void
gsi_input_main(__unused void *arg)
{
	uint64_t all = ~0ULL;
	struct lnx_pollfd pfd[GSI_INPUT_DEVICES];
	struct lnx_input_event ev[32];

	gsi_linux_syscall(LNX_rt_sigprocmask, 0 /* SIG_BLOCK */, (long)&all, 0, 8, 0, 0);
	for (int i = 0; i < gsi_input_count; i++) {
		pfd[i] = (struct lnx_pollfd){ .fd = umi[i].fd, .events = LNX_POLLIN };
	}
	for (;;) {
		long n = gsi_linux_syscall(LNX_ppoll, (long)pfd, gsi_input_count, 0, 0, 0, 0);

		if (n < 0) {
			continue;
		}
		const uint32_t before = gsi_input_tail;
		for (int i = 0; i < gsi_input_count; i++) {
			if (pfd[i].revents == 0) {
				continue;
			}
			long got = gsi_linux_syscall(LNX_read, umi[i].fd, (long)ev, sizeof(ev), 0, 0, 0);

			if (got <= 0 && got != -LNX_EINTR && got != -LNX_EAGAIN) {
				/* (ENODEV: ppoll() would say so at once each time, and a processor do nothing else) */
				pfd[i].fd = -1;
				gsi_input_lift(&umi[i]);
				gsi_input_put(GSI_INPUT_GONE, (uint32_t)i, 0, 0);
			}
			for (long k = 0; got > 0 && k < got / (long)sizeof(ev[0]); k++) {
				gsi_input_event(&umi[i], &ev[k]);
			}
		}
		if (gsi_input_tail != before) {
			gsi_cpu_raise_master(GSI_IRQ_INPUT);
		}
	}
}

/* (the thread call) */
static void
gsi_input_drain(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint32_t head = gsi_input_head;

	while (head != os_atomic_load(&gsi_input_tail, acquire)) {
		struct gsi_input_record r = gsi_input_ring[head % GSI_INPUT_RING];

		os_atomic_store(&gsi_input_head, ++head, release);
		if (r.type == GSI_INPUT_GONE) {
			printf("gsi-input: the %s of descriptor %d are gone\n", umi[r.finger].kind == GSI_INPUT_KIND_TOUCH ?
			    "touches" : "keys", umi[r.finger].fd);
			continue;
		}
		darwin_touch_post(r.type, r.finger, r.x, r.y);
	}
}

/* (the first processor's interrupt, osfmk/gsi/gsi_cpu.c gsi_irq_handler()) */
void
gsi_input_irq(void)
{
	if (gsi_input_call != NULL) {
		thread_call_enter(gsi_input_call);
	}
}

static uint32_t
gsi_input_prop(DTEntry node, const char *name, uint32_t otherwise)
{
	void const *value;
	unsigned int size;

	if (SecureDTGetProperty(node, name, &value, &size) == kSuccess && size >= 4) {
		return *(const uint32_t *)value;
	}
	return otherwise;
}

void
darwin_gsi_input_init(void)
{
	DTEntry node;

	for (int i = 0; i < GSI_INPUT_DEVICES; i++) {
		struct gsi_input_device *d = &umi[gsi_input_count];
		char path[32];

		snprintf(path, sizeof(path), "/gsi-input/input%d", i);
		if (SecureDTLookupEntry(NULL, path, &node) != kSuccess) {
			break;
		}
		void const *name = NULL;
		unsigned int size = 0;

		bzero(d, sizeof(*d));
		d->fd = (int32_t)gsi_input_prop(node, "fd", (uint32_t)-1);
		d->kind = gsi_input_prop(node, "kind", 0);
		d->x_min = (int32_t)gsi_input_prop(node, "x-min", 0);
		d->x_max = (int32_t)gsi_input_prop(node, "x-max", 0);
		d->y_min = (int32_t)gsi_input_prop(node, "y-min", 0);
		d->y_max = (int32_t)gsi_input_prop(node, "y-max", 0);
		for (int s = 0; s < GSI_INPUT_SLOTS; s++) {
			d->c[s].id = -1;
		}
		if (d->fd < 0 || (d->kind != GSI_INPUT_KIND_TOUCH && d->kind != GSI_INPUT_KIND_KEYS)) {
			continue;
		}
		(void)SecureDTGetProperty(node, "input-name", &name, &size);
		printf("gsi-input: %s \"%s\" (descriptor %d)", d->kind == GSI_INPUT_KIND_TOUCH ? "touch screen" : "keys",
		    name != NULL ? (const char *)name : "?", d->fd);
		if (d->kind == GSI_INPUT_KIND_TOUCH) {
			printf(", x %d..%d, y %d..%d", d->x_min, d->x_max, d->y_min, d->y_max);
		}
		printf("\n");
		gsi_input_count++;
	}
	if (gsi_input_count == 0) {
		printf("gsi-input: the launcher gave no input devices: no touch, no keys\n");
		return;
	}
	gsi_input_call = thread_call_allocate_with_options(gsi_input_drain, NULL, THREAD_CALL_PRIORITY_KERNEL_HIGH, 0);
	if (gsi_clone_thread(gsi_input_stack + sizeof(gsi_input_stack), gsi_input_main, NULL) < 0) {
		printf("gsi-input: the reading thread did not start\n");
	}
}

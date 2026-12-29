/*
 * Virtio input devices as a source of touches and buttons (see sys/board/input.h).
 *
 * Under QEMU's "virt" machine a "virtio-tablet-device" stands for the touch screen (the pointer
 * with its button held is a finger) and a "virtio-keyboard-device" for the phone's buttons. They
 * sit on the machine's virtio-mmio bus, which must be the current one, not "legacy"
 * (-global virtio-mmio.force-legacy=false). Only with boot-arg virtio_input=1: the bus address
 * is QEMU's and means nothing on the phone.
 *
 * No interrupt is used; the event queues are looked at 125 times a second.
 *
 * The keyboard is also a way to tell the kernel something from the host while the system runs:
 * F12, a process name, Enter prints where every thread of that process is (ustacks_now(); the
 * host side is "qemu/touch.py stacks NAME"). F11 is five fingers on the screen for as long as it
 * is held, which is how the way out in bsd/dev/board/input/input.c is tried ("qemu/touch.py key fivefingers 2000").
 */
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/board/drivers.h>
#include <sys/board/input.h>
#include <sys/board/trace.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "kernel.h"
#include "virtio.h"

struct input_event {
	uint16_t type;
	uint16_t code;
	uint32_t value;
};

/* everything the device reads and writes is in one page: the ring, then the events */
#define OFFSET_EVENTS           0x1000
#define EVENTS                  VIRTIO_RING_ENTRIES

/* Linux input event numbers, which is what virtio input speaks */
#define EV_SYN                  0
#define EV_KEY                  1
#define EV_ABS                  3
#define ABS_X                   0
#define ABS_Y                   1
#define ABS_RANGE               0x7fff          /* QEMU's tablet: 0..0x7fff across the screen */
#define BTN_LEFT                0x110
#define BTN_TOUCH               0x14a

struct input_device {
	struct virtio_device    device;
	struct virtio_ring      ring;
	struct input_event *    events;
	/* the pointer */
	uint32_t                x, y;
	bool                    pressed, touching, moved;
};

#define MAX_DEVICES     4
static struct input_device devices[MAX_DEVICES];
static int device_count;
static thread_call_t poll_call;

#define KEY_ENTER               28
#define KEY_LEFTSHIFT           42
#define KEY_RIGHTSHIFT          54
#define KEY_F11                 87
#define KEY_F12                 88

/* F12 NAME Enter: the keys in between spell a process name. Returns true if the key was taken. */
static bool
command_key(uint16_t key, uint32_t value)
{
	static const char plain[] =
	    "\0\0001234567890-=\0\0qwertyuiop[]\0\0asdfghjkl;'`\0\\zxcvbnm,./\0\0\0 ";
	static char name[32];
	static unsigned length;
	static bool active, shift;

	if (key == KEY_F12) {
		if (value == 1) {
			active = true;
			length = 0;
		}
		return true;
	}
	if (!active) {
		return false;
	}
	if (key == KEY_LEFTSHIFT || key == KEY_RIGHTSHIFT) {
		shift = value != 0;
	} else if (value != 1) {
		/* a release or a repeat */
	} else if (key == KEY_ENTER) {
		active = false;
		name[length] = 0;
		if (length) {
			printf("virtio-input: stacks of \"%s\" asked for\n", name);
			ustacks_now(name);
		}
	} else if (key < sizeof(plain) - 1 && plain[key] != 0 && length < sizeof(name) - 1) {
		char c = plain[key];

		if (shift && c >= 'a' && c <= 'z') {
			c -= 'a' - 'A';
		} else if (shift && c == '-') {
			c = '_';
		}
		name[length++] = c;
	}
	return true;
}

/* Which of the phone's buttons a key stands for; 0 = none. */
static uint32_t
button_for_key(uint16_t key)
{
	switch (key) {
	case 116: /* KEY_POWER */
	case 38:  /* KEY_L */
		return DARWIN_BUTTON_LOCK;
	case 115: /* KEY_VOLUMEUP */
	case 103: /* KEY_UP */
		return DARWIN_BUTTON_VOLUME_UP;
	case 114: /* KEY_VOLUMEDOWN */
	case 108: /* KEY_DOWN */
		return DARWIN_BUTTON_VOLUME_DOWN;
	case 102: /* KEY_HOME */
	case 35:  /* KEY_H */
		return DARWIN_BUTTON_HOME;
	}
	return 0;
}

static void
input_event(struct input_device *d, const struct input_event *e)
{
	uint32_t button;

	switch (e->type) {
	case EV_ABS:
		if (e->code == ABS_X) {
			d->x = e->value * 65535 / ABS_RANGE;
			d->moved = true;
		} else if (e->code == ABS_Y) {
			d->y = e->value * 65535 / ABS_RANGE;
			d->moved = true;
		}
		break;
	case EV_KEY:
		if (e->code == BTN_LEFT || e->code == BTN_TOUCH) {
			d->pressed = e->value != 0;
		} else if (command_key(e->code, e->value)) {
			break;
		} else if (e->code == KEY_F11 && e->value < 2) {
			/* five more fingers, for as long as the key is held: the way out of bsd/dev/board/input/input.c */
			for (uint32_t i = 0; i < 5; i++) {
				darwin_touch_post(e->value ? DARWIN_TOUCH_DOWN : DARWIN_TOUCH_UP, 5 + i, 13107 + 9830 * i, 32768);
			}
		} else if ((button = button_for_key(e->code)) != 0 && e->value < 2) {   /* 2 = key repeat */
			darwin_touch_post(e->value ? DARWIN_BUTTON_DOWN : DARWIN_BUTTON_UP, button, 0, 0);
		}
		break;
	case EV_SYN:
		if (d->pressed && !d->touching) {
			darwin_touch_post(DARWIN_TOUCH_DOWN, 0, d->x, d->y);
		} else if (d->pressed && d->moved) {
			darwin_touch_post(DARWIN_TOUCH_MOVE, 0, d->x, d->y);
		} else if (!d->pressed && d->touching) {
			darwin_touch_post(DARWIN_TOUCH_UP, 0, d->x, d->y);
		}
		d->touching = d->pressed;
		d->moved = false;
		break;
	}
}

static void
input_poll(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t deadline;

	for (int i = 0; i < device_count; i++) {
		struct input_device *d = &devices[i];
		bool returned = false;
		uint32_t length;
		uint16_t id;

		while (darwin_virtio_used(&d->ring, &id, &length)) {
			if (length >= sizeof(struct input_event)) {
				input_event(d, &d->events[id]);
			}
			darwin_virtio_offer(&d->ring, id);      /* give the buffer back */
			returned = true;
		}
		if (returned) {
			darwin_virtio_notify(&d->ring);
		}
	}
	clock_interval_to_deadline(8, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(poll_call, deadline);
}

static bool
input_attach(struct input_device *d)
{
	vm_offset_t page = 0;

	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	/* queue 0 brings the events */
	if (!darwin_virtio_begin(&d->device, 0) || !darwin_virtio_ring(&d->device, &d->ring, 0, page)) {
		kmem_free(kernel_map, page, PAGE_SIZE); /* (the device was never told to begin: it has nothing of ours) */
		return false;
	}
	d->events = (struct input_event *)(page + OFFSET_EVENTS);
	for (uint16_t i = 0; i < EVENTS; i++) {
		d->ring.descriptors[i] = (struct virtio_descriptor){ .address = kvtophys((vm_offset_t)&d->events[i]),
			                                             .length = sizeof(struct input_event), .flags = VIRTIO_DEVICE_WRITES };
		darwin_virtio_offer(&d->ring, i);       /* the device gets them all */
	}
	darwin_virtio_ready(&d->device);
	darwin_virtio_notify(&d->ring);
	return true;
}

void
darwin_virtio_input_init(void)
{
	if (!darwin_virtio_wanted("virtio_input", "virtio-input")) {
		return;
	}
	for (int slot = 0; device_count < MAX_DEVICES; slot++) {
		struct input_device *d = &devices[device_count];

		d->device = (struct virtio_device){ .name = "virtio-input", .slot = slot };
		if (!darwin_virtio_find(&d->device, VIRTIO_ID_INPUT)) {
			break;
		}
		slot = d->device.slot;
		if (input_attach(d)) {
			printf("virtio-input: device in slot %d\n", slot);
			device_count++;
		}
	}
	if (device_count) {
		poll_call = thread_call_allocate(input_poll, NULL);
		input_poll(NULL, NULL);
	} else {
		printf("virtio-input: no input devices\n");
	}
}

void
darwin_virtio_input_quiesce(void)
{
	for (int i = 0; i < device_count; i++) {
		darwin_virtio_reset(&devices[i].device);        /* no more events written into this kernel's buffers */
	}
	device_count = 0;
}

/*
 * /dev/darwin-hid: the HID devices programs make through IOHIDUserDevice -- bluetoothd, for a Bluetooth keyboard,
 * mouse or game controller once it is connected -- on their way to the window server.
 *
 * On an iPhone such a device is made in IOHIDFamily (IOHIDResource, IOHIDUserDevice), and the window server's event
 * system finds it there and reads its reports through the kernel's HID event drivers. None of that is here: the
 * stand-in for IOHIDResource (iokit/Kernel/MiniIOHIDResource.cpp) hands what it is given to this queue instead -- a
 * device made, with its properties as the program wrote them (IOCFSerialize's XML, its report descriptor among them),
 * each input report it gives, its end -- and code of ours in backboardd (libdarwin.dylib, inject.c: hid_thread) reads
 * them and makes the device a HID service of the event system, its reports events.
 *
 * read(): blocks until there is a record; as many whole records as fit (struct darwin_hid_record, its bytes after it,
 * padded to 8). A reader that opens the queue is told first of the devices there are (DARWIN_HID_ADD of each), what
 * was queued before it opened thrown away: backboardd starting again finds its keyboard again.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/board/drivers.h>
#include <sys/board/input.h>

#include "log.h"

static LCK_GRP_DECLARE(hid_lck_grp, "darwin-hid");
static LCK_MTX_DECLARE(hid_lock, &hid_lck_grp);

#define QUEUE           256u            /* records waiting for the reader */
#define DEVICES         8u              /* devices there are at once */

struct record {
	uint32_t size;                  /* of what follows: the record and its bytes, padded */
	struct darwin_hid_record r;     /* (then its bytes) */
};

static struct record *queue[QUEUE];
static unsigned head, tail;             /* queue[head % QUEUE] the oldest; tail - head waiting */
static uint32_t dropped;
static struct {
	uint32_t id, length;
	uint8_t *properties;
} devices[DEVICES];
static bool reading;

static struct record *
record_make(uint32_t type, uint32_t device, uint64_t time, const void *data, uint32_t length)
{
	uint32_t padded = (length + 7u) & ~7u, size = (uint32_t)sizeof(struct record) + padded;
	struct record *r = kalloc_data(size, Z_WAITOK | Z_ZERO);

	if (r != NULL) {
		r->size = size;
		r->r.type = type;
		r->r.device = device;
		r->r.length = length;
		r->r.time = time;
		if (length != 0) {
			memcpy(r + 1, data, length);
		}
	}
	return r;
}

static void
record_free(struct record *r)
{
	kfree_data(r, r->size);
}

/* lock held: R queued; a report is dropped when the queue is full, a device's coming or going pushes out the oldest */
static void
queue_put_locked(struct record *r)
{
	if (tail - head == QUEUE) {
		if (r->r.type == DARWIN_HID_REPORT) {
			dropped++;
			record_free(r);
			return;
		}
		record_free(queue[head++ % QUEUE]);
		dropped++;
	}
	queue[tail++ % QUEUE] = r;
}

static void
queue_flush_locked(void)
{
	while (head != tail) {
		record_free(queue[head++ % QUEUE]);
	}
}

void
darwin_hid_post(uint32_t type, uint32_t device, uint64_t time, const void *data, uint32_t length)
{
	struct record *r = record_make(type, device, time, data, length);
	uint8_t *kept = NULL;

	if (type == DARWIN_HID_ADD && length != 0 && (kept = kalloc_data(length, Z_WAITOK)) != NULL) {
		memcpy(kept, data, length);
	}
	lck_mtx_lock(&hid_lock);
	if (type == DARWIN_HID_ADD) {
		unsigned i = 0;

		while (i < DEVICES && devices[i].id != 0) {
			i++;
		}
		if (i < DEVICES && kept != NULL) {
			devices[i].id = device;
			devices[i].length = length;
			devices[i].properties = kept;
			kept = NULL;
		}
	} else if (type == DARWIN_HID_REMOVE) {
		for (unsigned i = 0; i < DEVICES; i++) {
			if (devices[i].id == device) {
				kfree_data(devices[i].properties, devices[i].length);
				devices[i].id = 0;
				devices[i].properties = NULL;
			}
		}
	}
	if (r != NULL && reading) {
		queue_put_locked(r);
		r = NULL;
	}
	lck_mtx_unlock(&hid_lock);
	if (kept != NULL) {
		kfree_data(kept, length);
	}
	if (r != NULL) {
		record_free(r);
	}
	wakeup(queue);
}

static int
hid_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	lck_mtx_lock(&hid_lock);
	queue_flush_locked();
	for (unsigned i = 0; i < DEVICES; i++) {
		struct record *r;

		if (devices[i].id == 0) {
			continue;
		}
		/* (allocation may wait; the table is ours meanwhile, under the lock) */
		r = record_make(DARWIN_HID_ADD, devices[i].id, mach_absolute_time(), devices[i].properties, devices[i].length);
		if (r != NULL) {
			queue_put_locked(r);
		}
	}
	reading = true;
	lck_mtx_unlock(&hid_lock);
	return 0;
}

static int
hid_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	lck_mtx_lock(&hid_lock);
	reading = false;
	queue_flush_locked();
	lck_mtx_unlock(&hid_lock);
	return 0;
}

static int
hid_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int error = 0, moved = 0;

	lck_mtx_lock(&hid_lock);
	while (head == tail) {
		error = msleep(queue, &hid_lock, PZERO | PCATCH, "darwin-hid", NULL);
		if (error) {
			lck_mtx_unlock(&hid_lock);
			return error;
		}
	}
	while (head != tail) {
		struct record *r = queue[head % QUEUE];
		user_ssize_t want = (user_ssize_t)(r->size - offsetof(struct record, r));

		if (uio_resid(uio) < want) {
			if (moved == 0) {
				error = EMSGSIZE;       /* (a reader's buffer smaller than one record) */
			}
			break;
		}
		head++;
		lck_mtx_unlock(&hid_lock);
		error = uiomove((caddr_t)&r->r, (int)want, uio);
		record_free(r);
		lck_mtx_lock(&hid_lock);
		if (error) {
			break;
		}
		moved++;
	}
	lck_mtx_unlock(&hid_lock);
	return moved ? 0 : error;
}

static const struct cdevsw hid_cdevsw = {
	.d_open = hid_open, .d_close = hid_close, .d_read = hid_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

void
darwin_hid_init(void)
{
	int major = cdevsw_add(-1, &hid_cdevsw);

	/* (mobile's alone: backboardd, which reads it, runs as mobile) */
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, 501, 501, 0600, "darwin-hid") == NULL) {
		printf("darwin-hid: cannot create the device\n");
	}
}

/*
 * /dev/darwin-touch: touch samples on their way from whoever produces them to the
 * program that turns them into HID events for the window server.
 *
 * Darwin expects touches from Apple's multitouch driver through IOHIDFamily; neither exists
 * here. Instead a producer -- a kernel driver for a real touch controller or for an emulated
 * pointer, or a user program replaying a script -- posts samples, and code of ours running
 * inside backboardd reads them and synthesizes the events. Both sides use the same record.
 *
 *   write(): one or more records (time is ignored; the kernel stamps them)
 *   read():  blocks until there is at least one record, returns as many whole ones as fit
 */
#ifndef _SYS_DARWIN_INPUT_H_
#define _SYS_DARWIN_INPUT_H_

#include <stdint.h>

#define DARWIN_TOUCH_DEVICE    "/dev/darwin-touch"

#define DARWIN_TOUCH_DOWN      1       /* a finger has landed */
#define DARWIN_TOUCH_MOVE      2
#define DARWIN_TOUCH_UP        3       /* it has lifted (x, y: where it was last) */
#define DARWIN_BUTTON_DOWN     4       /* a hardware button; `finger` says which (DARWIN_BUTTON_*), x and y are 0 */
#define DARWIN_BUTTON_UP       5

#define DARWIN_BUTTON_LOCK     1       /* the side button */
#define DARWIN_BUTTON_VOLUME_UP 2
#define DARWIN_BUTTON_VOLUME_DOWN 3
#define DARWIN_BUTTON_HOME     4

struct darwin_touch {
	uint64_t time;                  /* mach_absolute_time() when the sample was posted */
	uint32_t type;                  /* DARWIN_TOUCH_* or DARWIN_BUTTON_DOWN/UP */
	uint32_t finger;                /* which finger, from 0 (or which button) */
	uint32_t x, y;                  /* position on the display, 0 = left/top edge, 65535 = right/bottom edge */
};
/* (posted by the kernel, read by the Darwin side, built apart: its size changes in both or not at all) */
_Static_assert(sizeof(struct darwin_touch) == 24, "a touch sample is 24 bytes");

/*
 * /dev/darwin-hid: the HID devices programs make through IOHIDUserDevice (bluetoothd, for a Bluetooth keyboard, mouse or
 * game controller), from the stand-in for IOHIDResource (iokit/Kernel/MiniIOHIDResource.cpp) to backboardd
 * (bsd/dev/darwin_hid.c). read(): whole records, each a struct darwin_hid_record and its LENGTH bytes, padded to 8.
 */
#define DARWIN_HID_DEVICE      "/dev/darwin-hid"
#define DARWIN_HID_ADD         1       /* a device made: its properties as the program gave them (IOCFSerialize's XML) */
#define DARWIN_HID_REPORT      2       /* an input report of it */
#define DARWIN_HID_REMOVE      3       /* it is gone */

struct darwin_hid_record {
	uint32_t type;                  /* DARWIN_HID_* */
	uint32_t device;                /* which: a number from 1, the same from ADD to REMOVE */
	uint32_t length;                /* the bytes after this */
	uint32_t reserved;
	uint64_t time;                  /* mach_absolute_time() of the report (the program's), or when it was made */
};

#ifdef KERNEL
/* For drivers; not from interrupt context. */
void darwin_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y);
void darwin_input_init(void);
void darwin_virtio_input_init(void);   /* boot-arg virtio_input=1: QEMU's virtio pointer and keyboard */
void darwin_goodix_init(void);         /* boot-arg touchscreen=1: the phone's touch screen */
void darwin_cpufreq_init(void);        /* boot-arg cpufreq=1: the phone's processor at full speed */
#endif

#endif /* _SYS_DARWIN_INPUT_H_ */

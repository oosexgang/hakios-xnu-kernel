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
#ifndef _UAPI_BOARD_INPUT_H_
#define _UAPI_BOARD_INPUT_H_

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

#endif /* _UAPI_BOARD_INPUT_H_ */

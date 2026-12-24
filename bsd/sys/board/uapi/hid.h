/*
 * /dev/darwin-hid: the HID devices programs make through IOHIDUserDevice (bluetoothd, for a Bluetooth keyboard, mouse or
 * game controller), from the stand-in for IOHIDResource (iokit/Kernel/MiniIOHIDResource.cpp) to backboardd
 * (bsd/dev/board/input/hid.c). read(): whole records, each a struct darwin_hid_record and its LENGTH bytes, padded to 8.
 */
#ifndef _UAPI_BOARD_HID_H_
#define _UAPI_BOARD_HID_H_

#include <stdint.h>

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

#endif /* _UAPI_BOARD_HID_H_ */

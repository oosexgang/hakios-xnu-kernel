/*
 * /dev/darwin-hid inside the kernel: from the stand-in for IOHIDResource (iokit/Kernel/MiniIOHIDResource.cpp), which takes what programs
 * give, to the queue their reader empties (bsd/dev/board/input/hid.c). What the two say to programs: sys/board/uapi/hid.h.
 */
#ifndef _SYS_BOARD_HID_H_
#define _SYS_BOARD_HID_H_

#include <sys/cdefs.h>
#include <sys/board/uapi/hid.h>

__BEGIN_DECLS
/* A record of TYPE (DARWIN_HID_*) of DEVICE with LENGTH bytes of DATA, copied. From a thread: it may wait for memory. */
void darwin_hid_post(uint32_t type, uint32_t device, uint64_t time, const void *data, uint32_t length);
__END_DECLS

#endif /* _SYS_BOARD_HID_H_ */

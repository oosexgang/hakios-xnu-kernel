/*
 * Touches and keys, from a driver of a controller to the queue behind /dev/darwin-touch (bsd/dev/board/input/input.c). What that says to
 * programs, the kinds of a sample among it: sys/board/uapi/input.h.
 */
#ifndef _SYS_BOARD_INPUT_H_
#define _SYS_BOARD_INPUT_H_

#include <stdint.h>
#include <sys/board/uapi/input.h>

/* A sample of TYPE (DARWIN_TOUCH_*, DARWIN_BUTTON_*), its place in 1/65536 of the display. Not from interrupt context. */
void darwin_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y);
void darwin_touch_absent(uint32_t feature); /* the driver of that feature found no controller: the next one is tried (board/drivers.c) */

#endif /* _SYS_BOARD_INPUT_H_ */

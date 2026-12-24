/* As much of Linux's <linux/input.h> as darwin-hapticd asks for, for the build machine (workbench/gsi_haptic_test.c answers) */
#ifndef FAKE_LINUX_INPUT_H
#define FAKE_LINUX_INPUT_H

#include <stdint.h>

#define EV_FF           0x15
#define FF_RUMBLE       0x50
#define FF_PERIODIC     0x51
#define FF_CONSTANT     0x52
#define FF_SINE         0x5a
#define FF_GAIN         0x60
#define FF_MAX          0x7f

#define EVIOCGNAME(n)   (0x10000 | (n))
#define EVIOCGBIT(e, n) (0x20000 | (e) << 8 | (n))
#define EVIOCSFF        0x30000

struct input_event {
	uint64_t sec, usec;
	uint16_t type, code;
	int32_t value;
};
struct ff_effect {
	uint16_t type;
	int16_t id;
	uint16_t direction;
	struct { uint16_t length, delay; } replay;
	union {
		struct { int16_t level; } constant;
		struct { uint16_t strong_magnitude, weak_magnitude; } rumble;
		struct { uint16_t waveform, period; int16_t magnitude; } periodic;
	} u;
};
#endif

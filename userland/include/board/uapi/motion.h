/*
 * The phone's sensors -- accelerometer, gyroscope, magnetometer, ambient light, proximity, and the hub's step counter
 * and pick-up gesture -- as the kernel has them
 * from Qualcomm's sensor hub (SSC) on the audio DSP (bsd/dev/board/sensors/ssc.c, boot-arg sensors=1 with adsp=1).
 *
 * The values are the hub's, in Android's frame of the device (x to the right of the screen held upright, y up along
 * it, z out of the screen) and Android's units: the acceleration in m/s^2 (gravity included: flat on its back the
 * phone reads about +9.8 on z), the rotation in rad/s (positive anticlockwise about the axis, seen from its tip), the
 * magnetic field in microtesla. `accuracy` is the hub's (0 unreliable, 1 low, 2 medium, 3 high). The light sensor's
 * v[0] is the illuminance in lux (v[1], v[2] what else the chip gives); the proximity sensor's v[0] is 1 near, 0 far,
 * and v[1] its raw reading (both whole numbers, not float bits). The step counter's v[0] is its steps since it was
 * started (float bits); the pick-up gesture's sample is one gesture (v[0]: the event's message number), its count how
 * many there have been.
 *
 * Which of them stream is up to their users: sysctl kern.darwin.sensors_wanted, a bit per sensor (DARWIN_MOTION_*);
 * the accelerometer (the device's orientation), the light sensor (the display's brightness), the step counter and the
 * pick-up gesture (both counted all the time, as an iPhone's sensor processor counts them) at the start.
 *
 * The kernel computes nothing in floating point (it is built without it): each value is the hub's float as its
 * IEEE 754 bits, which a program reads back as a float (memcpy).
 *
 * sysctl kern.darwin.motion: the latest sample of each, as struct darwin_motion.
 */
#ifndef _UAPI_BOARD_MOTION_H_
#define _UAPI_BOARD_MOTION_H_

#include <stdbool.h>
#include <stdint.h>

#define DARWIN_MOTION_VERSION   3

#define DARWIN_MOTION_ACCEL     0
#define DARWIN_MOTION_GYRO      1
#define DARWIN_MOTION_MAG       2
#define DARWIN_MOTION_LIGHT     3
#define DARWIN_MOTION_PROXIMITY 4
#define DARWIN_MOTION_STEPS     5
#define DARWIN_MOTION_PICKUP    6
#define DARWIN_MOTION_SENSORS   7
#define DARWIN_MOTION_LIT_ONLY  7       /* (kern.darwin.sensors_wanted's bit: the accelerometer and the light with the display lit) */

struct darwin_motion_sample {
	uint64_t time;                  /* mach_absolute_time() when the kernel had it */
	uint64_t hub_time;              /* the hub's own stamp (its timer: 19.2 MHz) */
	uint32_t v[3];                  /* x, y, z: float bits */
	int32_t accuracy;
	uint32_t count;                 /* samples of this sensor so far */
};

struct darwin_motion {
	uint32_t version;               /* DARWIN_MOTION_VERSION */
	uint32_t streaming;             /* bit n: sensor n (DARWIN_MOTION_*) is streaming */
	uint32_t found;                 /* bit n: the hub has sensor n */
	uint32_t rate[DARWIN_MOTION_SENSORS];     /* the rate each runs at, as the hub said (Hz): float bits */
	struct darwin_motion_sample sample[DARWIN_MOTION_SENSORS];
};

/*
 * sysctl kern.darwin.motion_ring: the last DARWIN_MOTION_RING samples of each sensor, every one (the latest alone loses
 * those that come between two reads: a fusion of the gyroscope's and the accelerometer's wants them all, each at its
 * own time). Sample number c of sensor s is in sample[s][c % DARWIN_MOTION_RING] while count[s] - c < DARWIN_MOTION_RING.
 */
#define DARWIN_MOTION_RING      32
struct darwin_motion_ring {
	uint32_t version;               /* DARWIN_MOTION_VERSION */
	uint32_t count[DARWIN_MOTION_SENSORS];
	struct {
		uint64_t time;          /* mach_absolute_time() when the kernel had it */
		uint32_t v[3];
		int32_t accuracy;
	} sample[DARWIN_MOTION_SENSORS][DARWIN_MOTION_RING];
};

/*
 * sysctl kern.darwin.motion_wait: the ring as kern.darwin.motion_ring gives it, once one of the sensors in `mask` has a
 * count other than the caller's -- a sample it has not seen -- or once `timeout_ms` have gone by (10 s at most), so
 * that a reader waits for the sensors instead of looking at them many times a second whether they have anything or
 * not. The new value is this, the old one the ring.
 */
struct darwin_motion_wait {
	uint32_t version;               /* DARWIN_MOTION_VERSION */
	uint32_t mask;                  /* bit n: sensor n (DARWIN_MOTION_*) */
	uint32_t timeout_ms;
	uint32_t count[DARWIN_MOTION_SENSORS];  /* the counts the caller has seen */
};

#endif /* _UAPI_BOARD_MOTION_H_ */

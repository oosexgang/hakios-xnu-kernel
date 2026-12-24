/*
 * Darwin arch/um: the sensors of the phone the kernel runs on, which Android drives, and what the kernel and the
 * sensors' host say to each other.
 *
 * darwin-sensord (gsi/daemons/sensord, Java under app_process) does with Android's Sensors HAL -- AIDL's, or HIDL's 2.x or
 * 1.0 -- what Android's SensorService does, and tells the kernel (bsd/dev/um/um_sensors.c) what it reads. The kernel
 * keeps it as the sensor hub's samples are kept on a phone of its own (bsd/dev/board/ssc.c: kern.darwin.motion,
 * kern.darwin.motion_ring), which Darwin's side reads (backboardd's HID services for CoreMotion, the orientation and
 * the compass; locationd's steps), and the light goes to the backlight's automatic brightness. Darwin says which
 * sensors it wants (kern.darwin.sensors_wanted); the kernel passes that on.
 *
 * One SOCK_SEQPACKET socket pair, one struct ums_msg a message, little-endian; sensors numbered as sys/board/motion.h's
 * DARWIN_MOTION_*, values as float bits in Android's frame and units:
 *
 *   darwin-sensord -> kernel   UMS_HELLO   a[0] the HAL (0 none, 1 AIDL, 2 HIDL 2.x, 3 HIDL 1.0), a[1] the sensors it
 *                                          has, a bit each
 *   darwin-sensord -> kernel   UMS_FOUND   a[0] a sensor, a[1] its rate (Hz, float bits; 0: on change)
 *   darwin-sensord -> kernel   UMS_SAMPLE  a[0] a sensor, v its values, accuracy (the proximity sensor's v[0] 1 near,
 *                                          0 far, v[1] its reading in whole centimetres)
 *   darwin-sensord -> kernel   UMS_STREAMS a[0] the sensors streaming now, a bit each
 *   kernel -> darwin-sensord   UMS_WANT    a[0] the sensors Darwin wants, a bit each (the light while the display is lit)
 *   kernel -> darwin-sensord   UMS_TORCH   a[0] the flashlight's level, 0 to 1000 (0 off): /dev/darwin-torch's, which
 *                                          the kernel makes where HELLO's a[1] has UMS_HAS_TORCH
 */
#ifndef _UM_UM_SENSORS_H_
#define _UM_UM_SENSORS_H_

#include <stdint.h>

#define UMS_MAGIC               0x32534d55u             /* "UMS2" */
#define UMS_SENSORD_FD          3                       /* (darwin-sensord's) its end of the socket */

enum {
	UMS_HELLO       = 1,
	UMS_FOUND       = 2,
	UMS_SAMPLE      = 3,
	UMS_STREAMS     = 4,
	UMS_WANT        = 5,
	UMS_TORCH       = 6,
};

#define UMS_HAS_TORCH           (1u << 7)               /* (HELLO's a[1]) the camera server has a torch to set */

struct ums_msg {
	uint32_t        magic, op;
	uint32_t        a[2];
	uint32_t        v[3];
	int32_t         accuracy;
};                                              /* 32 bytes */

#endif /* _UM_UM_SENSORS_H_ */

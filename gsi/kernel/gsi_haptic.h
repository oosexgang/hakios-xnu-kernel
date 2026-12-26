/*
 * Darwin GSI: the vibration motor, and what the launcher, the kernel and the motor's host say to each other.
 *
 * Darwin plays its haptics as waveforms on the actuator of its audio plug-in (userland/components/audio/audio_plugin.c), which
 * writes them to /dev/darwin-haptic. On a phone of its own that is the motor driver's (bsd/dev/board/haptic.c,
 * haptic=5), which plays them on the motor's chip; here the motor is Android's, and what plays on it is
 * darwin-hapticd (gsi/daemons/hapticd), a process of Android's that the launcher starts before the kernel: it finds the
 * phone's motor -- Android's vibrator HAL, or failing that what the HAL itself would drive -- and makes taps and
 * vibrations of Darwin's waveforms as haptic.c does.
 *
 * They talk on one SOCK_SEQPACKET socket pair: a message is one read. darwin-hapticd has its end on
 * GSI_HAPTIC_HAPTICD_FD; its first message, GSI_HAPTIC_HELLO, says what motor it found. Where it found one the launcher
 * gives the kernel the other end (the device tree's /gsi-haptic: "fd", and "by", what plays), and the kernel
 * (bsd/dev/gsi/gsi_haptic.c) says there what each write of Darwin's to /dev/darwin-haptic held: how loud, and how much
 * of it (GSI_HAPTIC_SOUND), or silence after sound (GSI_HAPTIC_QUIET). Nothing comes back.
 *
 *   darwin-hapticd [-b hal|ff|leds|timed]      (darwin-launcher's; -b: only that one)
 *   darwin-hapticd -t [-b ...]                 (by hand, as root: what it finds, then a tap and a vibration)
 */
#ifndef _GSI_HAPTIC_H_
#define _GSI_HAPTIC_H_

#include <stdint.h>

#define GSI_HAPTIC_MAGIC        0x31485347u             /* "GSH1" */
#define GSI_HAPTIC_HAPTICD_FD   3                       /* (darwin-hapticd's) its end of the socket */
#define GSI_HAPTIC_SILENT_BELOW 256                     /* of 32768: samples no larger are silence (as haptic.c) */

enum {
	/* darwin-hapticd -> launcher: a[0] what plays (GSI_HAPTIC_BY_*; GSI_HAPTIC_BY_NONE: nothing, and it ends), a[1] GSI_HAPTIC_CAN_* */
	GSI_HAPTIC_HELLO = 1,
	/* kernel -> darwin-hapticd: a write that is not silence: a[0] its largest sample (of 32768), a[1] its frames,
	 * a[2] the first of them that is not silence */
	GSI_HAPTIC_SOUND = 2,
	/* kernel -> darwin-hapticd: a write of silence, after one that was not */
	GSI_HAPTIC_QUIET = 3,
};

enum {
	GSI_HAPTIC_BY_NONE = 0,
	GSI_HAPTIC_BY_HAL = 1,  /* Android's vibrator HAL, android.hardware.vibrator.IVibrator */
	GSI_HAPTIC_BY_FF = 2,   /* an input device's force feedback, /dev/input/event* */
	GSI_HAPTIC_BY_LEDS = 3, /* the LED class's vibrator, /sys/class/leds/vibrator */
	GSI_HAPTIC_BY_TIMED = 4, /* timed_output's, /sys/class/timed_output/vibrator */
};
#define GSI_HAPTIC_BY_NAMES     { "nothing", "Android's vibrator HAL", "an input device's force feedback", \
	                          "/sys/class/leds/vibrator", "/sys/class/timed_output/vibrator" }

#define GSI_HAPTIC_CAN_EFFECTS  0x1     /* taps are the motor's own short effects, not a short vibration */
#define GSI_HAPTIC_CAN_STRENGTH 0x2     /* how strong it plays follows Darwin's loudness */

struct gsi_haptic_msg {
	uint32_t        magic, op;
	uint32_t        a[4];
};

#endif /* _GSI_HAPTIC_H_ */

/*
 * Darwin GSI: darwin-hapticd, the vibration motor's host (osfmk/gsi/gsi_haptic.h). The launcher starts it before the
 * kernel with its end of their socket on GSI_HAPTIC_HAPTICD_FD; it finds the phone's motor, says which
 * (GSI_HAPTIC_HELLO; none: it ends), and from then on plays on it what Darwin plays on its actuator, as the kernel
 * tells it write by write
 * (bsd/dev/gsi/gsi_haptic.c), until the socket's other end is gone.
 *
 * Taps and vibrations are made of Darwin's waveforms as the motor driver of a phone of its own makes them
 * (bsd/dev/board/haptic.c, haptic=5): a waveform after a pause is a tap, played once its first milliseconds say how loud
 * it is; one that goes on without a pause for longer than a tap is a vibration, as strong as Darwin's waveform is, until
 * it stops. What plays them is the first of these the phone has:
 *
 *   hal    Android's vibrator HAL, android.hardware.vibrator.IVibrator/default (or IVibratorManager/default's first
 *          vibrator), through the system's libbinder_ndk, opened at run time (Android 10 and up): a tap the HAL's own
 *          effect -- TICK for a soft one, CLICK for a loud one, its strength by Darwin's loudness (perform()) -- or,
 *          where it has none, on() for TAP_MS; a vibration on() for VIBRATE_MS, again before that is over while it
 *          goes on, then off(), its strength following Darwin's (setAmplitude()) where the HAL can.
 *   ff     an input device with force feedback (/dev/input/event*: FF_CONSTANT, FF_RUMBLE or FF_PERIODIC), what
 *          vibrator HALs drive on many phones: one effect, its length the tap's or the vibration's, its strength
 *          the effect's level (and FF_GAIN where there is one).
 *   leds   the LED class's vibrator, /sys/class/leds/vibrator (duration, then activate).
 *   timed  timed_output's, /sys/class/timed_output/vibrator/enable (its milliseconds).
 *
 * The HAL is a vendor's service in Android's servicemanager: the linker gives libbinder_ndk to a program of
 * /system/bin/ (the GSI puts this one there: gsi/image/mkgsi.sh) or of /data/local/tmp/. A HAL that is there but
 * does not answer is said, and the next way tried.
 *
 *   darwin-hapticd [-b hal|ff|leds|timed]      darwin-launcher's (hosts.c haptic_start()); -b: that way only
 *   darwin-hapticd -t [-b ...]                 by hand, as root: what it finds, a tap, and a second later a
 *                                              vibration of 400 ms
 *
 * It says what it does on stderr, which is darwin-launcher's (the machine's console): what it found, the first taps and
 * vibrations, and at its end how many.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "gsi_haptic.h"

/* as haptic.c (its haptic=5) */
#define ACTIVE_US               30000           /* a write that was not silence counts for this long */
#define TAP_US                  60000           /* longer than this, and it is a vibration, not a tap */
#define SETTLE_US               8000            /* how long Darwin's waveform is listened to before a tap at most: its loudness */
#define SETTLE_FRAMES           256             /* ... or until this much of it is heard (48 kHz: 5.3 ms), or it has ended, */
#define LOUD_ENOUGH             (32767 / 3)     /* ... or it is this loud already: full strength, which more cannot raise */
#define FOLLOW_US               20000           /* how often a vibration's strength follows Darwin's */
#define TOLD_EVENTS             24              /* the first so many taps and vibrations are each said */
/* this one's own */
#define TAP_MS                  20              /* a tap where there are no effects: a vibration this long */
#define VIBRATE_MS              3000            /* a vibration is asked for this long at a time (if this process dies, it
                                                 * stops by then on its own) ... */
#define RENEW_US                2000000         /* ... and asked again after this, while it goes on */

static const char *by_names[] = GSI_HAPTIC_BY_NAMES;
static int by = GSI_HAPTIC_BY_NONE;
static uint32_t can;

#define say(...)                fprintf(stderr, "darwin-hapticd: " __VA_ARGS__)

static uint64_t
now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

/* how strong, 0 to 1, for Darwin's loudness: full from a third of full scale up, below that down to five eighths of it
 * for the softest (haptic.c gain_for()) */
static float
strength_for(uint32_t peak)
{
	return peak >= LOUD_ENOUGH ? 1.0f : 0.625f + 0.375f * (float)peak / (float)LOUD_ENOUGH;
}

/* ---- hal: Android's vibrator HAL, through libbinder_ndk ---------------------------------------------------------- */

typedef struct AIBinder AIBinder;
typedef struct AIBinder_Class AIBinder_Class;
typedef struct AParcel AParcel;
typedef struct AStatus AStatus;

static struct {
	AIBinder *(*check_service)(const char *);
	bool (*is_declared)(const char *);
	AIBinder_Class *(*class_define)(const char *, void *(*)(void *), void (*)(void *),
	    int32_t (*)(AIBinder *, uint32_t, const AParcel *, AParcel *));
	bool (*associate_class)(AIBinder *, const AIBinder_Class *);
	void (*dec_strong)(AIBinder *);
	int32_t (*prepare)(AIBinder *, AParcel **);
	int32_t (*transact)(AIBinder *, uint32_t, AParcel **, AParcel **, uint32_t);
	void (*parcel_delete)(AParcel *);
	int32_t (*write_int32)(AParcel *, int32_t);
	int32_t (*write_float)(AParcel *, float);
	int32_t (*write_binder)(AParcel *, AIBinder *);
	int32_t (*read_int32)(const AParcel *, int32_t *);
	int32_t (*read_binder)(const AParcel *, AIBinder **);
	int32_t (*read_status)(const AParcel *, AStatus **);
	bool (*status_ok)(const AStatus *);
	int32_t (*status_exception)(const AStatus *);
	int32_t (*status_status)(const AStatus *);
	void (*status_delete)(AStatus *);
} nb;

#define HAL_SERVICE             "android.hardware.vibrator.IVibrator/default"
#define HAL_MANAGER             "android.hardware.vibrator.IVibratorManager/default"
/* their methods (stable AIDL: frozen, in the order of IVibrator.aidl and IVibratorManager.aidl, from 1) */
#define V_GET_CAPABILITIES      1
#define V_OFF                   2
#define V_ON                    3               /* (int timeoutMs, IVibratorCallback) */
#define V_PERFORM               4               /* (Effect, EffectStrength, IVibratorCallback) -> int ms */
#define V_GET_SUPPORTED_EFFECTS 5               /* -> Effect[] */
#define V_SET_AMPLITUDE         6               /* (float) */
#define M_GET_VIBRATOR_IDS      2               /* -> int[] */
#define M_GET_VIBRATOR          3               /* (int) -> IVibrator */
#define CAP_AMPLITUDE_CONTROL   4
#define EFFECT_CLICK            0
#define EFFECT_TICK             2
#define STRENGTH_LIGHT          0
#define STRENGTH_MEDIUM         1
#define STRENGTH_STRONG         2
#define EX_TRANSACTION_FAILED   (-129)          /* (this file's: the call did not get there) */
#define DEAD_OBJECT             (-32)           /* (binder_status_t: -EPIPE) */

static AIBinder *hal;
static AIBinder_Class *hal_class, *manager_class;
static int32_t hal_caps;
static uint32_t hal_effects;                    /* a bit for each of Effect's first 32 the HAL has */
static char hal_name[96];

static void *cls_create(void *args) { return args; }
static void cls_destroy(void *data) { (void)data; }
static int32_t
cls_transact(AIBinder *b, uint32_t code, const AParcel *in, AParcel *out)
{
	(void)b, (void)code, (void)in, (void)out;
	return -38;                             /* STATUS_UNKNOWN_TRANSACTION (-ENOSYS): no one calls these */
}

static bool
hal_library(void)
{
	void *lib = dlopen("libbinder_ndk.so", RTLD_NOW);

	if (lib == NULL) {
		say("hal: no libbinder_ndk: %s\n", dlerror());
		return false;
	}
#define SYM(field, name) (*(void **)&nb.field = dlsym(lib, name))
	SYM(check_service, "AServiceManager_checkService");
	SYM(is_declared, "AServiceManager_isDeclared");         /* (Android 12 and up: optional) */
	SYM(class_define, "AIBinder_Class_define");
	SYM(associate_class, "AIBinder_associateClass");
	SYM(dec_strong, "AIBinder_decStrong");
	SYM(prepare, "AIBinder_prepareTransaction");
	SYM(transact, "AIBinder_transact");
	SYM(parcel_delete, "AParcel_delete");
	SYM(write_int32, "AParcel_writeInt32");
	SYM(write_float, "AParcel_writeFloat");
	SYM(write_binder, "AParcel_writeStrongBinder");
	SYM(read_int32, "AParcel_readInt32");
	SYM(read_binder, "AParcel_readStrongBinder");
	SYM(read_status, "AParcel_readStatusHeader");
	SYM(status_ok, "AStatus_isOk");
	SYM(status_exception, "AStatus_getExceptionCode");
	SYM(status_status, "AStatus_getStatus");
	SYM(status_delete, "AStatus_delete");
#undef SYM
	if (!nb.check_service || !nb.class_define || !nb.associate_class || !nb.dec_strong || !nb.prepare ||
	    !nb.transact || !nb.parcel_delete || !nb.write_int32 || !nb.write_float || !nb.write_binder ||
	    !nb.read_int32 || !nb.read_binder || !nb.read_status || !nb.status_ok || !nb.status_exception ||
	    !nb.status_status || !nb.status_delete) {
		say("hal: libbinder_ndk lacks what is needed\n");
		return false;
	}
	hal_class = nb.class_define("android.hardware.vibrator.IVibrator", cls_create, cls_destroy, cls_transact);
	manager_class = nb.class_define("android.hardware.vibrator.IVibratorManager", cls_create, cls_destroy,
	    cls_transact);
	return hal_class != NULL && manager_class != NULL;
}

/* the arguments of a call: each an int, a float or a null binder (a callback the HAL is not given) */
struct arg { char kind; int32_t i; float f; };
#define A_INT(v)                ((struct arg){ 'i', (v), 0 })
#define A_FLOAT(v)              ((struct arg){ 'f', 0, (v) })
#define A_NULL                  ((struct arg){ 'n', 0, 0 })

/*
 * One call of the binder's method code: 0 if it was done, with the reply's parcel in *reply (the caller's to delete)
 * where reply is not NULL; else the exception or status the HAL answered (negative), or EX_TRANSACTION_FAILED.
 */
static int32_t
call(AIBinder *binder, uint32_t code, int nargs, const struct arg *args, AParcel **reply)
{
	AParcel *in = NULL, *out = NULL;
	AStatus *status = NULL;
	int32_t r;

	if ((r = nb.prepare(binder, &in)) != 0) {
		return r < 0 ? r : EX_TRANSACTION_FAILED;
	}
	for (int i = 0; i < nargs; i++) {
		r = args[i].kind == 'i' ? nb.write_int32(in, args[i].i) : args[i].kind == 'f' ? nb.write_float(in, args[i].f) :
		    nb.write_binder(in, NULL);
		if (r != 0) {
			nb.parcel_delete(in);
			return EX_TRANSACTION_FAILED;
		}
	}
	if ((r = nb.transact(binder, code, &in, &out, 0)) != 0) {      /* (the parcel in is taken, whatever comes of it) */
		return r < 0 ? r : EX_TRANSACTION_FAILED;
	}
	if (nb.read_status(out, &status) != 0 || status == NULL) {
		nb.parcel_delete(out);
		return EX_TRANSACTION_FAILED;
	}
	r = nb.status_ok(status) ? 0 : nb.status_exception(status) != 0 ? nb.status_exception(status) :
	    nb.status_status(status) != 0 ? nb.status_status(status) : EX_TRANSACTION_FAILED;
	nb.status_delete(status);
	if (r == 0 && reply != NULL) {
		*reply = out;
	} else {
		nb.parcel_delete(out);
	}
	return r;
}

static int32_t
call_int(AIBinder *binder, uint32_t code, int nargs, const struct arg *args, int32_t *value)
{
	AParcel *reply = NULL;
	int32_t r = call(binder, code, nargs, args, &reply);

	if (r == 0) {
		r = nb.read_int32(reply, value) == 0 ? 0 : EX_TRANSACTION_FAILED;
		nb.parcel_delete(reply);
	}
	return r;
}

/* an int[] reply: how many of them are read into values (at most max), or a negative error */
static int32_t
call_ints(AIBinder *binder, uint32_t code, int nargs, const struct arg *args, int32_t *values, int32_t max)
{
	AParcel *reply = NULL;
	int32_t n = 0, r = call(binder, code, nargs, args, &reply);

	if (r != 0) {
		return r;
	}
	if (nb.read_int32(reply, &n) != 0 || n < 0) {
		n = 0;
	}
	for (int32_t i = 0; i < n && i < max; i++) {
		if (nb.read_int32(reply, &values[i]) != 0) {
			n = i;
			break;
		}
	}
	nb.parcel_delete(reply);
	return n < max ? n : max;
}

/* the HAL's vibrator, from servicemanager: IVibrator/default, or IVibratorManager/default's first */
static AIBinder *
hal_find(void)
{
	AIBinder *b;
	/* (declared in the vendor's manifest: there will be one once its process has started, a few seconds at most) */
	bool declared = nb.is_declared == NULL || nb.is_declared(HAL_SERVICE) || nb.is_declared(HAL_MANAGER);

	for (int tries = 0; tries < (declared ? 50 : 1); tries++) {
		if (tries != 0) {
			usleep(100000);
		}
		if ((b = nb.check_service(HAL_SERVICE)) != NULL) {
			if (nb.associate_class(b, hal_class)) {
				snprintf(hal_name, sizeof(hal_name), "%s", HAL_SERVICE);
				return b;
			}
			say("hal: %s is not an IVibrator\n", HAL_SERVICE);
			nb.dec_strong(b);
			return NULL;
		}
		if ((b = nb.check_service(HAL_MANAGER)) != NULL) {
			int32_t ids[8];
			AParcel *reply = NULL;
			AIBinder *v = NULL;

			if (!nb.associate_class(b, manager_class) || call_ints(b, M_GET_VIBRATOR_IDS, 0, NULL, ids, 8) <= 0 ||
			    call(b, M_GET_VIBRATOR, 1, (struct arg[]){ A_INT(ids[0]) }, &reply) != 0) {
				say("hal: %s gives no vibrator\n", HAL_MANAGER);
				nb.dec_strong(b);
				return NULL;
			}
			(void)nb.read_binder(reply, &v);
			nb.parcel_delete(reply);
			nb.dec_strong(b);
			if (v == NULL || !nb.associate_class(v, hal_class)) {
				say("hal: %s's vibrator %d is not an IVibrator\n", HAL_MANAGER, ids[0]);
				if (v != NULL) {
					nb.dec_strong(v);
				}
				return NULL;
			}
			snprintf(hal_name, sizeof(hal_name), "%s, vibrator %d", HAL_MANAGER, ids[0]);
			return v;
		}
	}
	return NULL;
}

/* a call of the vibrator's; where the HAL's process died (and came back), the call again on the new one */
static int32_t
hal_call(uint32_t code, int nargs, const struct arg *args, int32_t *value)
{
	for (int again = 0;; again++) {
		int32_t r = value != NULL ? call_int(hal, code, nargs, args, value) : call(hal, code, nargs, args, NULL);
		AIBinder *b;

		if (r != DEAD_OBJECT || again != 0 || (b = hal_find()) == NULL) {
			return r;
		}
		say("hal: the HAL's process is gone; again on its new one\n");
		nb.dec_strong(hal);
		hal = b;
	}
}

static bool
hal_open(void)
{
	int32_t effects[32], n, r;

	if (!hal_library()) {
		return false;
	}
	if ((hal = hal_find()) == NULL) {
		say("hal: Android has no vibrator HAL (%s, %s)\n", HAL_SERVICE, HAL_MANAGER);
		return false;
	}
	if ((r = call_int(hal, V_GET_CAPABILITIES, 0, NULL, &hal_caps)) != 0) {
		say("hal: %s does not answer (%d): not used\n", hal_name, r);
		nb.dec_strong(hal);
		hal = NULL;
		return false;
	}
	n = call_ints(hal, V_GET_SUPPORTED_EFFECTS, 0, NULL, effects, 32);
	for (int32_t i = 0; i < n; i++) {
		if (effects[i] >= 0 && effects[i] < 32) {
			hal_effects |= 1u << effects[i];
		}
	}
	can = ((hal_effects & (1u << EFFECT_CLICK)) ? GSI_HAPTIC_CAN_EFFECTS : 0) |
	    ((hal_caps & CAP_AMPLITUDE_CONTROL) ? GSI_HAPTIC_CAN_STRENGTH : 0);
	say("hal: %s: capabilities 0x%x, effects 0x%x: taps %s, vibrations %s\n", hal_name, hal_caps, hal_effects,
	    (can & GSI_HAPTIC_CAN_EFFECTS) ? (hal_effects & (1u << EFFECT_TICK)) ? "its TICK and CLICK" : "its CLICK" :
	    "a short vibration", (can & GSI_HAPTIC_CAN_STRENGTH) ? "at Darwin's strength" : "at the HAL's own");
	return true;
}

static void
hal_tap(uint32_t peak, char *how, size_t size)
{
	int32_t r;

	if (can & GSI_HAPTIC_CAN_EFFECTS) {
		int effect = peak < LOUD_ENOUGH && (hal_effects & (1u << EFFECT_TICK)) ? EFFECT_TICK : EFFECT_CLICK;
		int strength = peak < LOUD_ENOUGH / 3 ? STRENGTH_LIGHT : peak < 2 * 32767 / 3 ? STRENGTH_MEDIUM :
		    STRENGTH_STRONG;
		int32_t ms = 0;

		r = hal_call(V_PERFORM, 3, (struct arg[]){ A_INT(effect), A_INT(strength), A_NULL }, &ms);
		if (r == 0) {
			snprintf(how, size, "%s, strength %d (%d ms)", effect == EFFECT_TICK ? "TICK" : "CLICK", strength, ms);
			return;
		}
		if (r == DEAD_OBJECT) {
			/* (its process ended and no other is there yet: nothing said against its effects, which the next tap asks for) */
			snprintf(how, size, "nothing: the HAL is gone");
			return;
		}
		/* (an effect or strength it says it has and has not: short vibrations from now on) */
		say("hal: perform(%d, %d) refused (%d): taps are short vibrations from now on\n", effect, strength, r);
		can &= ~GSI_HAPTIC_CAN_EFFECTS;
	}
	r = hal_call(V_ON, 2, (struct arg[]){ A_INT(TAP_MS), A_NULL }, NULL);
	if (r == 0 && (can & GSI_HAPTIC_CAN_STRENGTH)) {
		(void)hal_call(V_SET_AMPLITUDE, 1, (struct arg[]){ A_FLOAT(strength_for(peak)) }, NULL);
	}
	snprintf(how, size, "on(%d)%s", TAP_MS, r == 0 ? "" : " REFUSED");
}

static bool
hal_vibrate(bool on, float strength)
{
	int32_t r;

	if (!on) {
		return hal_call(V_OFF, 0, NULL, NULL) == 0;
	}
	r = hal_call(V_ON, 2, (struct arg[]){ A_INT(VIBRATE_MS), A_NULL }, NULL);
	if (r == 0 && (can & GSI_HAPTIC_CAN_STRENGTH)) {
		(void)hal_call(V_SET_AMPLITUDE, 1, (struct arg[]){ A_FLOAT(strength) }, NULL);
	}
	if (r != 0) {
		say("hal: on(%d) refused (%d)\n", VIBRATE_MS, r);
	}
	return r == 0;
}

/* ---- ff: an input device's force feedback ------------------------------------------------------------------------ */

static int ff_fd = -1;
static struct ff_effect ff_effect;
static bool ff_gain;
static char ff_name[64];

#define LONG_BITS               (8 * sizeof(long))
#define BIT(bits, n)            (((bits)[(n) / LONG_BITS] >> ((n) % LONG_BITS)) & 1)

static bool
ff_open(void)
{
	for (int i = 0; i < 64 && ff_fd < 0; i++) {
		char path[32];
		unsigned long bits[(FF_MAX + LONG_BITS) / LONG_BITS] = { 0 };
		int fd, type;

		snprintf(path, sizeof(path), "/dev/input/event%d", i);
		if ((fd = open(path, O_RDWR | O_CLOEXEC)) < 0) {
			continue;
		}
		if (ioctl(fd, EVIOCGBIT(EV_FF, sizeof(bits)), bits) < 0) {
			close(fd);
			continue;
		}
		type = BIT(bits, FF_CONSTANT) ? FF_CONSTANT : BIT(bits, FF_RUMBLE) ? FF_RUMBLE : BIT(bits, FF_PERIODIC) ?
		    FF_PERIODIC : -1;
		if (type < 0) {
			close(fd);
			continue;
		}
		ff_gain = BIT(bits, FF_GAIN);
		memset(ff_name, 0, sizeof(ff_name));
		(void)ioctl(fd, EVIOCGNAME(sizeof(ff_name) - 1), ff_name);
		memset(&ff_effect, 0, sizeof(ff_effect));
		ff_effect.type = (uint16_t)type;
		ff_effect.id = -1;
		ff_effect.replay.length = TAP_MS;
		if (type == FF_CONSTANT) {
			ff_effect.u.constant.level = 0x7fff;
		} else if (type == FF_RUMBLE) {
			ff_effect.u.rumble.strong_magnitude = 0xffff;
			ff_effect.u.rumble.weak_magnitude = 0xffff;
		} else {
			ff_effect.u.periodic.waveform = FF_SINE;
			ff_effect.u.periodic.period = 6;        /* ms: about 170 Hz, a phone's linear motor */
			ff_effect.u.periodic.magnitude = 0x7fff;
		}
		if (ioctl(fd, EVIOCSFF, &ff_effect) < 0) {
			say("ff: %s (\"%s\") refuses an effect: %s\n", path, ff_name, strerror(errno));
			close(fd);
			continue;
		}
		ff_fd = fd;
		can = GSI_HAPTIC_CAN_STRENGTH;
		say("ff: %s, \"%s\": %s%s\n", path, ff_name, type == FF_CONSTANT ? "FF_CONSTANT" : type == FF_RUMBLE ?
		    "FF_RUMBLE" : "FF_PERIODIC", ff_gain ? ", FF_GAIN" : "");
	}
	if (ff_fd < 0) {
		say("ff: no input device with force feedback\n");
	}
	return ff_fd >= 0;
}

static bool
ff_send(uint16_t code, int32_t value)
{
	struct input_event ev = { .type = EV_FF, .code = code, .value = value };

	return write(ff_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev);
}

static bool
ff_play(int ms, float strength)
{
	int16_t level = (int16_t)(0x7fff * strength);

	ff_effect.replay.length = (uint16_t)ms;
	if (ff_effect.type == FF_CONSTANT) {
		ff_effect.u.constant.level = level;
	} else if (ff_effect.type == FF_RUMBLE) {
		ff_effect.u.rumble.strong_magnitude = ff_effect.u.rumble.weak_magnitude = (uint16_t)(0xffff * strength);
	} else {
		ff_effect.u.periodic.magnitude = level;
	}
	if (ff_gain) {
		(void)ff_send(FF_GAIN, (int32_t)(0xffff * strength));
	}
	return ioctl(ff_fd, EVIOCSFF, &ff_effect) == 0 && ff_send((uint16_t)ff_effect.id, 1);
}

/* ---- leds and timed: sysfs ---------------------------------------------------------------------------------------- */

#define LEDS                    "/sys/class/leds/vibrator"
#define TIMED                   "/sys/class/timed_output/vibrator/enable"

static bool
put(const char *path, int value)
{
	char text[16];
	int fd = open(path, O_WRONLY | O_CLOEXEC), n = snprintf(text, sizeof(text), "%d\n", value);
	bool done = fd >= 0 && write(fd, text, (size_t)n) == n;

	if (fd >= 0) {
		close(fd);
	}
	return done;
}

static bool
leds_open(void)
{
	if (access(LEDS "/activate", W_OK) != 0 || access(LEDS "/duration", W_OK) != 0) {
		say("leds: no %s/activate and duration\n", LEDS);
		return false;
	}
	say("leds: %s\n", LEDS);
	return true;
}

static bool
leds_play(int ms)
{
	if (ms == 0) {
		return put(LEDS "/activate", 0);
	}
	return put(LEDS "/duration", ms) && put(LEDS "/activate", 1);
}

static bool
timed_open(void)
{
	if (access(TIMED, W_OK) != 0) {
		say("timed: no %s\n", TIMED);
		return false;
	}
	say("timed: %s\n", TIMED);
	return true;
}

/* ---- whichever plays ---------------------------------------------------------------------------------------------- */

static void
motor_tap(uint32_t peak, char *how, size_t size)
{
	switch (by) {
	case GSI_HAPTIC_BY_HAL:
		hal_tap(peak, how, size);
		return;
	case GSI_HAPTIC_BY_FF:
		snprintf(how, size, "%d ms at %.2f%s", TAP_MS, (double)strength_for(peak),
		    ff_play(TAP_MS, strength_for(peak)) ? "" : " REFUSED");
		return;
	case GSI_HAPTIC_BY_LEDS:
		snprintf(how, size, "%d ms%s", TAP_MS, leds_play(TAP_MS) ? "" : " REFUSED");
		return;
	case GSI_HAPTIC_BY_TIMED:
		snprintf(how, size, "%d ms%s", TAP_MS, put(TIMED, TAP_MS) ? "" : " REFUSED");
		return;
	}
}

/* a vibration started, or asked for again (VIBRATE_MS from now), or (on false) stopped */
static bool
motor_vibrate(bool on, float strength)
{
	switch (by) {
	case GSI_HAPTIC_BY_HAL:
		return hal_vibrate(on, strength);
	case GSI_HAPTIC_BY_FF:
		return on ? ff_play(VIBRATE_MS, strength) : ff_send((uint16_t)ff_effect.id, 0);
	case GSI_HAPTIC_BY_LEDS:
		return leds_play(on ? VIBRATE_MS : 0);
	case GSI_HAPTIC_BY_TIMED:
		return put(TIMED, on ? VIBRATE_MS : 0);
	}
	return false;
}

static void
motor_strength(float strength)
{
	if (by == GSI_HAPTIC_BY_HAL && (can & GSI_HAPTIC_CAN_STRENGTH)) {
		(void)hal_call(V_SET_AMPLITUDE, 1, (struct arg[]){ A_FLOAT(strength) }, NULL);
	} else if (by == GSI_HAPTIC_BY_FF && ff_gain) {
		(void)ff_send(FF_GAIN, (int32_t)(0xffff * strength));
	}
}

static int
motor_open(const char *only)
{
	static const char *const names[] = { "", "hal", "ff", "leds", "timed" };
	bool (*const open_by[])(void) = { NULL, hal_open, ff_open, leds_open, timed_open };

	for (int i = GSI_HAPTIC_BY_HAL; i <= GSI_HAPTIC_BY_TIMED; i++) {
		if ((only == NULL || strcmp(only, names[i]) == 0) && open_by[i]()) {
			return i;
		}
	}
	return GSI_HAPTIC_BY_NONE;
}

/* ---- Darwin's waveforms: taps and vibrations (haptic.c serve()) -------------------------------------------------- */

static uint64_t heard_us;               /* when the last write that was not silence came */
static uint64_t quiet_us;               /* when the last write that was silence came */
static uint64_t onset_us;               /* when Darwin's last waveform began: the first write not silence after a pause */
static uint32_t heard_peak;             /* the largest sample of that waveform, or since the last look */
static uint32_t onset_frames;           /* how much of that waveform has been heard, in frames from its first loud one */
static unsigned taps, vibrations, strange;

static void
heard(const struct gsi_haptic_msg *m)
{
	uint64_t now = now_us();
	bool onset;

	if (m->op == GSI_HAPTIC_QUIET) {
		quiet_us = now;
		return;
	}
	onset = heard_us == 0 || quiet_us > heard_us || now - heard_us >= ACTIVE_US;
	if (onset) {
		onset_us = now;
		heard_peak = 0;
		onset_frames = 0;
	}
	onset_frames += m->a[1] - (onset && m->a[2] < m->a[1] ? m->a[2] : 0);
	heard_us = now;
	heard_peak = m->a[0] > heard_peak ? m->a[0] : heard_peak;
}

/*
 * A call of the motor's, begun at `before`, is over: now. What Darwin wrote meanwhile waits to be read, so that time is no
 * pause of its waveform's -- a HAL that answers after 40 ms made two taps of one, and ended a vibration that went on.
 */
static uint64_t
called(uint64_t before)
{
	const uint64_t now = now_us();

	if (quiet_us <= heard_us) {
		heard_us += now - before;
	}
	return now;
}

static void
serve(int fd)
{
	enum { IDLE, TAP, VIBRATE } state = IDLE;
	uint64_t since = 0, tap_onset = 0, followed = 0, renewed = 0;
	float playing = 0;

	for (;;) {
		uint64_t now = now_us();
		bool active = heard_us != 0 && now - heard_us < ACTIVE_US;
		uint32_t peak = heard_peak;
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int timeout;

		switch (state) {
		case IDLE:
		case TAP:
			/* a waveform that has begun is a tap, once its first milliseconds say how loud */
			if (active && onset_us != tap_onset && (onset_frames >= SETTLE_FRAMES || peak >= LOUD_ENOUGH ||
			    quiet_us > heard_us || now - onset_us >= SETTLE_US)) {
				char how[64] = "";

				motor_tap(peak, how, sizeof(how));
				state = TAP;
				since = called(now);
				tap_onset = onset_us;
				if (++taps + vibrations <= TOLD_EVENTS) {
					say("tap %u: Darwin's waveform peaks at %u of 32768: %s, %llu us after its first write\n",
					    taps, peak, how, (unsigned long long)(since - onset_us));
				}
				break;
			}
			if (state == TAP && active && quiet_us < tap_onset && now - since > TAP_US) {
				/* one that goes on without a pause: a vibration, as strong as Darwin's waveform */
				playing = strength_for(peak);
				if (motor_vibrate(true, playing)) {
					state = VIBRATE;
					since = followed = renewed = now;
					(void)called(now);
					heard_peak = 0;
					if (taps + ++vibrations <= TOLD_EVENTS) {
						say("vibration %u: Darwin goes on playing (peak %u): at %.2f\n", vibrations, peak,
						    (double)playing);
					}
				}
			} else if (state == TAP && !active && now - since > TAP_US) {
				state = IDLE;
			}
			break;
		case VIBRATE:
			if (!active) {
				(void)motor_vibrate(false, 0);
				state = IDLE;
				if (taps + vibrations <= TOLD_EVENTS) {
					say("vibration %u: Darwin stopped after %llu ms, and so does the motor\n", vibrations,
					    (unsigned long long)(now - since) / 1000);
				}
				break;
			}
			if (now - followed >= FOLLOW_US) {
				float s = strength_for(peak);

				followed = now;
				heard_peak = 0;
				if (peak != 0 && (s > playing + 0.06f || s + 0.06f < playing)) {
					motor_strength(s);
					playing = s;
					now = called(now);
				}
			}
			if (now - renewed >= RENEW_US) {
				renewed = now;
				(void)motor_vibrate(true, playing);
				(void)called(now);
			}
			break;
		}
		/* a look every 2 ms while there is something to decide; else only when the kernel says something */
		timeout = state == IDLE && !(active && onset_us != tap_onset) ? -1 : 2;
		if (poll(&pfd, 1, timeout) < 0 && errno != EINTR) {
			break;
		}
		if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
			struct gsi_haptic_msg m;
			ssize_t n = recv(fd, &m, sizeof(m), MSG_DONTWAIT);

			if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
				break;                          /* darwin-launcher is gone */
			}
			if (n == (ssize_t)sizeof(m) && m.magic == GSI_HAPTIC_MAGIC && (m.op == GSI_HAPTIC_SOUND || m.op == GSI_HAPTIC_QUIET)) {
				heard(&m);
			} else if (n > 0) {
				strange++;
			}
		}
	}
	if (state == VIBRATE) {
		(void)motor_vibrate(false, 0);
	}
	say("the end: %u taps and %u vibrations played%s\n", taps, vibrations,
	    strange != 0 ? " (and messages not understood)" : "");
}

/* ---- -t: by hand ---------------------------------------------------------------------------------------------------- */

static int
test(void)
{
	char how[64] = "";

	motor_tap(32767, how, sizeof(how));
	say("-t: a tap: %s\n", how);
	sleep(1);
	say("-t: a vibration of 400 ms: %s\n", motor_vibrate(true, 1.0f) ? "started" : "REFUSED");
	usleep(400000);
	say("-t: %s\n", motor_vibrate(false, 0) ? "stopped" : "the stop REFUSED");
	return 0;
}

int
main(int argc, char **argv)
{
	const char *only = NULL;
	bool by_hand = false;
	int opt;

	while ((opt = getopt(argc, argv, "tb:")) != -1) {
		switch (opt) {
		case 't': by_hand = true; break;
		case 'b': only = optarg; break;
		default:
			fputs("usage: darwin-hapticd [-t] [-b hal|ff|leds|timed]\n", stderr);
			return 2;
		}
	}
	signal(SIGPIPE, SIG_IGN);
	by = motor_open(only);
	say("%s%s\n", by == GSI_HAPTIC_BY_NONE ? "no motor found: " : "the motor: ", by_names[by]);
	if (by_hand) {
		return by == GSI_HAPTIC_BY_NONE ? 1 : test();
	}
	struct gsi_haptic_msg hello = { .magic = GSI_HAPTIC_MAGIC, .op = GSI_HAPTIC_HELLO, .a = { (uint32_t)by, can, 0, 0 } };

	if (send(GSI_HAPTIC_HAPTICD_FD, &hello, sizeof(hello), MSG_NOSIGNAL) != (ssize_t)sizeof(hello)) {
		say("the launcher's socket (descriptor %d): %s\n", GSI_HAPTIC_HAPTICD_FD, strerror(errno));
		return 1;
	}
	if (by == GSI_HAPTIC_BY_NONE) {
		return 0;
	}
	serve(GSI_HAPTIC_HAPTICD_FD);
	return 0;
}

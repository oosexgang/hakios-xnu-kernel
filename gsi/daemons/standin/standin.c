/*
 * darwin-standin: what Android's native services ask of its framework, answered where there is no framework (the GSI,
 * gsi/image: no zygote, so no system_server).
 *
 * The audio server, the camera server and others are processes of their own that init starts, but some of what they
 * do at their start is asked of system_server's services, and they wait for those for ever: the audio server's policy
 * links to the death of "activity" (AudioPolicyService::UidPolicy::registerSelf(), ActivityManager::linkToDeath())
 * before it publishes media.audio_policy, so that without it nobody can play or record anything; a client's
 * permission check waits ten seconds for "permission" before it gives up. This process registers both names with the
 * service manager and answers what the native side asks of them -- the transactions of libbinder's hand-written
 * proxies (IActivityManager.h, IPermissionController.h), whose numbers follow the first methods of the framework's
 * AIDL files and are kept so for them:
 *
 *   activity     a uid observer registered and unregistered (nothing will ever be said to it); every uid active, its
 *                process state the top's (PROCESS_STATE_TOP), every permission granted; the rest answered with
 *                no exception and nothing
 *   permission   every permission granted, every operation allowed (MODE_ALLOWED), no packages
 *   sensor_privacy  no sensor's privacy toggle on, none supported, listeners taken and never told (each of its
 *                calls answered with no exception and a 0: libsensorprivacy's AIDL, whose methods return booleans
 *                or nothing; the audio server's policy asks it before it publishes itself too)
 *   appops       every operation allowed: a 0 after no exception is MODE_ALLOWED for checkOperation and
 *                checkAudioOperation, and noteOperation's and startOperation's reply read on (IAppOpsService.h) is
 *                zeros too -- the audio server asks it for every track it makes, and while it waited for it (five
 *                seconds a try) its watchdog ended it
 *   package_native  no name for any uid -- an empty one for each it is asked about: the media metrics service takes
 *                the first of them without looking whether there is one (UidInfo::getCachedInfo(), names[0]), and with
 *                none died of it (SIGSEGV) twice each time darwin-launcher started, a tombstone each -- no installers,
 *                no playback capture allowed (an empty array): the audio server's dump and its media package manager
 *                ask it, and wait as for appops
 *   permission_checker  every permission granted and every operation allowed (PERMISSION_GRANTED and MODE_ALLOWED are
 *                both 0): the camera server checks each client's through it and waited ten seconds a call for it
 *   media.camera.proxy  the camera server's CameraServiceProxy: no camera disabled, no rotate-and-crop or autoframing
 *                override (all 0); without it the camera server takes every camera for disabled by the device's policy
 *   processinfo  every process asked about in the top state, with the best out-of-memory score (0): the camera server
 *                ranks its clients by them before it opens a camera, and failed every open without them
 *                (IProcessInfoService.h's proxy wants arrays as long as the pids it sent, or it takes the reply for
 *                none)
 *   scheduling_policy  what system_server's SchedulingPolicyService does, done: the thread asked for gets SCHED_FIFO at
 *                the priority asked (1 to 3, as there; reset on fork), where it is a thread of the process named. The
 *                audio server asks it for every fast track and its fast mixer -- and libmediautils' requestPriority()
 *                waits for it for ever, a second a try, inside the thread that would play: without it nothing played
 *                or was heard at all
 *   android.frameworks.stats.IStats/default  the vendor's atoms of statistics (reportVendorAtom, one way) taken and
 *                dropped; its version 2, as the framework's manifest declares it. system_server serves it, and the
 *                vendor's processes wait for it for ever (AServiceManager_waitForService, "Waited one second for
 *                android.frameworks.stats.IStats/default" a second): the Pixel 7's camera provider waited in its main
 *                thread, before it registered, so that the camera server listed no camera and the torch had none;
 *                its fingerprint HAL, twoshay, gxp_logging and trusty_metricsd likewise. VINTF-stable, as the
 *                framework's own is: libbinder refuses the vendor's side a call of a binder of the system's stability
 *
 * Every process here is the machine's (darwin-launcher's, and Android's own daemons): there is nobody to say no to.
 * Where a name is taken already -- a phone whose own framework runs, the test instance started under it -- that one is
 * left alone and said so.
 *
 *   darwin-standin             (init's, from darwin.rc; as root in the GSI's domain, which may add these names)
 */
#include <dlfcn.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>

#define say(...)                fprintf(stderr, "darwin-standin: " __VA_ARGS__)

#define FIRST_CALL              1u
/* IActivityManager.h */
#define AM_REGISTER_UID_OBSERVER_FOR_UIDS       (FIRST_CALL + 3)
#define AM_IS_UID_ACTIVE                        (FIRST_CALL + 6)
#define AM_GET_UID_PROCESS_STATE                (FIRST_CALL + 7)
#define AM_CHECK_PERMISSION                     (FIRST_CALL + 8)
#define PROCESS_STATE_TOP                       2
#define PERMISSION_GRANTED                      0
/* IPermissionController.h */
#define PC_CHECK_PERMISSION                     (FIRST_CALL + 0)
#define PC_NOTE_OP                              (FIRST_CALL + 1)
#define PC_GET_PACKAGES_FOR_UID                 (FIRST_CALL + 2)
#define PC_IS_RUNTIME_PERMISSION                (FIRST_CALL + 3)
#define PC_GET_PACKAGE_UID                      (FIRST_CALL + 4)
#define MODE_ALLOWED                            0
/* ISchedulingPolicyService.h (libmediautils) */
#define SP_REQUEST_PRIORITY                     (FIRST_CALL + 0)
#define SP_PRIORITY_MIN                         1
#define SP_PRIORITY_MAX                         3
/* IProcessInfoService.h */
#define PI_GET_STATES                           (FIRST_CALL + 0)
#define PI_GET_STATES_AND_SCORES                (FIRST_CALL + 1)
#define PI_LONGEST                              4096
/* IPackageManagerNative.aidl */
#define PN_GET_NAMES_FOR_UIDS                   (FIRST_CALL + 0)
/* android/frameworks/stats/IStats.aidl (stable AIDL: its version and hash at the codes every such interface has) */
#define ST_REPORT_VENDOR_ATOM                   (FIRST_CALL + 0)
#define ST_GET_INTERFACE_VERSION                0x00fffffeu
#define ST_GET_INTERFACE_HASH                   0x00fffffdu
#define ST_VERSION                              2

typedef struct AIBinder AIBinder;
typedef struct AIBinder_Class AIBinder_Class;
typedef struct AParcel AParcel;
typedef int32_t binder_status_t;
typedef uint32_t transaction_code_t;

static struct {
	AIBinder_Class *(*class_define)(const char *, void *(*)(void *), void (*)(void *),
	    binder_status_t (*)(AIBinder *, transaction_code_t, const AParcel *, AParcel *));
	AIBinder *(*binder_new)(const AIBinder_Class *, void *);
	AIBinder *(*check_service)(const char *);
	int32_t (*add_service)(AIBinder *, const char *);
	void (*decref)(AIBinder *);
	void (*mark_vintf)(AIBinder *);         /* (may be missing: then no stand-in the vendor's side calls) */
	binder_status_t (*write_i32)(AParcel *, int32_t);
	binder_status_t (*write_string)(AParcel *, const char *, int32_t);
	binder_status_t (*write_binder)(AParcel *, AIBinder *);
	binder_status_t (*read_i32)(const AParcel *, int32_t *);
	bool (*set_threads)(uint32_t);
	void (*start_pool)(void);
	void (*join_pool)(void);
} nb;

static void *
created(void *args)
{
	return args;
}

static void
destroyed(void *data)
{
	(void)data;
}

static binder_status_t
activity(AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)binder;
	(void)in;
	nb.write_i32(out, 0);   /* (no exception) */
	switch (code) {
	case AM_REGISTER_UID_OBSERVER_FOR_UIDS:
		return nb.write_binder(out, NULL);
	case AM_IS_UID_ACTIVE:
		return nb.write_i32(out, 1);
	case AM_GET_UID_PROCESS_STATE:
		return nb.write_i32(out, PROCESS_STATE_TOP);
	case AM_CHECK_PERMISSION:
		return nb.write_i32(out, PERMISSION_GRANTED);
	default:
		return 0;
	}
}

static binder_status_t
permission(AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)binder;
	(void)in;
	nb.write_i32(out, 0);   /* (no exception) */
	switch (code) {
	case PC_CHECK_PERMISSION:
		return nb.write_i32(out, 1);
	case PC_NOTE_OP:
		return nb.write_i32(out, MODE_ALLOWED);
	case PC_GET_PACKAGES_FOR_UID:
		return nb.write_i32(out, 0);
	case PC_IS_RUNTIME_PERMISSION:
		return nb.write_i32(out, 0);
	case PC_GET_PACKAGE_UID:
		return nb.write_i32(out, 0);
	default:
		return 0;
	}
}

static binder_status_t
nothing(AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)binder;
	(void)code;
	(void)in;
	nb.write_i32(out, 0);   /* (no exception) */
	return nb.write_i32(out, 0);
}

static binder_status_t
package(AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
	int32_t n = 0, uid;

	(void)binder;
	if (code != PN_GET_NAMES_FOR_UIDS || nb.read_i32(in, &n) != 0 || n < 0 || n > PI_LONGEST) {
		return nothing(binder, code, in, out);
	}
	for (int32_t i = 0; i < n; i++) {
		(void)nb.read_i32(in, &uid);
	}
	nb.write_i32(out, 0);   /* (no exception) */
	nb.write_i32(out, n);
	for (int32_t i = 0; i < n; i++) {
		/* "": a String16 of no characters -- its length, then its terminator padded to four bytes */
		nb.write_i32(out, 0);
		nb.write_i32(out, 0);
	}
	return 0;
}

static binder_status_t
scheduling(AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
	int32_t pid = 0, tid = 0, prio = 0, r = 0;
	char task[64];

	(void)binder;
	if (code == SP_REQUEST_PRIORITY && nb.read_i32(in, &pid) == 0 && nb.read_i32(in, &tid) == 0 &&
	    nb.read_i32(in, &prio) == 0) {
		struct sched_param sp = { .sched_priority = prio };

		snprintf(task, sizeof(task), "/proc/%d/task/%d", pid, tid);
		if (prio < SP_PRIORITY_MIN || prio > SP_PRIORITY_MAX || access(task, F_OK) != 0) {
			r = -1;
		} else if (sched_setscheduler(tid, SCHED_FIFO | SCHED_RESET_ON_FORK, &sp) != 0) {
			r = -errno;
			say("SCHED_FIFO %d for %d of %d: %s\n", prio, tid, pid, strerror(errno));
		}
	}
	nb.write_i32(out, 0);   /* (no exception) */
	return nb.write_i32(out, r);
}

static binder_status_t
processinfo(AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
	int32_t n = 0, pid;

	(void)binder;
	if ((code != PI_GET_STATES && code != PI_GET_STATES_AND_SCORES) || nb.read_i32(in, &n) != 0 || n < 0 ||
	    n > PI_LONGEST) {
		nb.write_i32(out, 0);
		return nb.write_i32(out, 0);
	}
	for (int32_t i = 0; i < n; i++) {
		(void)nb.read_i32(in, &pid);
	}
	nb.write_i32(out, 0);   /* (no exception) */
	nb.write_i32(out, n);
	for (int32_t i = 0; i < n; i++) {
		nb.write_i32(out, PROCESS_STATE_TOP);
	}
	if (code == PI_GET_STATES_AND_SCORES) {
		nb.write_i32(out, n);
		for (int32_t i = 0; i < n; i++) {
			nb.write_i32(out, 0);
		}
	}
	return nb.write_i32(out, 0);    /* (the status: OK) */
}

static binder_status_t
stats(AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
	switch (code) {
	case ST_REPORT_VENDOR_ATOM:     /* (one way: nothing goes back) */
		return 0;
	case ST_GET_INTERFACE_VERSION:
		nb.write_i32(out, 0);   /* (no exception) */
		return nb.write_i32(out, ST_VERSION);
	case ST_GET_INTERFACE_HASH:
		nb.write_i32(out, 0);
		return nb.write_string(out, "", 0);
	default:
		return nothing(binder, code, in, out);
	}
}

/*
 * VINTF: a stand-in the vendor's processes call, marked as a @VintfStability stub marks itself; the service manager
 * then adds it only under a name a VINTF manifest declares (it says "Found ... in framework VINTF manifest").
 */
static int
stand_in(const char *name, const char *descriptor,
    binder_status_t (*transact)(AIBinder *, transaction_code_t, const AParcel *, AParcel *), bool vintf)
{
	AIBinder *there = nb.check_service(name);

	if (there != NULL) {
		nb.decref(there);
		say("\"%s\" is there already (the phone's own framework): left alone\n", name);
		return 0;
	}
	if (vintf && nb.mark_vintf == NULL) {
		say("\"%s\" not stood in for: libbinder_ndk has no AIBinder_markVintfStability\n", name);
		return 0;
	}
	AIBinder_Class *c = nb.class_define(descriptor, created, destroyed, transact);
	AIBinder *b = c != NULL ? nb.binder_new(c, NULL) : NULL;
	if (b != NULL && vintf) {
		nb.mark_vintf(b);
	}
	const int32_t r = b != NULL ? nb.add_service(b, name) : -1;
	if (r != 0) {
		say("\"%s\" could not be added (%d)%s\n", name, r, vintf ? ": not declared in a VINTF manifest?" : "");
		return 0;
	}
	say("\"%s\" stood in for (%s%s)\n", name, descriptor, vintf ? ", VINTF-stable" : "");
	return 1;
}

int
main(void)
{
	void *lib = dlopen("libbinder_ndk.so", RTLD_NOW);

	if (lib == NULL) {
		say("no libbinder_ndk: %s\n", dlerror());
		return 1;
	}
#define SYM(field, name) (*(void **)&nb.field = dlsym(lib, name))
	SYM(class_define, "AIBinder_Class_define");
	SYM(binder_new, "AIBinder_new");
	SYM(check_service, "AServiceManager_checkService");
	SYM(add_service, "AServiceManager_addService");
	SYM(decref, "AIBinder_decStrong");
	SYM(mark_vintf, "AIBinder_markVintfStability");
	SYM(write_i32, "AParcel_writeInt32");
	SYM(write_string, "AParcel_writeString");
	SYM(write_binder, "AParcel_writeStrongBinder");
	SYM(read_i32, "AParcel_readInt32");
	SYM(set_threads, "ABinderProcess_setThreadPoolMaxThreadCount");
	SYM(start_pool, "ABinderProcess_startThreadPool");
	SYM(join_pool, "ABinderProcess_joinThreadPool");
#undef SYM
	if (nb.class_define == NULL || nb.binder_new == NULL || nb.check_service == NULL || nb.add_service == NULL ||
	    nb.decref == NULL || nb.write_i32 == NULL || nb.write_string == NULL || nb.write_binder == NULL ||
	    nb.read_i32 == NULL || nb.set_threads == NULL || nb.start_pool == NULL || nb.join_pool == NULL) {
		say("libbinder_ndk lacks what is needed\n");
		return 1;
	}
	nb.set_threads(2);
	nb.start_pool();
	const int added = stand_in("activity", "android.app.IActivityManager", activity, false) +
	    stand_in("permission", "android.os.IPermissionController", permission, false) +
	    stand_in("sensor_privacy", "android.hardware.ISensorPrivacyManager", nothing, false) +
	    stand_in("appops", "com.android.internal.app.IAppOpsService", nothing, false) +
	    stand_in("package_native", "android.content.pm.IPackageManagerNative", package, false) +
	    stand_in("scheduling_policy", "android.os.ISchedulingPolicyService", scheduling, false) +
	    stand_in("permission_checker", "android.permission.IPermissionChecker", nothing, false) +
	    stand_in("media.camera.proxy", "android.hardware.ICameraServiceProxy", nothing, false) +
	    stand_in("processinfo", "android.os.IProcessInfoService", processinfo, false) +
	    stand_in("android.frameworks.stats.IStats/default", "android.frameworks.stats.IStats", stats, true);
	if (added == 0) {
		say("nothing to stand in for: the end\n");
		return 0;
	}
	nb.join_pool();
	return 0;
}

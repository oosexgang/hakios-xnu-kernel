/*
 * libdarwin-locationd.dylib: corrections inside locationd, through dyld's interposing (1, 2, 4) and
 * patches of a few words of its own code, each checked against this build first (3, 5). With
 * /private/var/root/locd.debug present, its stderr goes to /private/var/root/locd.err -- run it under
 * OS_ACTIVITY_DT_MODE=1 (launchctl setenv) to read its os_log.
 *
 * 1. A client that is already gone. When a process connects to locationd, CLDaemonClient registration
 *    asks for the client's executable path with proc_pidpath_audittoken() (from the connection's audit
 *    token) to make its clientKeyPath. If the process has exited by then -- here a dozen daemons crash on
 *    start and are restarted, over and over (safetyalertsd, fileindexerd, ...) and some of them have
 *    just connected -- the call fails (the token's pid/pidversion no longer name a process), locationd
 *    logs "Couldn't get information from PID for DaemonClient registration. Defaulting natural identity
 *    to nullCKP." and goes on down a path that is plainly not exercised on a phone: it strlen()s the path
 *    it did not get (SIGSEGV, far 0: locationd's own 0x5787c, called from the registration at 0x39278), or
 *    a dispatch block of the half-made client is run after it was freed (pc = ASCII bytes, SIGBUS on a heap
 *    address). Three locationd deaths in one boot, each right after a client's. Answered here: when the
 *    real call finds no process, the path is a stand-in, so the registration takes its ordinary course and
 *    the dead client's connection is closed the ordinary way. A process that exists gets its true path.
 *
 * 2. Which way locationd talks to gpsd. CoreGPS.isAvailable() decides it: true -> CoreGPS's NSXPC client,
 *    false -> the legacy libxpc one. gpsd here serves NSXPC (its preference UseLegacyLibXpc is 0), and
 *    locationd, left to CoreGPS's default, chose libxpc: gpsd logged "received an undecodable message for
 *    proxy 0 (no exported object to receive message). Dropping message." for every request, dropped the
 *    client and exited. The preferences that steer isAvailable (domain com.apple.coregps,
 *    ForceCoreGPSAvailable / UseLegacyLibXpc) live in /private/var and come back from the store only when
 *    a run ends in order; this does not depend on them.
 */
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <mach/mach.h>
#include <math.h>
#include <sys/sysctl.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>

#include "../../../userland/include/board/uapi/motion.h"

extern int proc_pidpath_audittoken(audit_token_t *token, void *buffer, uint32_t buffersize);
extern bool $s7CoreGPS11isAvailableSbyF(void) __asm__("_$s7CoreGPS11isAvailableSbyF");

static void
note(const char *fmt, int a, int b)
{
	static FILE *f;
	if (!f && !(f = fopen("/private/var/root/darwin_locationd.log", "a"))) return;
	if (ftell(f) > 64 * 1024) return;
	struct timeval tv;
	gettimeofday(&tv, NULL);
	fprintf(f, "%ld ", (long)tv.tv_sec);
	fprintf(f, fmt, a, b);
	fputc('\n', f);
	fflush(f);
}

static int
hk_proc_pidpath_audittoken(audit_token_t *token, void *buffer, uint32_t buffersize)
{
	static const char stand_in[] = "/usr/libexec/darwin-client-gone";
	int r = proc_pidpath_audittoken(token, buffer, buffersize);

	if (r > 0 || buffer == NULL || buffersize <= sizeof(stand_in))
		return r;
	note("#hklocd,pidpath,failed,pid,%d,pidversion,%d,stand-in", token ? (int)token->val[5] : -1,
	    token ? (int)token->val[7] : -1);
	memcpy(buffer, stand_in, sizeof(stand_in));
	return (int)(sizeof(stand_in) - 1);
}

static bool
hk_coregps_is_available(void)
{
	static int said;
	if (!said++) note("#hklocd,CoreGPS.isAvailable,forced,%d%d", 1, 0);
	return true;
}

/*
 * 3. The check that actually dies. locationd's 0x5787c answers "is this bundle path one of the system
 *    LocationBundles?": strlen([bundlePath UTF8String]) against a static list of four paths, with no test
 *    for nil. For a client whose registration ended in nullCKP the path is nil, UTF8String NULL, strlen
 *    faults (far 0). Two words of it, in this build only (24B119: the words are compared first):
 *      0x578cc  cmp x21, x22          -> cbz x0, 0x57940  (no C string: return w0, which is then 0: "no")
 *      0x578d0  b.eq 0x57930 (empty)  -> nop              (the list is filled once and never empty)
 *    The stand-in path above does not reach this: a stand-in names no bundle, so the key stays null.
 *
 * 5. The GNSS fix's multi-constellation test. Every fix from gpsd passes locationd's GNSS integrity
 *    monitor (0x101746f58, "#imag"), whose part at 0x101746b98 counts the satellites heard per
 *    constellation in the fix's measurement map and calls the fix fake when fewer than two GPS and fewer
 *    than two BeiDou satellites are in it ("multiConstFake,1"): the fix is held back ("yield gated",
 *    "@ClxGpsVendor, Fix, 0") and after thirty in a row the session is marked spoofed ("multicon_fail").
 *    That map is filled from the receiver's raw measurements, which Apple's baseband sends and a fix
 *    from the modem's own engine (or from our device library) does not carry, so every fix fails it. The
 *    monitor already skips the test once a fix has passed it (prevFixValid, byte 0x62); here it is
 *    skipped always:
 *      0x101746fc8  tbnz w8, #0, 0x101746fec  -> b 0x101746fec
 *    Its other tests -- position and altitude plausibility, the cell cross-check, the time checks -- stay.
 *
 * 6. The compass. locationd makes one at 0x100ae9d04: CLCompass7, "Compass for AOP", where its capability mask says
 *    the motion sensors are an iPhone's sensor processor's (bits 5 or 6: 0x100233a84) -- a compass that takes the
 *    processor's own fused report (vendor events of {0xff0c, 8}, 108 bytes: its attitude, the calibrated field and
 *    its accuracy) and nothing else -- and CLCompass6, "Legacy compass", otherwise (0x10081ac44: where there is a
 *    magnetometer), which works from the raw accelerometer, gyroscope and magnetometer services. Here those are the
 *    phone's sensors as backboardd's HID services ({0xff00, 3 / 9 / 0xa}, inject.c, boot-arg sensors=1) and there
 *    is no sensor processor to fuse them, so the legacy one is made:
 *      0x100ae9d1c  cbz w0, 0x100ae9d48  -> b 0x100ae9d48
 *    Only the compass's choice: the mask itself, read in many other places, stays as it is.
 *
 * 7. The device's motion. CLCompass6 takes the direction of gravity from CLDeviceMotion's fusion of the accelerometer
 *    and the gyroscope (mode 3; without it no sample reaches its calibrator and no heading is sent), and apps take
 *    CMDeviceMotion from the same place. CLDeviceMotion::enableSensorFusionWithMode (0x1011ea748) builds each mode on
 *    the sensor processor's fusion -- CLSensorFusionService6AxisSPU, 9AxisSPU, the gyroscope's on the SPU -- where the
 *    capability mask says there is one (bits 4, 5, 9), and on the application processor otherwise
 *    (CLSensorFusionServiceLegacy, 9Axis: CLAccelerometer and CLGyro, from the raw services {0xff00, 3} and
 *    {0xff00, 9} that backboardd has here). There is no sensor processor here, so every mode is built on ours:
 *      0x1011ea958  tbnz w0, #4, ...  -> b 0x1011ea964   (6 axes: neither SPU branch)
 *      0x1011ea9b8  tbnz w0, #5, ...  -> nop             (9 axes)
 *      0x1011eaaa4, 0x1011eb224, 0x1011e9bf0  tbnz w0, #9, ...  -> nop   (the gyroscope alone, in its three places)
 *    Stopping a mode picks its object from its own fields, not from the mask: nothing else to change.
 *
 * 9. Fitness tracking. Whether locationd counts steps at all (CLMotionCoprocessor's byte 0x493, the step notifier's
 *    "enabled") is decided at 0x1003cb744: the Fitness Tracking switch AND the device's activation ("#SystemState,
 *    Companion, Enabled, 1, DeviceActivated, 0, allowed, 0"). This phone is not activated with Apple and cannot be,
 *    so without this every step is thrown away and CMPedometer answers "not authorized" (105). Only that decision
 *    takes the device as activated -- the byte itself, which other parts of locationd read, stays what it is:
 *      0x1003cb7a0  ldrb w23, [x19, #0x79]  -> mov w23, #1
 *
 * What locationd does not need. Its start used to hang in knots of its singletons, each silo waiting on
 * another's (CLLocationController and CLGnssProvider, the simulated-location question, CLDataProtectionManager)
 * and more often under OS_ACTIVITY_DT_MODE; three patches here cut them. They were the kernel's: iOS 27's
 * libdispatch marks its word about the owner of an inner queue with NOTE_WL_DISCOVER_HINT, which xnu-12377 did
 * not know, so the hint's knote stayed armed as "woken" and that thread's next wait for a queue returned at
 * once, with the queue not its own (bsd/kern/kern_event.c). With that fixed, locationd starts as it is, on
 * all seven cores, with or without OS_ACTIVITY_DT_MODE.
 */
struct patch {
	const char *what;
	uint64_t vmaddr;           /* in locationd's own image, unslid */
	uint32_t n;
	uint32_t was[10], now[10];
};
static const struct patch patches[] = {
	{ "bundlecheck", 0x1000578ccULL, 2, { 0xeb1602bf, 0x54000300 }, { 0xb40003a0, 0xd503201f } },
	{ "multiconst",  0x101746fc8ULL, 1, { 0x37000128 },             { 0x14000009 } },
	{ "legacycompass", 0x100ae9d1cULL, 1, { 0x34000160 },           { 0x1400000b } },
	{ "fusion6",     0x1011ea958ULL, 1, { 0x37202800 },             { 0x14000003 } },
	{ "fusion9",     0x1011ea9b8ULL, 1, { 0x37281100 },             { 0xd503201f } },
	{ "gyroonly1",   0x1011eaaa4ULL, 1, { 0x37481100 },             { 0xd503201f } },
	{ "gyroonly2",   0x1011eb224ULL, 1, { 0x37480480 },             { 0xd503201f } },
	{ "gyroonly3",   0x1011e9bf0ULL, 1, { 0x37480280 },             { 0xd503201f } },
	{ "fitnessactivated", 0x1003cb7a0ULL, 1, { 0x3941e677 },        { 0x52800037 } },
	/*
	 * CLOrientationNotifier::sendConfiguration, locationd's own copy: with no driver interface for the sensor processor
	 * (our orientation service has no registry entry: userland/userland/src/coremotion_fix.h says it all) it returns
	 * without sending instead of calling through NULL -- the 3 set once in w3 and stored from there leaves room for the
	 * test (cbz x0 to its return, 0x1004a7ba0, where a sent configuration goes as well).
	 */
	{ "orientationconfig", 0x1004a7af4ULL, 10,
	  { 0x52800068, 0xf90013e8, 0xf940c260, 0xf9400008, 0xf9405108, 0x9100b7e2, 0x9100b7e4, 0x910083e5, 0x52800401, 0x52800063 },
	  { 0x52800063, 0xf90013e3, 0xf940c260, 0xb4000500, 0xf9400008, 0xf9405108, 0x9100b7e2, 0x9100b7e4, 0x910083e5, 0x52800401 } },
};

static intptr_t locationd_slide;
static bool locationd_found;

static void
apply_patches(void)
{
	const struct mach_header *mh = NULL;
	intptr_t slide = 0;

	/* locationd's own image, found by name: with libraries inserted, index 0 need not be it */
	for (uint32_t i = 0, n = _dyld_image_count(); i < n; i++) {
		const char *name = _dyld_get_image_name(i);
		if (name && strcmp(name, "/usr/libexec/locationd") == 0) {
			mh = _dyld_get_image_header(i);
			slide = _dyld_get_image_vmaddr_slide(i);
			break;
		}
	}
	if (mh == NULL) {
		note("#hklocd,patch,locationd image not found,%d%d", 0, 0);
		return;
	}
	locationd_slide = slide;
	locationd_found = true;
	for (size_t k = 0; k < sizeof(patches) / sizeof(patches[0]); k++) {
		const struct patch *p = &patches[k];
		size_t size = p->n * sizeof(uint32_t);
		uint64_t at = p->vmaddr + (uint64_t)slide;
		/* every word is compared first: another build is left alone */
		if (memcmp((const void *)(uintptr_t)at, p->was, size) != 0) {
			note("#hklocd,patch,not this build,%d,word0,%x", (int)k, (int)((const uint32_t *)(uintptr_t)at)[0]);
			continue;
		}
		vm_address_t page = (vm_address_t)(at & ~(uint64_t)(vm_page_size - 1));
		vm_size_t len = (vm_size_t)(((at + size + vm_page_size - 1) & ~(uint64_t)(vm_page_size - 1)) - page);
		if (vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
			note("#hklocd,patch,vm_protect failed,%d%d", (int)k, 0);
			continue;
		}
		memcpy((void *)(uintptr_t)at, p->now, size);
		vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
		sys_icache_invalidate((void *)(uintptr_t)at, size);
		note("#hklocd,patch,applied,%d,words,%d", (int)k, (int)p->n);
	}
}

/*
 * 4. fairplayd. When locationd starts, CLHarvestController (crowd-sourced Wi-Fi/cell data for Apple's
 *    servers) sets up a FairPlay session -- obfuscated FairPlay client code compiled into locationd that
 *    sends a MIG request straight to com.apple.fairplayd.versioned with mach_msg. fairplayd.H2 here opens
 *    the kernel's MiniFairPlay and exits 0 at once (104 starts in one boot, launchd then holds it back),
 *    so the request is never received; the port's queue in launchd is full and the send blocks for good.
 *    spindump: CLHarvestControllerSilo "blocked by turnstile waiting for launchd.ios [1] send port name
 *    com.apple.fairplayd.versioned", the main thread and the other silos waiting on it, and every client
 *    of locationd (CLLocationManager's synchronous calls first) hanging behind them. The service is
 *    looked up with bootstrap_look_up; for fairplayd that lookup now fails at once (unknown service), so
 *    the FairPlay client gets its error immediately instead of a send that never returns. GPS needs none
 *    of it: FairPlay is how locationd signs what it sends to Apple.
 */
extern kern_return_t bootstrap_look_up(mach_port_t bp, const char *service_name, mach_port_t *sp);

static kern_return_t
hk_bootstrap_look_up(mach_port_t bp, const char *service_name, mach_port_t *sp)
{
	if (service_name && strstr(service_name, "fairplayd") != NULL) {
		static int said;
		if (said++ < 3) note("#hklocd,bootstrap_look_up,fairplayd,refused,%d%d", said, 0);
		if (sp) *sp = MACH_PORT_NULL;
		return 1102; /* BOOTSTRAP_UNKNOWN_SERVICE */
	}
	return bootstrap_look_up(bp, service_name, sp);
}

/*
 * 8. Steps. An iPhone's step count is its sensor processor's: CLMotionCoprocessor (the singleton at 0x10259bf80) takes the
 *    processor's packets apart into CLStepCountEntry records (0xc8 bytes each) and hands them on in
 *    notifyClientsWithBufferedData (0x1000085a8): a std::shared_ptr<std::vector<CLStepCountEntry>> -- a control block of
 *    0x30 bytes from typed operator new (descriptor 0x1081c00ed926357), its vtable 0x102425710, the vector in it --
 *    to 0x1000917f4 (which gives it to CLStepCountNotifier's block, when fitness tracking is on), and its own reference
 *    let go through 0x101831d58. From there everything is the system's: CLStepDistanceEstimator's distance and pace,
 *    CMStepArbitrator, the StepCountHistory table, CMPedometer's live updates and queries, the steps written to Health.
 *    iOS 27 has no step counter of its own on the application processor for a phone (PedNet's models are the AirPods'
 *    and the Watch's), so the phone's are given there, the way the processor's would be: the sensor hub's step counter
 *    (the kernel's, sysctl kern.darwin.motion: cumulative since the kernel started it), once a second when it has
 *    grown, on locationd's motion thread (its run loop, 0x10259e938), as the processor's packets are. A record says the
 *    cumulative count (the estimator takes the difference; after locationd starts, its first record counts nothing),
 *    the time of the last step and the start of the walk, the stride in metres and the cadence (steps a second), and
 *    the time walked; floors 0 (no barometer); workout type 0x1a, as the processor's.
 */
#define STEP_ENTRY_SIZE         0xc8
#define STEP_TYPE_DESCRIPTOR    0x1081c00ed926357ull
static const struct {
	uint64_t vmaddr;
	uint32_t word;
} step_marks[] = {
	{ 0x1000085bcULL, 0x946ccbd9 },         /* bl operator new(0x30, the descriptor) */
	{ 0x100008614ULL, 0x94022478 },         /* bl 0x1000917f4 */
	{ 0x10000861cULL, 0x9460a5cf },         /* bl 0x101831d58 */
	{ 0x100051328ULL, 0xf9449e68 },         /* ldr x8, [x19, #0x938]: the motion thread's run loop */
};

static struct {
	uint32_t seen;                  /* the kernel's sample count last taken */
	uint32_t steps;                 /* the cumulative count last given */
	double last_step, walk_start, active, cadence;
	uint32_t given, refused;
} steps_state;

static void
steps_give(uint32_t count, double now, double first, double cadence, double stride, double active)
{
	void *(*typed_new)(size_t, uint64_t) = (void *(*)(size_t, uint64_t))dlsym(RTLD_DEFAULT, "_ZnwmSt19__type_descriptor_t");
	void *(*plain_new)(size_t) = (void *(*)(size_t))dlsym(RTLD_DEFAULT, "_Znwm");
	uintptr_t slide = (uintptr_t)locationd_slide;
	void *mc = *(void **)(slide + 0x10259bf80ULL);
	void (*hand_on)(void *, void *) = (void (*)(void *, void *))(slide + 0x1000917f4ULL);
	void (*release)(void *) = (void (*)(void *))(slide + 0x101831d58ULL);
	uint64_t *control;
	uint8_t *entry;
	void *shared[2];

	if (mc == NULL || typed_new == NULL || plain_new == NULL) {
		if (steps_state.refused++ < 3) note("#hklocd,steps,no coprocessor object yet,%d,%d", mc != NULL, typed_new != NULL);
		return;
	}
	control = typed_new(0x30, STEP_TYPE_DESCRIPTOR);
	entry = plain_new(STEP_ENTRY_SIZE);
	memset(entry, 0, STEP_ENTRY_SIZE);
	memcpy(entry + 0x00, &now, 8);                  /* timestamp: the last step */
	memcpy(entry + 0x08, &now, 8);                  /* startTime */
	memcpy(entry + 0x10, &first, 8);                /* firstStepTime: the walk's start */
	memcpy(entry + 0x18, &count, 4);                /* count: cumulative */
	memcpy(entry + 0x28, &stride, 8);               /* rawDistance: the stride, metres */
	memcpy(entry + 0x60, &cadence, 8);              /* currentCadence, steps a second */
	memcpy(entry + 0x68, &active, 8);               /* activeTime, seconds */
	{
		uint32_t workout = 0x1a;

		memcpy(entry + 0xa4, &workout, 4);
	}
	control[0] = (uint64_t)(slide + 0x102425710ULL);   /* __shared_ptr_emplace<vector<CLStepCountEntry>>'s vtable */
	control[1] = 0;                                     /* (shared owners - 1: ours) */
	control[2] = 0;
	control[3] = (uint64_t)entry;                       /* the vector: begin, end, capacity */
	control[4] = (uint64_t)(entry + STEP_ENTRY_SIZE);
	control[5] = (uint64_t)(entry + STEP_ENTRY_SIZE);
	shared[0] = &control[3];
	shared[1] = control;
	hand_on(mc, shared);
	release(control);
	if (steps_state.given++ < 5 || steps_state.given % 100 == 0) {
		note("#hklocd,steps,given,%u,cadence x100,%d", count, (int)(cadence * 100));
	}
}

static void
steps_tick(void)
{
	struct darwin_motion m;
	size_t size = sizeof(m);
	struct darwin_motion_sample *s;
	uint32_t count;
	double now, dt, cadence, stride;

	if (sysctlbyname("kern.darwin.motion", &m, &size, NULL, 0) != 0 || size != sizeof(m) || m.version != 3) {
		return;
	}
	s = &m.sample[DARWIN_MOTION_STEPS];
	{
		/* diagnostics: with /private/var/root/steps.test present, its number is the step counter (a test without walking) */
		FILE *test = fopen("/private/var/root/steps.test", "r");
		unsigned fake = 0;

		if (test != NULL) {
			if (fscanf(test, "%u", &fake) == 1) {
				float f = (float)fake;

				memcpy(&s->v[0], &f, 4);
				s->count = fake + 1;
			}
			fclose(test);
		}
	}
	if (s->count == steps_state.seen) {
		return;
	}
	/*
	 * Where the record goes: the global at 0x10259e938 points at the motion thread's run loop, and is nil until locationd
	 * has made that thread; steps_give() needs the coprocessor object too, which comes later still. A count already there
	 * five seconds after locationd started, with the first still nil, ended locationd at this load (SIGSEGV, far 0: four
	 * times in a row as the GSI booted, 17.12). Until both are there nothing is given and the count is not taken as seen:
	 * the next second looks again, the count being cumulative.
	 */
	CFRunLoopRef *motion = *(CFRunLoopRef **)((uintptr_t)locationd_slide + 0x10259e938ULL);
	CFRunLoopRef loop = motion != NULL ? *motion : NULL;
	void *coprocessor = *(void **)((uintptr_t)locationd_slide + 0x10259bf80ULL);

	if (loop == NULL || coprocessor == NULL) {
		static int told;

		if (told++ == 0) {
			note("#hklocd,steps,not yet: motion thread %d coprocessor object %d", loop != NULL, coprocessor != NULL);
		}
		return;
	}
	steps_state.seen = s->count;
	{
		float f;

		memcpy(&f, &s->v[0], 4);
		count = f > 0 ? (uint32_t)(f + 0.5f) : 0;
	}
	now = CFAbsoluteTimeGetCurrent();
	if (count <= steps_state.steps && steps_state.last_step != 0) {
		steps_state.steps = count;              /* (the counter started again: the estimator takes it as a restart) */
		return;
	}
	dt = steps_state.last_step != 0 ? now - steps_state.last_step : 0;
	if (steps_state.last_step == 0 || dt > 10) {
		steps_state.walk_start = now;           /* a new walk after ten seconds still */
		cadence = 0;
	} else {
		cadence = dt > 0 ? (count - steps_state.steps) / dt : 0;
		cadence = cadence > 4 ? 4 : cadence;
		steps_state.active += dt;
	}
	/* the stride from the cadence, as a first guess (the estimator calibrates it against the pace and GPS) */
	stride = 0.35 + 0.2 * (cadence > 0 ? cadence : 1.8);
	stride = stride < 0.5 ? 0.5 : stride > 1.2 ? 1.2 : stride;
	steps_state.steps = count;
	steps_state.last_step = now;
	steps_state.cadence = cadence;
	{
		double first = steps_state.walk_start, active = steps_state.active;

		CFRunLoopPerformBlock(loop, kCFRunLoopDefaultMode, ^{ steps_give(count, now, first, cadence, stride, active); });
		CFRunLoopWakeUp(loop);
	}
}

static void
steps_start(void)
{
	dispatch_source_t timer;
	uintptr_t slide = (uintptr_t)locationd_slide;

	if (!locationd_found) {
		return;
	}
	for (size_t i = 0; i < sizeof(step_marks) / sizeof(step_marks[0]); i++) {
		if (*(const uint32_t *)(slide + step_marks[i].vmaddr) != step_marks[i].word) {
			note("#hklocd,steps,not this build,%d,%x", (int)i, *(const uint32_t *)(slide + step_marks[i].vmaddr));
			return;
		}
	}
	timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_queue_create("redwood.steps", NULL));
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 10);
	dispatch_source_set_event_handler(timer, ^{ steps_tick(); });
	dispatch_resume(timer);
}

__attribute__((constructor)) static void
init(void)
{
	if (strcmp(getprogname(), "locationd") != 0)
		return;
	/* diagnostics: with the flag file present, stderr (os_log under OS_ACTIVITY_DT_MODE) goes to a file */
	if (access("/private/var/root/locd.debug", F_OK) == 0) {
		int fd = open("/private/var/root/locd.err", O_WRONLY | O_CREAT | O_APPEND, 0644);
		if (fd >= 0) { dup2(fd, 2); close(fd); }
	}
	apply_patches();
	steps_start();          /* (the phone's step counter, as the sensor processor's: 8 above) */
}

__attribute__((used)) static const struct { const void *replacement, *replacee; } interposed[]
	__attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)hk_proc_pidpath_audittoken, (const void *)proc_pidpath_audittoken },
	{ (const void *)hk_coregps_is_available, (const void *)$s7CoreGPS11isAvailableSbyF },
	{ (const void *)hk_bootstrap_look_up, (const void *)bootstrap_look_up },
};

/*
 * CoreBluetooth's barrier, bounded (linked into libhakios-statusbar.dylib, which etc/inject.conf gives every
 * application). -[CBXpcConnection _sendBarrier] waits on a semaphore, for ever, until bluetoothd has taken the
 * connection's messages; this phone's bluetoothd says "No bluetooth on this device" and takes none. UIKit calls it from
 * an application's main thread as the application goes to the background (an observer of
 * -[UIApplication _applicationDidEnterBackground]'s notification): Settings, put in the background at boot, stopped
 * there for good -- white when it came back, deaf to touches, its main thread 59 s and more in
 * _dispatch_sema4_wait under _sendBarrier, 0 ms on a core (waitstack_app=Preferences, logs/121315-run.log).
 *
 * Now the original runs on a queue of its own and the caller waits for it 100 ms at most. While one is still stuck,
 * a later call does not start another (one thread waiting for ever at most, not one each time an application goes to
 * the background). Where bluetoothd answers, the barrier is done well within that, as it was.
 * Boot-arg cb_barrier=1: left as it is.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define CB_BARRIER_MS 100

static void (*cb_original)(id, SEL);
static atomic_bool cb_hooked, cb_stuck;
static atomic_uint cb_cut;

static void
cb_say(const char *what)
{
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

	if (fd >= 0) {
		dprintf(fd, "hakios: corebluetooth %s[%d]: %s\n", getprogname(), getpid(), what);
		close(fd);
	}
}

static void
cb_barrier_bounded(id self, SEL sel)
{
	dispatch_semaphore_t done;

	if (atomic_load(&cb_stuck)) {
		return;         /* (the last one still waits: bluetoothd is not answering) */
	}
	done = dispatch_semaphore_create(0);
	atomic_store(&cb_stuck, true);
	CFRetain((CFTypeRef)self);     /* (the connection kept for the queue's call, which may outlive the caller's wait) */
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		cb_original(self, sel);
		CFRelease((CFTypeRef)self);
		atomic_store(&cb_stuck, false);
		dispatch_semaphore_signal(done);
	});
	if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, CB_BARRIER_MS * NSEC_PER_MSEC)) != 0 &&
	    atomic_fetch_add(&cb_cut, 1) == 0) {
		cb_say("a barrier not done in 100 ms, gone on without it (bluetoothd does not answer)");
	}
}

static void
cb_hook(void)
{
	Class cls;
	Method method;

	if (atomic_load(&cb_hooked) || (cls = objc_getClass("CBXpcConnection")) == Nil) {
		return;
	}
	method = class_getInstanceMethod(cls, sel_registerName("_sendBarrier"));
	if (method == NULL || strcmp(method_getTypeEncoding(method), "v16@0:8") != 0 || atomic_exchange(&cb_hooked, true)) {
		return;
	}
	cb_original = (void (*)(id, SEL))method_setImplementation(method, (IMP)cb_barrier_bounded);
}

/* (CoreBluetooth may come in later than this library: each image the runtime has taken in is a chance for the class to
 * be there -- objc_addLoadImageFunc, after the runtime has read the image's classes, which dyld's own add-image
 * callback can come before) */
static void
cb_image_added(__unused const struct mach_header *header)
{
	cb_hook();
}

__attribute__((constructor))
static void
cb_barrier_init(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "cb_barrier=1") != NULL) {
		return;
	}
	cb_hook();
	if (!atomic_load(&cb_hooked)) {
		objc_addLoadImageFunc(cb_image_added);
	}
}

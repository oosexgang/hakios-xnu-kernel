/*
 * An access to a register that never comes back, named in the log (<sys/board/display.h>, darwin_mmio_watch()).
 *
 * A register whose block has no clock does not answer: the load waits for ever and its core with it (seen: a read of a display pipe the
 * firmware left idle, its clock gated by the hardware itself), while the other cores go on. So the drivers of such blocks say before an
 * access what it is (the GPU's and bsd/dev/board/video/display_scan.c in every get() and put(), the display's around each of its own), and it
 * is watched
 * from another core: one that has not come back after WATCH_MS is said in the log ("THE BUS HUNG"), where the host's run sees it and has the
 * loader, which still answers from its own core, restart the phone at once, not minutes later by the watchdog.
 *
 * One access at a time is remembered. Two drivers at it at once name each other's: the line is for a person to read, and says "to" one of them.
 */
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/systm.h>
#include <sys/board/display.h>
#include "log.h"

#define WATCH_MS        300
static volatile uint64_t watch_since;          /* mach_absolute_time() an access began, 0: none under way */
static volatile uint32_t watch_phys;
static const char *volatile watch_name;
static thread_call_t watch_call;

static void
watch_again(void)
{
	uint64_t interval;

	nanoseconds_to_absolutetime((uint64_t)WATCH_MS / 2 * NSEC_PER_MSEC, &interval);
	thread_call_enter_delayed(watch_call, mach_absolute_time() + interval);
}

static void
watch_tick(thread_call_param_t p0 __unused, thread_call_param_t p1 __unused)
{
	static uint32_t told_phys;
	const uint64_t since = watch_since, now = mach_absolute_time();
	uint64_t ns = 0;

	if (since != 0 && now > since) {
		absolutetime_to_nanoseconds(now - since, &ns);
		if (ns >= (uint64_t)WATCH_MS * NSEC_PER_MSEC && told_phys != watch_phys) {
			told_phys = watch_phys;
			darwin_say("mmio: THE BUS HUNG: the access to %s at %#x has not come back in %llu ms (its block's clock is off?)\n",
			    watch_name != NULL ? watch_name : "?", watch_phys, ns / NSEC_PER_MSEC);
		}
	}
	watch_again();
}

void
darwin_mmio_watch(const char *name, uint32_t phys)
{
	if (watch_call == NULL) {
		watch_call = thread_call_allocate_with_options(watch_tick, NULL, THREAD_CALL_PRIORITY_KERNEL, 0);
		if (watch_call != NULL) {
			watch_again();
		}
	}
	if (phys == 0) {
		watch_since = 0;
		return;
	}
	watch_name = name;
	watch_phys = phys;
	watch_since = mach_absolute_time();
}

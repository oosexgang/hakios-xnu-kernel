/*
 * A layer's drawables watched: how long a program waits for the next one, and a layer that gave none freed again.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/*
 * CAMetalLayer drawable deadlock recovery ("unstick"): apps/games using a 3-drawable pool can block inside
 * -nextDrawable when CAImageQueueCollect_ retains superseded images until the layer flushes. When -nextDrawable
 * stalls for >= 400 ms, toggling textureUsage via public selectors forces a queue flush so rendering resumes cleanly
 * instead of hitting watchdog aborts (0x8badf00d) or black frames. Boot-arg arcturus_unstick=0 / m2v_unstick=0 disables.
 */
static _Atomic uint64_t hmd_calls, hmd_got, hmd_nil, hmd_presented, hmd_waits, hmd_longest_us, hmd_unstuck;
static _Atomic uint64_t hmd_inflight_since;
static _Atomic int hmd_inflight_main;
static os_unfair_lock hmd_lock = OS_UNFAIR_LOCK_INIT;
static void *hmd_layer;         /* the layer whose call hmd_inflight_since times, retained while it does */
static IMP hmd_orig_next, hmd_orig_present, hmd_orig_present_at, hmd_orig_present_after;
static bool hmd_unstick_on = true;

static uint64_t
hmd_us(uint64_t ticks)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return ticks * tb.numer / tb.denom / 1000;
}

static id
hmd_next(id self, SEL cmd)
{
	uint64_t began = mach_absolute_time(), none = 0, us;
	bool mine = atomic_compare_exchange_strong(&hmd_inflight_since, &none, began);
	id drawable;

	if (mine) {
		atomic_store(&hmd_inflight_main, pthread_main_np());
		os_unfair_lock_lock(&hmd_lock);
		hmd_layer = (void *)CFRetain((CFTypeRef)self);
		os_unfair_lock_unlock(&hmd_lock);
	}
	drawable = ((id (*)(id, SEL))hmd_orig_next)(self, cmd);
	us = hmd_us(mach_absolute_time() - began);
	if (mine) {
		void *held;

		os_unfair_lock_lock(&hmd_lock);
		held = hmd_layer;
		hmd_layer = NULL;
		os_unfair_lock_unlock(&hmd_lock);
		atomic_store(&hmd_inflight_since, 0);
		CFRelease((CFTypeRef)held);     /* (the caller has the layer too: not its last reference) */
	}
	atomic_fetch_add(&hmd_calls, 1);
	if (us >= 4000) {
		atomic_fetch_add(&hmd_waits, 1);
	}
	for (uint64_t longest = atomic_load(&hmd_longest_us);
	     us > longest && !atomic_compare_exchange_weak(&hmd_longest_us, &longest, us);) {
	}
	if (drawable == nil) {
		atomic_fetch_add(&hmd_nil, 1);
		return drawable;
	}
	atomic_fetch_add(&hmd_got, 1);
	return drawable;
}

static void hmd_present(id self, SEL cmd) { atomic_fetch_add(&hmd_presented, 1); ((void (*)(id, SEL))hmd_orig_present)(self, cmd); }
static void hmd_present_at(id self, SEL cmd, CFTimeInterval t) { atomic_fetch_add(&hmd_presented, 1); ((void (*)(id, SEL, CFTimeInterval))hmd_orig_present_at)(self, cmd, t); }
static void hmd_present_after(id self, SEL cmd, CFTimeInterval t) { atomic_fetch_add(&hmd_presented, 1); ((void (*)(id, SEL, CFTimeInterval))hmd_orig_present_after)(self, cmd, t); }

static void
hmd_unstick(void *layer, uint64_t blocked_ms)
{
	SEL get = @selector(textureUsage), set = @selector(setTextureUsage:);
	id l = (__bridge id)layer;
	uint64_t n;

	if (![l respondsToSelector:get] || ![l respondsToSelector:set]) {
		return;
	}
	{
		NSUInteger usage = ((NSUInteger (*)(id, SEL))objc_msgSend)(l, get);

		((void (*)(id, SEL, NSUInteger))objc_msgSend)(l, set, usage ^ MTLTextureUsagePixelFormatView);
		((void (*)(id, SEL, NSUInteger))objc_msgSend)(l, set, usage);
	}
	n = atomic_fetch_add(&hmd_unstuck, 1) + 1;
	if (n <= 8 || n % 32 == 0) {
		hm_print("drawables: unstick #%llu after %llu ms%s\n", (unsigned long long)n,
		    (unsigned long long)blocked_ms, atomic_load(&hmd_inflight_main) ? " (main thread)" : "");
	}
}

static void
hmd_tick(void)
{
	static uint64_t last_unstick;
	uint64_t since = atomic_load(&hmd_inflight_since), now = mach_absolute_time(), blocked_ms = 0;
	void *layer;

	os_unfair_lock_lock(&hmd_lock);
	layer = hmd_layer != NULL ? (void *)CFRetain((CFTypeRef)hmd_layer) : NULL;
	os_unfair_lock_unlock(&hmd_lock);
	if (layer == NULL) {
		return;
	}
	if (since != 0 && now > since) {
		blocked_ms = hmd_us(now - since) / 1000;
	}
	if (hmd_unstick_on && blocked_ms >= 400 && (last_unstick == 0 || hmd_us(now - last_unstick) >= 1000000)) {
		last_unstick = now;
		hmd_unstick(layer, blocked_ms);
	}
	CFRelease((CFTypeRef)layer);
}

void
hmd_install(void)
{
	static bool done;
	Class layer = objc_getClass("CAMetalLayer"), drawable = objc_getClass("CAMetalDrawable");
	Method m;

	if (done || hm_window_server() || layer == Nil || drawable == Nil) {
		return;
	}
	done = true;
	hmd_unstick_on = !hm_boot_arg_set("m2v_unstick=0") && !hm_boot_arg_set("arcturus_unstick=0");
	if ((m = class_getInstanceMethod(layer, @selector(nextDrawable))) == NULL) {
		return;
	}
	hmd_orig_next = method_setImplementation(m, (IMP)hmd_next);
	if ((m = class_getInstanceMethod(drawable, @selector(present))) != NULL) {
		hmd_orig_present = method_setImplementation(m, (IMP)hmd_present);
	}
	if ((m = class_getInstanceMethod(drawable, @selector(presentAtTime:))) != NULL) {
		hmd_orig_present_at = method_setImplementation(m, (IMP)hmd_present_at);
	}
	if ((m = class_getInstanceMethod(drawable, @selector(presentAfterMinimumDuration:))) != NULL) {
		hmd_orig_present_after = method_setImplementation(m, (IMP)hmd_present_after);
	}
	{
		dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
		    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));

		dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC),
		    250 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC);
		dispatch_source_set_event_handler(timer, ^{ hmd_tick(); });
		dispatch_resume(timer);
	}
}

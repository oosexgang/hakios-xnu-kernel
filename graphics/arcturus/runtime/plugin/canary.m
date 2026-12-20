/*
 * A diagnostic: memory a program writes while the GPU still reads it.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/* /private/var/tmp/arcturus-engine-statics-exclude: the static groups' blocks kept out of them (render.hpp's kStatics*) */
unsigned
hm_statics_exclude(void)
{
	static uint32_t polls;
	static int v = 0;

	if ((__atomic_fetch_add(&polls, 1, __ATOMIC_RELAXED) & 127u) == 0) {
		FILE *f = fopen("/private/var/tmp/arcturus-engine-statics-exclude", "r");
		int n = 0;
		if (f != NULL) {
			if (fscanf(f, "%d", &n) != 1) n = 0;
			fclose(f);
		}
		if (n != v) hm_print("statics: blocks %d kept out of the static groups\n", n);
		__atomic_store_n(&v, n, __ATOMIC_RELAXED);
	}
	return (unsigned)__atomic_load_n(&v, __ATOMIC_RELAXED);
}

/* /private/var/tmp/arcturus-engine-statics: the static groups on (off by default: -[ArcturusCommandBuffer initWithDarwinQueue:]) */
BOOL
hm_statics_on(void)
{
	static uint32_t polls;
	static BOOL file;

	if ((__atomic_fetch_add(&polls, 1, __ATOMIC_RELAXED) & 127u) == 0) {
		__atomic_store_n(&file, access("/private/var/tmp/arcturus-engine-statics", F_OK) == 0, __ATOMIC_RELAXED);
	}
	return __atomic_load_n(&file, __ATOMIC_RELAXED);
}

BOOL
hm_canary_on(void)
{
	static int boot = -1;
	static uint32_t polls;
	static BOOL file;

	if (boot < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		boot = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_canary=1") != NULL;
	}
	if (boot) return YES;
	if ((__atomic_fetch_add(&polls, 1, __ATOMIC_RELAXED) & 2047u) == 0) {
		__atomic_store_n(&file, access("/private/var/tmp/arcturus-engine-canary", F_OK) == 0, __ATOMIC_RELAXED);
	}
	return __atomic_load_n(&file, __ATOMIC_RELAXED);
}

uint64_t
hm_canary_hash(const uint8_t *p, uint32_t n)
{
	uint64_t h = 1469598103934665603ull;

	for (uint32_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
	return h;
}

unsigned hm_canary_checked, hm_canary_changed;
struct hm_reuse hm_reuse[HM_REUSE_SLOTS];
pthread_mutex_t hm_reuse_lock = PTHREAD_MUTEX_INITIALIZER;
unsigned hm_reuse_checked, hm_reuse_racing;

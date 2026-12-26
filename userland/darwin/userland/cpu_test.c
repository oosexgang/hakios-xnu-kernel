/*
 * cpu_test: what a core of this phone does in a nanosecond, against what an ARMv8.2 core of its clock should -- the
 * numbers that say whether a slow SpringBoard is the processor's own speed or something of ours in its way (memory
 * mapped uncached, a cache level off, a trap where there should be none).
 *
 *   cpu_test [ROUNDS]       each measure ROUNDS times (3), as the scheduler puts the thread on one core or another
 *
 * For each round: the clock the core runs at (a chain of dependent adds, one a cycle), the cost of a timer read through
 * mach_absolute_time (which traps to the kernel here: the counter Apple's cores have is not on a Cortex-A78) and of
 * reading CNTVCT_EL0 directly, the latency of a load at each working-set size (a pointer chase, random order: L1 64 KB,
 * L2 512 KB, L3 2 MB on the SM7325, then DRAM), copy bandwidth, a cached objc_msgSend, and malloc/free of 64 bytes.
 * Then what memory costs the kernel: a page of fresh anonymous memory touched the first time (the fault, the zeroed
 * page, its mapping), the same pages touched again, and a 1 MB malloc written and freed (the large allocator's own
 * map and unmap) -- a compiler or a SpringBoard turn that builds much new is that, many times over.
 * A Cortex-A78 at 2.4 GHz: L1 ~1.7 ns, L2 ~5, L3 ~15, DRAM ~110; objc_msgSend ~2-3 ns; memcpy ~10 GB/s and more.
 * A first touch of a 16 KB page: 1.1 us on an M-series Mac, a 1 MB malloc written and freed 19 us there.
 * (EXTRA_BIN=$OBJ/cpu_test root26-darwin.sh, and a line of the job list)
 */
#include <mach/mach_time.h>
#include <sys/mman.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static mach_timebase_info_data_t tb;

static double
ns_since(uint64_t t0)
{
	return (double)(mach_absolute_time() - t0) * tb.numer / tb.denom;
}

/* (8 dependent adds an iteration, the loop's own two instructions beside them on other units) */
static double
clock_mhz(void)
{
	const uint64_t n = 20000000;
	uint64_t x = 1, t0 = mach_absolute_time();

	for (uint64_t i = 0; i < n; i++) {
		__asm__ volatile("add %0, %0, #1\n add %0, %0, #1\n add %0, %0, #1\n add %0, %0, #1\n"
		                 "add %0, %0, #1\n add %0, %0, #1\n add %0, %0, #1\n add %0, %0, #1" : "+r"(x));
	}
	return (double)(n * 8) / ns_since(t0) * 1000.0;
}

static double
timer_ns(int direct)
{
	const int n = 200000;
	uint64_t sum = 0, t0 = mach_absolute_time();

	for (int i = 0; i < n; i++) {
		uint64_t v;

		if (direct) {
			__asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(v));
		} else {
			v = mach_absolute_time();
		}
		sum += v;
	}
	(void)sum;
	return ns_since(t0) / n;
}

/* a random cycle through SIZE bytes, one pointer a 64-byte line */
static double
chase_ns(size_t size)
{
	const size_t lines = size / 64;
	uintptr_t *mem = NULL;
	size_t *order;
	uint64_t t0;
	const long steps = 4000000;

	if (posix_memalign((void **)&mem, 16384, size) != 0 || (order = malloc(lines * sizeof(size_t))) == NULL) {
		return -1;
	}
	for (size_t i = 0; i < lines; i++) order[i] = i;
	for (size_t i = lines - 1; i > 0; i--) {
		size_t j = (size_t)arc4random_uniform((uint32_t)(i + 1)), t = order[i];

		order[i] = order[j];
		order[j] = t;
	}
	for (size_t i = 0; i < lines; i++) {
		mem[order[i] * 8] = (uintptr_t)&mem[order[(i + 1) % lines] * 8];
	}
	uintptr_t p = (uintptr_t)&mem[order[0] * 8];

	for (size_t i = 0; i < lines; i++) p = *(uintptr_t *)p;   /* (warm) */
	t0 = mach_absolute_time();
	for (long i = 0; i < steps; i++) p = *(uintptr_t *)p;
	double ns = ns_since(t0) / steps;

	__asm__ volatile("" :: "r"(p));
	free(order);
	free(mem);
	return ns;
}

static double
copy_gbs(void)
{
	const size_t size = 32 << 20;
	char *a = malloc(size), *b = malloc(size);
	uint64_t t0;

	if (a == NULL || b == NULL) return -1;
	memset(a, 1, size);
	memset(b, 2, size);
	t0 = mach_absolute_time();
	for (int i = 0; i < 8; i++) memcpy(i & 1 ? a : b, i & 1 ? b : a, size);
	double ns = ns_since(t0);

	free(a);
	free(b);
	return 8.0 * size / ns;
}

static double
msgsend_ns(void)
{
	const int n = 2000000;
	Class cls = objc_getClass("NSObject");
	SEL sel = sel_registerName("class");
	id (*send)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	id r = nil;
	uint64_t t0;

	for (int i = 0; i < 1000; i++) r = send((id)cls, sel);
	t0 = mach_absolute_time();
	for (int i = 0; i < n; i++) r = send((id)cls, sel);
	__asm__ volatile("" :: "r"(r));
	return ns_since(t0) / n;
}

static double
malloc_ns(void)
{
	const int n = 1000000;
	uint64_t t0 = mach_absolute_time();

	for (int i = 0; i < n; i++) {
		void *p = malloc(64);

		__asm__ volatile("" :: "r"(p));
		free(p);
	}
	return ns_since(t0) / n;
}

/* PAGES fresh anonymous pages of 16 KB touched once each (a fault each: the page zeroed and mapped), the time a page;
 * AGAIN the same touched once more (mapped now: a store each) */
static double
fault_us(unsigned pages, double *again)
{
	const size_t page = 16384, size = (size_t)pages * page;
	volatile char *m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	uint64_t t0;

	if (m == MAP_FAILED) return -1;
	t0 = mach_absolute_time();
	for (size_t i = 0; i < size; i += page) m[i] = 1;
	const double us = ns_since(t0) / 1e3 / pages;
	t0 = mach_absolute_time();
	for (size_t i = 0; i < size; i += page) m[i] = 2;
	*again = ns_since(t0) / pages;
	munmap((void *)m, size);
	return us;
}

/* a 1 MB malloc written whole and freed, ROUNDS times: the time of one */
static double
big_malloc_us(int rounds)
{
	uint64_t t0 = mach_absolute_time();

	for (int i = 0; i < rounds; i++) {
		char *p = malloc(1 << 20);

		if (p == NULL) return -1;
		memset(p, i, 1 << 20);
		__asm__ volatile("" :: "r"(p) : "memory");
		free(p);
	}
	return ns_since(t0) / 1e3 / rounds;
}

int
main(int argc, char **argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 3;
	static const size_t sizes[] = { 16 << 10, 48 << 10, 256 << 10, 1 << 20, 3 << 20, 16 << 20, 128 << 20 };

	mach_timebase_info(&tb);
	for (int r = 0; r < rounds; r++) {
		char line[512];
		int used = snprintf(line, sizeof(line), "cpu_test %d: %.0f MHz; timer read %.1f ns (mach_absolute_time), %.1f ns "
		    "(cntvct_el0); load", r, clock_mhz(), timer_ns(0), timer_ns(1));

		for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
			used += snprintf(line + used, sizeof(line) - (size_t)used, " %zuK %.1f", sizes[i] >> 10, chase_ns(sizes[i]));
		}
		snprintf(line + used, sizeof(line) - (size_t)used, " ns; copy %.1f GB/s; objc_msgSend %.1f ns; malloc+free %.1f ns",
		    copy_gbs(), msgsend_ns(), malloc_ns());
		printf("%s\n", line);
		double again;
		const double fault = fault_us(4096, &again);
		printf("cpu_test %d: a fresh 16 KB page touched %.2f us (64 MB of them), touched again %.0f ns; a 1 MB malloc written "
		    "and freed %.0f us\n", r, fault, again, big_malloc_us(64));
		fflush(stdout);
	}
	return 0;
}

/*
 * mali_test: DarwinMali (gsi/iokit/GsiMali.cpp, the GSI) as a program sees it -- the phone's Mali through darwin-gpud
 * and kbase, without a driver of Metal's or GL's on it: Bifrost's write-value jobs, which need no shader.
 *
 *   mali_test             only where the boot-args have gsi_mali_usertest=1 (a job of rc.jobs can always run it)
 *   mali_test now [once|quick]  whatever they say (once: the timing not again a minute later; quick: no timing)
 *
 * What it checks, each word read back:
 *   - buffers of data: made zeroed, mapped, a chain of jobs in one writing into another (and into itself), the
 *     submission's number waited for, gpud's page in the program saying it retired;
 *   - a buffer of code (filled through the kernel, not mappable), the tiler's heap;
 *   - an IOSurface: half its words written by the processor before (under a lock, as the system's programs do), the
 *     other half read by it before; the GPU writes all of them; a lock afterwards waits for the GPU and must show the
 *     GPU's words;
 *   - pages of the program's own, the same hazards, their lines dropped with kDarwinMaliSync after the wait;
 *   - the round trip: calls of the kernel's only, 200 submissions waited for one by one, 500 at once; as the system
 *     starts, and again a minute later; at the render thread's priority and at a program's.
 * Prints "mali_test: passed" or "mali_test: FAILED (N of M)".
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

enum {
	kDrmGemClose = 0x09, kSubmit = 0x40, kWaitBO = 0x41, kCreateBO = 0x42, kMmapBO = 0x43, kGetParam = 0x44,
	kGetBOOffset = 0x45, kStatus = 0x73, kUpload = 0x74, kSubmitChains = 0x76, kSync = 0x7a, kUserMemory = 0x7b,
	kWait = 0x7d, kSurface = 0x7e,
};
struct gem_close { uint32_t handle, pad; };
struct submit { uint64_t jc, in_syncs; uint32_t in_sync_count, out_sync; uint64_t bo_handles; uint32_t bo_handle_count, requirements; };
struct create_bo { uint32_t size, flags, handle, pad; uint64_t offset; };
struct mmap_bo { uint32_t handle, flags; uint64_t offset; };
struct get_param { uint32_t param, pad; uint64_t value; };
struct status { uint64_t address, size; };
struct upload { uint32_t handle, pad; uint64_t offset, data, size; };
struct chain { uint64_t jc; uint32_t requirements, pad; };
struct submit_chains { uint64_t chains, bo_handles; uint32_t count, bo_handle_count; uint64_t seq; };
struct sync { uint32_t handle, flags; uint64_t offset, size; };
struct user_memory { uint64_t address, size; uint32_t handle, flags; };
struct mwait { uint64_t seq; int64_t timeout_ns; };
struct surface { uint32_t surface, handle; uint64_t size; uint32_t offset, rowBytes, width, height, pixelFormat, planes; uint64_t gpu; };
#define NOEXEC 1u
#define HEAP 2u
#define UNZEROED (1u << 30)
#define LONG_CHAINS 4                   /* (each after the one before, in one submission) */
#define LONG_JOBS 32768                 /* (a job's number in its chain is 16 bits) */
#define OWN_WORDS 16384                 /* (64 KB of the program's: 1024 lines of the processors' caches, half of them written) */
#define OWN_ROUNDS 8

/* gsi_gpu.h's struct gsi_gpu_kbase_page, as far as read here */
struct page {
	uint64_t magic;
	uint32_t version, state;
	volatile uint32_t retired, submitted;
};

static io_connect_t c;
static int failed, checks;
static mach_timebase_info_data_t tb;

#define CHECK(cond, ...) do { \
		checks++; \
		if (!(cond)) { failed++; printf("mali_test: FAILED: " __VA_ARGS__); printf("\n"); } \
	} while (0)

static kern_return_t
call(uint32_t request, void *s, size_t size)
{
	size_t back = size;

	return IOConnectCallStructMethod(c, request, s, size, s, &back);
}

static uint64_t
us(uint64_t ticks)
{
	return ticks * tb.numer / tb.denom / 1000;
}

/* a buffer of data: its handle, GPU address and the program's view */
static uint32_t
data_buffer(uint32_t size, uint32_t flags, uint64_t *gpu, volatile uint32_t **cpu)
{
	struct create_bo b = { size, NOEXEC | flags, 0, 0, 0 };
	struct mmap_bo m = { 0, 0, 0 };

	if (call(kCreateBO, &b, sizeof(b)) != KERN_SUCCESS) {
		return 0;
	}
	m.handle = b.handle;
	if (call(kMmapBO, &m, sizeof(m)) != KERN_SUCCESS) {
		return 0;
	}
	*gpu = b.offset;
	*cpu = (volatile uint32_t *)(uintptr_t)m.offset;
	return b.handle;
}

static void
close_buffer(uint32_t handle)
{
	struct gem_close g = { handle, 0 };

	(void)call(kDrmGemClose, &g, sizeof(g));
}

/*
 * COUNT write-value jobs at JOBS (the GPU's JOBS_GPU), job i writing WORD + i at TARGET + 4 i, numbered from INDEX + 1 in
 * the chain; the last one's next THEN
 */
static void
write_values_then(volatile uint32_t *jobs, uint64_t jobs_gpu, uint64_t target, uint32_t word, uint32_t count,
    uint32_t index, uint64_t then)
{
	for (uint32_t i = 0; i < count; i++) {
		volatile uint32_t *j = jobs + 16 * i;
		const uint64_t next = i + 1 < count ? jobs_gpu + 64 * (uint64_t)(i + 1) : then;
		const uint64_t at = target + 4 * (uint64_t)i;

		for (int k = 0; k < 16; k++) {
			j[k] = 0;
		}
		j[4] = 1u | 2u << 1 | ((index + i + 1) & 0xffff) << 16;
		j[6] = (uint32_t)next;
		j[7] = (uint32_t)(next >> 32);
		j[8] = (uint32_t)at;
		j[9] = (uint32_t)(at >> 32);
		j[10] = 6;
		j[12] = word + i;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
write_values(volatile uint32_t *jobs, uint64_t jobs_gpu, uint64_t target, uint32_t word, uint32_t count)
{
	write_values_then(jobs, jobs_gpu, target, word, count, 0, 0);
}

static uint32_t
right(const volatile uint32_t *w, uint32_t word, uint32_t count)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < count; i++) {
		n += w[i] == word + i;
	}
	return n;
}

/* one chain at JC as a submission naming HANDLES: its number (0: refused) */
static uint64_t
submit(uint64_t jc, uint32_t *handles, uint32_t count)
{
	struct submit s = { jc, 0, 0, 0, (uint64_t)(uintptr_t)handles, count, 0 };

	return call(kSubmit, &s, sizeof(s)) == KERN_SUCCESS ? s.jc : 0;
}

static kern_return_t
wait_for(uint64_t seq, int64_t ms)
{
	struct mwait w = { seq, ms * 1000000 };

	return call(kWait, &w, sizeof(w));
}

/*
 * 200 calls that do not reach gpud (what IOKit and the scheduler cost), 200 submissions waited for one by one, then 500 at
 * once (each job written anew: the GPU writes its end into it)
 */
static void
round_trips(const char *when, volatile uint32_t *jobs, uint64_t jobs_gpu, volatile uint32_t *words, uint64_t words_gpu,
    uint32_t *handles)
{
	uint64_t worst = 0, began = mach_absolute_time(), seq = 0;
	bool all = true;
	uint32_t n;

	for (uint32_t i = 0; i < 200; i++) {
		struct get_param p = { 0, 0, 0 };
		const uint64_t t0 = mach_absolute_time();

		all &= call(kGetParam, &p, sizeof(p)) == KERN_SUCCESS;
		worst = mach_absolute_time() - t0 > worst ? mach_absolute_time() - t0 : worst;
	}
	printf("mali_test: %s: 200 calls of the kernel's only: %llu us each, at worst %llu us\n", when,
	    us(mach_absolute_time() - began) / 200, us(worst));
	CHECK(all, "GET_PARAM");
	worst = 0;
	began = mach_absolute_time();
	uint64_t in_submit = 0;
	for (uint32_t i = 0; i < 200 && all; i++) {
		const uint64_t t0 = mach_absolute_time();
		write_values(jobs, jobs_gpu, words_gpu, i, 1);
		seq = submit(jobs_gpu, handles, 2);
		in_submit += mach_absolute_time() - t0;
		all = seq != 0 && wait_for(seq, 2000) == KERN_SUCCESS && words[0] == i;
		worst = mach_absolute_time() - t0 > worst ? mach_absolute_time() - t0 : worst;
	}
	printf("mali_test: %s: 200 submissions, each waited for: %s, %llu us each (%llu of it to submit), at worst %llu us\n",
	    when, all ? "all done" : "NOT ALL", us(mach_absolute_time() - began) / 200, us(in_submit) / 200, us(worst));
	CHECK(all, "200 submissions waited for");
	for (uint32_t i = 0; i < 500; i++) {
		write_values(jobs + 16 * i, jobs_gpu + 64 * (uint64_t)i, words_gpu + 4 * (uint64_t)i, 0xa0000000 + i, 1);
	}
	began = mach_absolute_time();
	for (uint32_t i = 0; i < 500 && seq != 0; i++) {
		struct chain one = { jobs_gpu + 64 * (uint64_t)i, 0, 0 };
		struct submit_chains sc = { (uint64_t)(uintptr_t)&one, (uint64_t)(uintptr_t)handles, 1, 2, 0 };
		seq = call(kSubmitChains, &sc, sizeof(sc)) == KERN_SUCCESS ? sc.seq : 0;
	}
	const uint64_t sent = mach_absolute_time() - began;
	const bool done = seq != 0 && wait_for(seq, 5000) == KERN_SUCCESS;
	n = right(words, 0xa0000000, 500);
	printf("mali_test: %s: 500 submissions at once: sent in %llu us, %s after %llu us, %u of 500 words right\n", when,
	    us(sent), done ? "all done" : "NOT ALL DONE", us(mach_absolute_time() - began), n);
	CHECK(done && n == 500, "500 at once");
	for (uint32_t i = 0; i < 500; i++) {
		words[i] = 0;
	}
	char text[2048] = "";
	size_t size = sizeof(text) - 1;
	if (sysctlbyname("kern.darwin.gsi_mali", text, &size, NULL, 0) == 0) {
		printf("mali_test: %s: kern.darwin.gsi_mali: %s\n", when, text);
	}
}

static bool
asked(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;

	return sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "gsi_mali_usertest=1") != NULL;
}

int
main(int argc, char **argv)
{
	if (!(argc > 1 && strcmp(argv[1], "now") == 0) && !asked()) {
		return 0;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	mach_timebase_info(&tb);
	io_service_t service = 0;
	for (int i = 0; i < 300 && service == 0; i++) {        /* (a job may start before the GPU is taken: 30 s) */
		service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("DarwinMali"));
		if (service == 0) {
			usleep(100000);
		}
	}
	if (service == 0 || IOServiceOpen(service, mach_task_self(), 0, &c) != KERN_SUCCESS) {
		printf("mali_test: FAILED: no DarwinMali to open (the kernel's GPU not the Mali's: DARWIN_GPU=mali)\n");
		return 1;
	}
	IOObjectRelease(service);

	/* (the checks at CoreAnimation's render thread's priority, as who draws with the GPU: see round_trips) */
	struct sched_param rt = { .sched_priority = 55 };
	(void)pthread_setschedparam(pthread_self(), SCHED_RR, &rt);
	struct get_param p = { 0, 0, 0 }, region = { 0x7a00, 0, 0 }, avail = { 0x7a01, 0, 0 };
	CHECK(call(kGetParam, &p, sizeof(p)) == KERN_SUCCESS && p.value != 0, "GET_PARAM GPU_PROD_ID");
	(void)call(kGetParam, &region, sizeof(region));
	(void)call(kGetParam, &avail, sizeof(avail));
	printf("mali_test: GPU product %#llx; the window %llu MB, %llu MB free\n", p.value, region.value >> 20,
	    avail.value >> 20);

	struct status st = { 0, 0 };
	CHECK(call(kStatus, &st, sizeof(st)) == KERN_SUCCESS && st.address != 0, "STATUS");
	const struct page *pg = (const struct page *)(uintptr_t)st.address;
	CHECK(pg != NULL && pg->magic == 0x45534142475347ULL, "gpud's page in the program: magic %#llx",
	    pg != NULL ? pg->magic : 0);

	/* buffers of data: jobs in one, the words in another and in itself */
	uint64_t jobs_gpu = 0, words_gpu = 0;
	volatile uint32_t *jobs = NULL, *words = NULL;
	uint32_t hj = data_buffer(65536, 0, &jobs_gpu, &jobs);
	uint32_t hw = data_buffer(16384, 0, &words_gpu, &words);
	CHECK(hj != 0 && hw != 0, "two buffers of data made and mapped");
	if (hj == 0 || hw == 0) {
		goto end;
	}
	CHECK(right(words, 0, 1) == 1 && words[4095] == 0, "a new buffer is zeroed");
	write_values(jobs, jobs_gpu, words_gpu, 0xc0de0000, 64);
	uint32_t handles[2] = { hj, hw };
	uint64_t began = mach_absolute_time();
	uint64_t seq = submit(jobs_gpu, handles, 2);
	CHECK(seq != 0, "SUBMIT");
	CHECK(wait_for(seq, 2000) == KERN_SUCCESS, "WAIT for %llu", seq);
	uint32_t n = right(words, 0xc0de0000, 64);
	printf("mali_test: %u of 64 words written by the GPU into a buffer of data, %llu us; gpud's page says %u retired\n", n,
	    us(mach_absolute_time() - began), pg->retired);
	CHECK(n == 64, "words of the GPU's");
	CHECK((int32_t)(pg->retired - (uint32_t)seq) >= 0, "the page's retired %u, the submission %llu", pg->retired, seq);
	struct get_param z = { 0x7a01, 0, 0 };
	(void)call(kGetParam, &z, sizeof(z));
	CHECK(z.value + 81920 == avail.value, "the window's free bytes went down by the two buffers (%llu -> %llu)",
	    avail.value, z.value);

	/* a buffer of code: filled through the kernel, not mappable; the tiler's heap */
	struct create_bo code = { 16384, 0, 0, 0, 0 }, heap = { 64u << 20, HEAP, 0, 0, 0 };
	CHECK(call(kCreateBO, &code, sizeof(code)) == KERN_SUCCESS && code.offset != 0, "a buffer of code");
	uint8_t text[256];
	for (int i = 0; i < 256; i++) {
		text[i] = (uint8_t)i;
	}
	struct upload up = { code.handle, 0, 64, (uint64_t)(uintptr_t)text, sizeof(text) };
	CHECK(call(kUpload, &up, sizeof(up)) == KERN_SUCCESS, "UPLOAD into the code");
	struct mmap_bo cm = { code.handle, 0, 0 };
	CHECK(call(kMmapBO, &cm, sizeof(cm)) != KERN_SUCCESS, "a buffer of code is not mapped into a program");
	struct upload past = { code.handle, 0, 16384 - 100, (uint64_t)(uintptr_t)text, sizeof(text) };
	CHECK(call(kUpload, &past, sizeof(past)) != KERN_SUCCESS, "an UPLOAD past its end refused");
	CHECK(call(kCreateBO, &heap, sizeof(heap)) == KERN_SUCCESS && heap.offset != 0, "the tiler's heap");
	printf("mali_test: code at %#llx, the heap at %#llx\n", code.offset, heap.offset);
	close_buffer(code.handle);
	close_buffer(heap.handle);

	/* an IOSurface: half written by the processor under a lock, half read by it before; all of it by the GPU */
	{
		CFMutableDictionaryRef props = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
		int w = 64, h = 64, f = 'BGRA', bpe = 4;
		CFNumberRef cw = CFNumberCreate(NULL, kCFNumberIntType, &w), ch = CFNumberCreate(NULL, kCFNumberIntType, &h);
		CFNumberRef cf = CFNumberCreate(NULL, kCFNumberIntType, &f), cb = CFNumberCreate(NULL, kCFNumberIntType, &bpe);
		CFDictionarySetValue(props, kIOSurfaceWidth, cw);
		CFDictionarySetValue(props, kIOSurfaceHeight, ch);
		CFDictionarySetValue(props, kIOSurfacePixelFormat, cf);
		CFDictionarySetValue(props, kIOSurfaceBytesPerElement, cb);
		IOSurfaceRef s = IOSurfaceCreate(props);
		CHECK(s != NULL, "IOSurfaceCreate");
		if (s != NULL) {
			struct surface r = { IOSurfaceGetID(s), 0, 0, 0, 0, 0, 0, 0, 0, 0 };
			CHECK(call(kSurface, &r, sizeof(r)) == KERN_SUCCESS && r.handle != 0 && r.gpu != 0, "the surface as a buffer");
			printf("mali_test: surface %u: %ux%u, rows of %u bytes, at the GPU's %#llx + %u\n", r.surface, r.width,
			    r.height, r.rowBytes, r.gpu, r.offset);
			struct surface again = r;
			again.handle = 0;
			CHECK(call(kSurface, &again, sizeof(again)) == KERN_SUCCESS && again.handle == r.handle,
			    "the same surface is the same buffer again");
			IOSurfaceLock(s, 0, NULL);
			volatile uint32_t *px = (volatile uint32_t *)IOSurfaceGetBaseAddress(s);
			uint32_t seen = 0;
			for (uint32_t i = 0; i < 64; i++) {
				px[i] = 0x55550000 | i;
			}
			for (uint32_t i = 64; i < 128; i++) {
				seen |= px[i];
			}
			IOSurfaceUnlock(s, 0, NULL);
			/*
			 * The surface's words written at the end of LONG_CHAINS chains of LONG_JOBS jobs each that keep the GPU busy
			 * past the submission's return: the lock below must wait for it (were the GPU done by then, a lock that
			 * did not wait would pass as well -- which is checked)
			 */
			uint64_t long_gpu = 0, scratch_gpu = 0;
			volatile uint32_t *longj = NULL, *scratch = NULL;
			uint32_t hl = data_buffer(LONG_CHAINS * LONG_JOBS * 64, UNZEROED, &long_gpu, &longj);
			uint32_t hs = data_buffer(LONG_JOBS * 4, 0, &scratch_gpu, &scratch);
			CHECK(hl != 0 && hs != 0, "buffers for long chains");
			struct chain chains[LONG_CHAINS + 1];
			for (uint32_t c = 0; hl != 0 && hs != 0 && c < LONG_CHAINS; c++) {
				write_values_then(longj + 16 * LONG_JOBS * c, long_gpu + 64ull * LONG_JOBS * c, scratch_gpu,
				    0x10000000 * (c + 1), LONG_JOBS, 0, 0);
				chains[c] = (struct chain){ long_gpu + 64ull * LONG_JOBS * c, 0, 0 };
			}
			write_values(jobs, jobs_gpu, r.gpu + r.offset, 0xfeed0000, 128);
			chains[LONG_CHAINS] = (struct chain){ jobs_gpu, 0, 0 };
			uint32_t sh[4] = { hl, hs, hj, r.handle };
			struct submit_chains sc = { (uint64_t)(uintptr_t)chains, (uint64_t)(uintptr_t)sh, LONG_CHAINS + 1, 4, 0 };
			began = mach_absolute_time();
			seq = hl != 0 && hs != 0 && call(kSubmitChains, &sc, sizeof(sc)) == KERN_SUCCESS ? sc.seq : 0;
			CHECK(seq != 0, "SUBMIT into the surface");
			const uint64_t returned = mach_absolute_time() - began;
			/* (no wait of its own: the lock waits for the GPU) */
			const bool busy = seq != 0 && (int32_t)(pg->retired - (uint32_t)seq) < 0;
			IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
			const uint64_t locked = mach_absolute_time() - began;
			n = right(px, 0xfeed0000, 128);
			printf("mali_test: %u of 128 words written by the GPU into the surface seen under a lock: the submission back "
			    "after %llu us, the lock after %llu, the GPU still at its %u jobs when the lock was asked: %s (word 0 %#x, "
			    "word 64 %#x; written before %#x, read before as %#x)\n", n, us(returned), us(locked),
			    LONG_CHAINS * LONG_JOBS + 128, busy ? "yes" : "NO", px[0], px[64], 0x55550000u, seen);
			IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
			CHECK(n == 128, "the GPU's words in the surface");
			CHECK(busy, "the GPU still busy when the lock was asked (else the lock's wait is not tested)");
			CHECK(right(scratch, 0x10000000 * LONG_CHAINS, LONG_JOBS) == LONG_JOBS, "the long chains' words");
			close_buffer(hl);
			close_buffer(hs);
			close_buffer(r.handle);
			CFRelease(s);
		}
		CFRelease(props);
		CFRelease(cw);
		CFRelease(ch);
		CFRelease(cf);
		CFRelease(cb);
	}

	/*
	 * Pages of the program's own: the same hazards, over OWN_WORDS words (half written by the processor just before the
	 * submission, so that lines of them are still dirty in its caches -- were they not cleaned out first, they would be
	 * written back over the GPU's words later -- half read by it over and over while the GPU writes); their lines dropped
	 * with SYNC once the GPU is done
	 */
	{
		uint32_t *own = NULL;
		CHECK(posix_memalign((void **)&own, 16384, 16384 + OWN_WORDS * 4) == 0, "memory of the program's own");
		memset(own, 0, 16384 + OWN_WORDS * 4);
		struct user_memory um = { (uint64_t)(uintptr_t)own, 16384 + OWN_WORDS * 4, 0, 0 };
		CHECK(call(kUserMemory, &um, sizeof(um)) == KERN_SUCCESS && um.handle != 0, "the program's pages as a buffer");
		uint64_t own_gpu = 0, many_gpu = 0;
		{
			struct { uint32_t handle, pad; uint64_t offset; } bo = { um.handle, 0, 0 };
			CHECK(call(kGetBOOffset, &bo, sizeof(bo)) == KERN_SUCCESS && bo.offset != 0, "its GPU address");
			own_gpu = bo.offset;
		}
		volatile uint32_t *many = NULL;
		uint32_t hm = data_buffer(OWN_WORDS * 64, UNZEROED, &many_gpu, &many);
		CHECK(hm != 0, "a buffer for the jobs");
		uint32_t seen = 0, wrong = 0, wrong_first = 0, wrong_rounds = 0;
		volatile uint32_t *t = (volatile uint32_t *)own + 4096;
		uint32_t uh[2] = { hm, um.handle };
		/* (OWN_ROUNDS times: which of the lines a core still has dirty by the submission is the caches' to say) */
		for (uint32_t round = 0; round < OWN_ROUNDS && hm != 0; round++) {
			const uint32_t word = 0xbe000000 | round << 16;

			write_values(many, many_gpu, own_gpu + 16384, word, OWN_WORDS);
			for (uint32_t i = 0; i < OWN_WORDS / 2; i++) {
				t[i] = 0x55550000 | i;
			}
			seq = submit(many_gpu, uh, 2);
			CHECK(seq != 0, "SUBMIT into the program's pages");
			/* (read over and over while the GPU writes: lines of them in this core's cache from before) */
			for (int k = 0; k < 200 && seq != 0 && (int32_t)(pg->retired - (uint32_t)seq) < 0; k++) {
				uint32_t got = 0;

				for (uint32_t i = OWN_WORDS / 2; i < OWN_WORDS; i += 16) {
					got |= t[i];
				}
				seen |= round == 0 && k == 0 ? got : 0;
			}
			CHECK(wait_for(seq, 2000) == KERN_SUCCESS, "WAIT for the program's pages");
			struct sync sy = { um.handle, 0, 16384, OWN_WORDS * 4 };
			CHECK(call(kSync, &sy, sizeof(sy)) == KERN_SUCCESS, "SYNC");
			n = right(t, word, OWN_WORDS);
			const uint32_t first = right(t, word, OWN_WORDS / 2);
			wrong += OWN_WORDS - n;
			wrong_first += OWN_WORDS / 2 - first;
			wrong_rounds += n != OWN_WORDS;
		}
		printf("mali_test: %u times %u words written by the GPU into the program's own pages: %u wrong in %u of the times, %u "
		    "of them in the half written by the processor before (the other half read before the first time as %#x)\n", OWN_ROUNDS,
		    OWN_WORDS, wrong, wrong_rounds, wrong_first, seen);
		CHECK(wrong == 0, "the GPU's words in the program's pages");
		close_buffer(um.handle);
		close_buffer(hm);
		free(own);
	}

	/*
	 * The round trip, once now (as the system starts: busy) and once a minute later; each at the fixed priority of
	 * CoreAnimation's render thread, which is who submits for the display, and then at a program's own (31), which a
	 * busy system leaves waiting for a processor after every call that slept
	 */
	for (int pass = 0; pass < 2 && !(argc > 2 && strcmp(argv[2], "quick") == 0); pass++) {
		if (pass == 1) {
			if (argc > 2 && strcmp(argv[2], "once") == 0) {
				break;
			}
			sleep(60);
		}
		const char *when[2][2] = { { "now, at 55", "now, at 31" }, { "a minute later, at 55", "a minute later, at 31" } };
		struct sched_param sp = { .sched_priority = 55 };
		int e = pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
		if (e != 0) {
			printf("mali_test: the render thread's priority not had: %s\n", strerror(e));
		}
		round_trips(when[pass][0], jobs, jobs_gpu, words, words_gpu, handles);
		sp.sched_priority = 31;
		(void)pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);
		round_trips(when[pass][1], jobs, jobs_gpu, words, words_gpu, handles);
	}
	close_buffer(hj);
	close_buffer(hw);
end:
	IOServiceClose(c);
	if (failed == 0) {
		printf("mali_test: passed (%d checks)\n", checks);
	} else {
		printf("mali_test: FAILED (%d of %d)\n", failed, checks);
	}
	return failed != 0;
}

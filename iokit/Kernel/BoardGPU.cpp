/*
 * DarwinGPU: the phone's Adreno for programs to draw with.
 *
 * bsd/dev/board/gpu/adreno.c wakes the GPU and, with boot-arg adreno_keep=1, keeps it on and
 * starts this service. A program that opens it speaks the interface of Linux's msm DRM driver,
 * the one Mesa's freedreno knows: every request of that interface is a call of the user client
 * with the request's number as the selector and the request's structure passed in and back
 * (userland: gpu/compiler/mesa/darwin-drm, which stands in for libdrm inside Mesa). What Linux does
 * with mmap() on the device is the client memory of the type that is the buffer's handle.
 *
 * What there is of the interface is what freedreno uses to draw: parameters, buffers (made,
 * told their address in the GPU's address space, mapped, given back), submission of command
 * buffers, and waiting for one to be done. A buffer is wired kernel memory entered into the 3D
 * core's SMMU context; it is zero when made, and write-combined: what the program writes goes to
 * memory, where the GPU reads it, and not into this processor's cache (as Linux maps them for
 * freedreno; boot-arg gpu_cached=1 makes them ordinary memory, pushed out of the cache whenever
 * the GPU is given something to do: see submit()).
 *
 * One request is not Linux's: a buffer that is the memory of an IOSurface (surfaceBuffer()), for
 * drawing into what the display shows and for reading pictures where other programs have drawn
 * them. Linux hands such memory around as file descriptors; here it has a name already. That
 * memory is ordinary, cached memory, which everybody else reads and writes as such.
 *
 * Not here yet: interrupts (waiting is asking again five times a millisecond), more than one
 * program's worth of care (every client's buffers are in the one address space; a client that
 * goes takes its own away), fences and buffers as file descriptors. A GPU that has stopped
 * answering is reported (darwin_gpu_report()), reset and started again, so that the submission
 * that hung is all that is lost: what that does and which source says so is at
 * darwin_gpu_recover() in bsd/dev/board/gpu/adreno_queue.c. With boot-arg gpu_recover=0 it stays
 * stopped and nothing is waited for again.
 */

#include "BoardGPU.h"

#if DARWIN_GSI
extern "C" bool darwin_gsi_kgsl_cleaned(void);
#endif

/*
 * Whether this processor's caches are cleaned for the GPU for the buffers it does not see as the kernel's (gemNew's, a
 * program's own pages): under the GSI, where every mapping is of ordinary cached memory -- the write-combining gemNew
 * asks for is not had, gsi_user.c maps the memory file as it is -- with a GPU kgsl gave no I/O coherence
 * (darwin_gsi_kgsl_cleaned(): the A610, the A680). Then every page a core may have written goes out of the caches
 * before a submission that names it, and what the GPU wrote into one the program sees is dropped from them once it is
 * done
 * (dropWritten()): a core fetches ahead what it may read, and the lines it has would be read in place of the GPU's.
 * Asked once the GPU is there (DarwinGPUStart() comes after it).
 */
bool
gpuCleaned(void)
{
#if DARWIN_GSI
	return darwin_gsi_kgsl_cleaned();
#else
	return false;
#endif
}

/* SIZE bytes of MEMORY from byte FROM on out of this processor's caches, and dropped from them, by their physical addresses */
void
pushPhysical(IOMemoryDescriptor * memory, uint64_t from, uint64_t size)
{
	for (uint64_t offset = 0; offset < size;) {
		IOByteCount length = 0;
		addr64_t phys = memory->getPhysicalSegment(from + offset, &length, kIOMemoryMapperNone);

		if (phys == 0 || length == 0) {
			break;
		}
		length = MIN(length, size - offset);
		flush_dcache64(phys, (unsigned) length, TRUE);
		offset += length;
	}
}

extern "C" {
static void gpuSayWhose(void);
}

#define GPU_BUFFER_MAX          (4ull << 30)    /* allow large game heaps (was 256 MiB) */

/*
 * Whether a refusal of a client's request is still said in the log: the first 64 of a boot. Any program may open the GPU
 * and ask what it likes as often as it likes, and every refusal was a line -- the kernel's log filled by one loop.
 */
bool
gpuRefusalSaid(void)
{
	static volatile uint32_t said;

	return OSIncrementAtomic((volatile SInt32 *) &said) < 64;
}
#define GPU_PATIENCE_MS         5000            /* for a buffer or a submission that somebody waits for without a limit */
#define GPU_ASK_AGAIN_US        200             /* while waiting for the core: how long between two looks at how far it is */

IOLock * gGPULock;                       /* around everything that is the GPU's (darwin_gpu_...) */
bool gGPUReported;
bool gGPUCached;                         /* boot-arg gpu_cached=1 */
uint64_t gGPUFairWaits, gGPUFairWaited;  /* submissions that waited so, and for how long together (absolute time) */
static TUNABLE(uint32_t, gGPUClientSnapshot, "gpu_client_snapshot", 1);
static bool gGPUSaidSetIova;                    /* MSM_INFO_SET_IOVA has been refused out loud once */

struct gpu_stat gGPUStat;

/*
 * Track which pid submitted each recent fence so repeated GPU hangs from an app/daemon can terminate the
 * offending process instead of leaving the GPU wedged for WindowServer. Protected by gGPULock.
 */
#define GPU_OWNERS              512
#define GPU_BLAME_S             60
static struct {
	uint32_t fence;
	int32_t pid;
} gGPUOwners[GPU_OWNERS];
static int32_t gGPUGuiltyPid = -1;
static uint64_t gGPUGuiltyAt;

void
gpuOwnerNote(uint32_t fence, int pid)
{
	if (fence != 0) {
		gGPUOwners[fence % GPU_OWNERS].fence = fence;
		gGPUOwners[fence % GPU_OWNERS].pid = pid;
	}
}

static int
gpuStuckOwner(uint32_t * stuck)
{
	uint32_t best = 0;
	int pid = -1;

	for (unsigned i = 0; i < GPU_OWNERS; i++) {
		uint32_t f = gGPUOwners[i].fence;

		if (f != 0 && !darwin_gpu_done(f) && (best == 0 || (int32_t)(f - best) < 0)) {
			best = f;
			pid = gGPUOwners[i].pid;
		}
	}
	*stuck = best;
	return pid;
}

static void __printflike(1, 2)
blameSay(const char * format, ...)
{
	char line[300];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
	IOLog("%s", line);
}

static void
gpuBlame(int pid, uint32_t fence)
{
	uint64_t now = mach_absolute_time(), ns = 0;
	char name[32] = "?";

	if (pid <= 0) {
		blameSay("DarwinGPU: hang blame: submission %u has no pid recorded\n", fence);
		return;
	}
	proc_name(pid, name, sizeof(name));
	if (gGPUGuiltyAt != 0) {
		absolutetime_to_nanoseconds(now - gGPUGuiltyAt, &ns);
	}
	if (pid == gGPUGuiltyPid && gGPUGuiltyAt != 0 && ns < (uint64_t)GPU_BLAME_S * NSEC_PER_SEC) {
		if (pid > 1 && strncmp(name, "backboardd", 10) != 0) {
			blameSay("DarwinGPU: hang blame: %s[%d] hung GPU twice (fence %u, %llu s after first): killing\n",
			    name, pid, fence, (unsigned long long)(ns / NSEC_PER_SEC));
			proc_signal(pid, SIGKILL);
		} else {
			blameSay("DarwinGPU: hang blame: %s[%d] hung GPU twice (fence %u): protected system pid kept\n",
			    name, pid, fence);
		}
		gGPUGuiltyPid = -1;
		gGPUGuiltyAt = 0;
		return;
	}
	blameSay("DarwinGPU: hang blame: GPU hung on %s[%d] fence %u (repeat within %us terminates client)\n",
	    name, pid, fence, GPU_BLAME_S);
	gGPUGuiltyPid = pid;
	gGPUGuiltyAt = now;
}

void
gpuStopped(const char * why)
{
	uint32_t stuck = 0;
	int guilty = darwin_gpu_ready() ? gpuStuckOwner(&stuck) : -1;  /* (given back at the run's end: nobody's fault) */

	darwin_gpu_report(why);
	gpuSayWhose();
	gGPUReported = !darwin_gpu_recover();
	if (!gGPUReported) {
		gpuBlame(guilty, stuck);
	} else if (guilty > 0) {
		blameSay("DarwinGPU: hang blame: core stopped on pid %d fence %u\n", guilty, stuck);
	}
}

/* Wait for the 3D core to be done with submission `fence`; with the lock held, which is let go of while waiting. */
bool
gpuWait(uint32_t fence, uint64_t milliseconds)
{
	uint64_t began = mach_absolute_time(), patience;

	nanoseconds_to_absolutetime(milliseconds * NSEC_PER_MSEC, &patience);
	for (uint32_t iter = 0;; iter++) {
		if (darwin_gpu_done(fence)) {
			if (iter != 0) {
				gGPUStat.waits++;
				gGPUStat.waiting += mach_absolute_time() - began;
			}
			return true;
		}
		if (mach_absolute_time() - began >= patience || gGPUReported) {
			break;                  /* (a GPU that has stopped answering is not waited for again) */
		}
		const uint32_t askUs = iter < 8 ? 50 : iter < 16 ? 100 : GPU_ASK_AGAIN_US;
		IOLockUnlock(gGPULock);
		delay_for_interval(askUs, NSEC_PER_USEC);
		IOLockLock(gGPULock);
	}
	/*
	 * A wait of a second or more that came to nothing: the core has stopped answering. What it
	 * and its SMMU context say is put down, and then, without boot-arg gpu_recover=0, the core is
	 * reset and started again, which gives up the submission that hung and leaves later ones
	 * the core's own. Without that -- or if it does not work -- nothing is waited for again in
	 * this run: a GPU that may yet write memory of ours is given nothing more. Either way this
	 * wait has failed, and says so: the submission did not finish.
	 */
	if (milliseconds >= 1000 && !gGPUReported) {
		gpuStopped("no answer");
	}
	return false;
}

bool
MiniIOSurfaceDrawn(MiniIOSurface * surface, uint64_t milliseconds)
{
	uint32_t fence = surface->drawn;
	bool done = true;

#if DARWIN_GSI
	/* (no GPU of BoardGPU's here: darwin-gpud's, whose writes retire through GsiGpu.cpp, or the Mali's: GsiMali.cpp) */
	if (!GsiGpuSurfaceWritten(surface, milliseconds) || !GsiMaliSurfaceDrawn(surface, milliseconds)) {
		return false;
	}
#endif
	if (fence != 0 && gGPULock != NULL) {
		IOLockLock(gGPULock);
		done = !darwin_gpu_ready() || gpuWait(fence, milliseconds);
		IOLockUnlock(gGPULock);
	}
	return done;
}

bool
MiniIOSurfaceGiven(MiniIOSurface * surface, uint64_t milliseconds)
{
	uint64_t deadline;
	bool given;

	if (gGPULock == NULL) {
		return true;
	}
	clock_interval_to_deadline((uint32_t) milliseconds, NSEC_PER_MSEC, &deadline);
	IOLockLock(gGPULock);
	while (!(given = surface->promised == 0) && mach_absolute_time() < deadline) {
		(void) IOLockSleepDeadline(gGPULock, &surface->promised, deadline, THREAD_UNINT);
	}
	IOLockUnlock(gGPULock);
	return given;
}

/* The promise in PLACE is kept, or its client is gone: with the lock held. */
void
DarwinGPUUserClient::kept(unsigned place)
{
	MiniIOSurface * s = fPromised[place];

	fPromised[place] = NULL;
	if (--s->promised == 0) {
		IOLockWakeup(gGPULock, &s->promised, false);
	}
	MiniIOSurfaceDrop(s);
}

/*
 * A submission that will draw into a surface, or is given now (kDarwinPromise). The window server swaps right after it has
 * committed its frame, and the frame's commands are recorded by a thread of the engine's beside it: it waited for that thread
 * at each commit, 2 ms of a frame of 14 (POCO X5 Pro, Control Center opening), so that the swap would find the frame's
 * submission here. Now the swap waits, which has the frame before on the panel meanwhile, and the window server goes on.
 * Also of a frame's surface that has not been shown yet: there is nothing in it, and shown before its work it was a black one.
 */
IOReturn
DarwinGPUUserClient::promise(struct darwin_promise * request)
{
	MiniIOSurface * s = NULL;
	unsigned place = 0;

	if (request->made != 0 && (s = MiniIOSurfaceCopy(request->surface)) == NULL) {
		return kIOReturnNotFound;
	}
	IOLockLock(gGPULock);
	if (s == NULL) {
		while (place < GPU_PROMISES && (fPromised[place] == NULL || fPromised[place]->sid != request->surface)) {
			place++;
		}
		if (place < GPU_PROMISES) {
			kept(place);
		}
		IOLockUnlock(gGPULock);
		return place < GPU_PROMISES ? kIOReturnSuccess : kIOReturnNotFound;
	}
	while (place < GPU_PROMISES && fPromised[place] != NULL) {
		place++;
	}
	if (place < GPU_PROMISES && (s->everShown || s->displayFrame) && !fClosed) {
		fPromised[place] = s;
		s->promised++;
		s = NULL;
	}
	IOLockUnlock(gGPULock);
	if (s != NULL) {
		request->made = 0;
		MiniIOSurfaceDrop(s);
	}
	return kIOReturnSuccess;
}

/*
 * Boot-arg touch_lat=1: a line for every wait of a program's for the GPU that took a millisecond or
 * more ("tl: f KIND US at US"), for telling apart what holds a frame up (tools/frames.py).
 */
static TUNABLE(uint32_t, gWaitLines, "touch_lat", 0);

static void
slowWait(const char * kind, uint64_t began)
{
	uint64_t now = mach_absolute_time(), ns, at;

	if (!gWaitLines) {
		return;
	}
	absolutetime_to_nanoseconds(now - began, &ns);
	if (ns >= NSEC_PER_MSEC) {
		absolutetime_to_nanoseconds(now, &at);
		darwin_tl("tl: f %s %llu at %llu\n", kind, ns / 1000, at / 1000);
	}
}

/* How long from now a time of msm's is, in milliseconds; 0: now or past. */
static uint64_t
millisecondsUntil(const struct msm_timespec * when)
{
	uint64_t now;
	int64_t left, end;

	absolutetime_to_nanoseconds(mach_continuous_time(), &now);
	/* the seconds are the caller's: a number too big to be nanoseconds is a time far ahead (or far behind), not a wrapped one */
	if (__builtin_mul_overflow(when->seconds, (int64_t) NSEC_PER_SEC, &end) || __builtin_add_overflow(end, when->nanoseconds, &end)) {
		return when->seconds > 0 && when->nanoseconds >= 0 ? GPU_PATIENCE_MS : 0;
	}
	if (end <= 0) {
		return 0;                       /* (the clock's reading is never negative: this is past) */
	}
	left = end - (int64_t) now;
	if (left <= 0) {
		return 0;
	}
	return (uint64_t) left / NSEC_PER_MSEC > GPU_PATIENCE_MS ? GPU_PATIENCE_MS : (uint64_t) left / NSEC_PER_MSEC;
}

/*
 * A wait that was to end at a time that had passed when it was asked for, and the GPU was not
 * done: whoever asked goes on as if it were (a picture is shown half drawn). That is what comes
 * of a caller whose clock is not this one, so the first few are told.
 */
static void
waitOver(const struct msm_timespec * when, uint32_t fence)
{
	static uint32_t told;
	uint64_t now;

	gGPUStat.over++;
	if (told < 4) {
		told++;
		absolutetime_to_nanoseconds(mach_continuous_time(), &now);
		IOLog("DarwinGPU: a wait for submission %u, which is not done, until %lld.%09lld s, asked for at %llu.%09llu s: "
		    "over before it began\n", fence, when->seconds, when->nanoseconds, now / NSEC_PER_SEC, now % NSEC_PER_SEC);
	}
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class DarwinGPU : public IOService
{
	OSDeclareDefaultStructors(DarwinGPU);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(DarwinGPU, IOService);

bool
DarwinGPU::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "DarwinGPUUserClient");
	setName(DARWIN_GPU_SERVICE);
	registerService();
	return true;
}

static void spareStart(void);

void
DarwinGPUStart(void)
{
	IOService * provider = IOService::getPlatform();
	DarwinGPU * gpu;
	uint32_t cached = 0;

	gGPUCached = PE_parse_boot_argn("gpu_cached", &cached, sizeof(cached)) && cached != 0;
	/*
	 * boot-arg gpu_fair_ms=N: the GPU has one ring and no preemption, so a program that hands it frame after frame (the wallpaper's
	 * 40-55 ms ones, widgets) has the window server's frames wait behind all of them. Every program but the window server
	 * (backboardd) then submits only once its last submission is done, or N milliseconds have gone by: at most one of its
	 * submissions is ahead of the window server's next. (0: off; 30 by default -- bsd/dev/board/gpu/adreno_queue.c has the numbers.)
	 */
	(void)PE_parse_boot_argn("gpu_fair_ms", &gGPUFairMs, sizeof(gGPUFairMs));
	darwin_cputop_start();                         /* (boot-arg cputop=S: who the CPUs work for; bsd/dev/board/core/cputop.c) */
	gGPUFairMs = MIN(gGPUFairMs, 500u);             /* (a wait of a second is taken for a GPU that has stopped: gpuWait) */
	gGPULock = IOLockAlloc();
	spareStart();
	gpu = OSTypeAlloc(DarwinGPU);
	if (gpu == NULL || provider == NULL || !gpu->init() || !gpu->attach(provider)) {
		OSSafeReleaseNULL(gpu);
		IOLog("DarwinGPU: cannot create the service\n");
		return;
	}
	if (!gpu->start(provider)) {
		gpu->detach(provider);
		IOLog("DarwinGPU: the service did not start\n");
	}
	gpu->release();
}

/* The run is ending (bsd/dev/board/gpu/adreno_queue.c): nobody is in the middle of anything when the GPU goes. */
void
DarwinGPUStop(void)
{
	IOLockLock(gGPULock);
	darwin_gpu_stop();
	IOLockUnlock(gGPULock);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

static TUNABLE(uint32_t, gGPUKeep, "gpu_keep", 1);      /* boot-arg gpu_keep=0 (a test): none kept; gpu_keep=2: kept ones cleared when given again */

/*
 * Pre-allocated spare GPU buffers (1..32 MiB): a background thread keeps recently allocated sizes wired,
 * zeroed, cache-flushed, and mapped into the GPU SMMU so gemNew serves hot allocations without blocking frames.
 */
#define GPU_SPARE_SIZES         6
#define GPU_SPARE_EACH          2
#define GPU_SPARES              (GPU_SPARE_SIZES * GPU_SPARE_EACH)
#define GPU_SPARE_FROM          (1ull << 20)
#define GPU_SPARE_TO            (32ull << 20)
#define GPU_SPARE_BYTES         (96ull << 20)
#define GPU_SPARE_SECONDS       300
#define GPU_SPARE_RUN           256
#define GPU_SPARE_PRIORITY      20
static TUNABLE(uint32_t, gGPUSpare, "gpu_spare", 1);
struct gpu_spare_size {
	uint64_t                        size, last;
	uint32_t                        asked;
};
struct gpu_spare {
	IOBufferMemoryDescriptor *      memory;
	uint64_t                        address, size;
	bool                            making;
};
static struct gpu_spare_size gSpareSizes[GPU_SPARE_SIZES];
static struct gpu_spare gSpares[GPU_SPARES];
static uint64_t gSpareBytes;
static uint32_t gSpareGiven, gSpareMissed, gSpareMade;
extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void * parameter, integer_t priority,
    thread_t * new_thread);
extern "C" void thread_deallocate(thread_t thread);

static IOBufferMemoryDescriptor *
gpuMakeMemory(uint64_t size)
{
	IOBufferMemoryDescriptor * memory = NULL;

	for (int attempt = 0; attempt < 2; attempt++) {
		memory = IOBufferMemoryDescriptor::inTaskWithOptions(NULL, kIODirectionInOut |
		    kIOMemoryPageable | (gGPUCached ? 0 : kIOMapWriteCombineCache), (vm_size_t) size, PAGE_SIZE);
		if (memory != NULL && memory->prepare() != kIOReturnSuccess) {
			memory->release();
			memory = NULL;
		}
		if (memory != NULL || attempt != 0 || darwin_gpu_trim_all() == 0) {
			break;
		}
	}
#if DARWIN_GSI
	/*
	 * Here a mapping is one mmap() of Linux's a page, made and taken away again only to zero and clean: 1024 of each
	 * for 4 MB, in every new buffer. The pages wired come zero-filled; they are cleaned out of the cache where the
	 * machine's memory is mapped already.
	 */
	if (memory != NULL) {
		pushPhysical(memory, 0, size);
	}
#else
	if (memory != NULL) {
		IOMemoryMap * passing = memory->map(kIOMapAnywhere | kIOMapDefaultCache);
		if (passing != NULL) {
			bzero((void *) passing->getVirtualAddress(), (size_t) size);
			darwin_gpu_to_memory((void *) passing->getVirtualAddress(), size);
			passing->release();
		}
	}
#endif
	return memory;
}

static void
spareAsked(uint64_t size, bool missed)
{
	struct gpu_spare_size * e = NULL, * least = NULL;

	if (gGPUSpare == 0 || size < GPU_SPARE_FROM || size > GPU_SPARE_TO) {
		return;
	}
	for (uint32_t i = 0; i < GPU_SPARE_SIZES && e == NULL; i++) {
		struct gpu_spare_size * s = &gSpareSizes[i];

		if (s->size == size) {
			e = s;
		} else if (least == NULL || (least->size != 0 && (s->size == 0 || s->last < least->last))) {
			least = s;
		}
	}
	if (e == NULL) {
		if (!missed) {
			return;
		}
		e = least;
		e->size = size;
		e->asked = 0;
	}
	e->last = mach_absolute_time();
	if (missed) {
		e->asked++;
		gSpareMissed++;
	}
	IOLockWakeup(gGPULock, &gSpares, false);
}

static void
spareDrop(struct gpu_spare * s)
{
	if (darwin_gpu_ready()) {
		if (darwin_gpu_unmap(s->address, s->size)) {
			darwin_gpu_address_free(s->address, s->size);
		} else {
			s->memory->retain();
		}
	}
	s->memory->release();
	s->memory = NULL;
	gSpareBytes -= s->size;
	s->size = 0;
}

static void
spareThread(void * parameter __unused, wait_result_t result __unused)
{
	IOLockLock(gGPULock);
	for (;;) {
		uint64_t now = mach_absolute_time(), old, size = 0, deadline;
		struct gpu_spare * slot = NULL;

		nanoseconds_to_absolutetime(GPU_SPARE_SECONDS * NSEC_PER_SEC, &old);
		for (uint32_t i = 0; i < GPU_SPARE_SIZES; i++) {
			if (gSpareSizes[i].size != 0 && now - gSpareSizes[i].last > old) {
				bzero(&gSpareSizes[i], sizeof(gSpareSizes[i]));
			}
		}
		for (uint32_t i = 0; i < GPU_SPARES; i++) {
			bool wanted = false;

			if (gSpares[i].memory == NULL || gSpares[i].making) {
				continue;
			}
			for (uint32_t j = 0; j < GPU_SPARE_SIZES; j++) {
				wanted |= gSpareSizes[j].size == gSpares[i].size;
			}
			if (!wanted) {
				spareDrop(&gSpares[i]);
			}
		}
		for (uint32_t j = 0; size == 0 && j < GPU_SPARE_SIZES && darwin_gpu_ready(); j++) {
			struct gpu_spare_size * e = &gSpareSizes[j];
			uint32_t have = 0;

			if (e->size == 0 || gSpareBytes + e->size > GPU_SPARE_BYTES) {
				continue;
			}
			for (uint32_t i = 0; i < GPU_SPARES; i++) {
				have += (gSpares[i].memory != NULL || gSpares[i].making) && gSpares[i].size == e->size;
			}
			if (have < MIN(e->asked, (uint32_t) GPU_SPARE_EACH)) {
				size = e->size;
			}
		}
		for (uint32_t i = 0; size != 0 && slot == NULL && i < GPU_SPARES; i++) {
			if (gSpares[i].memory == NULL && !gSpares[i].making) {
				slot = &gSpares[i];
			}
		}
		if (slot == NULL) {
			clock_interval_to_deadline(30, NSEC_PER_SEC, &deadline);
			(void) IOLockSleepDeadline(gGPULock, &gSpares, deadline, THREAD_UNINT);
			continue;
		}
		slot->making = true;
		slot->size = size;
		gSpareBytes += size;
		IOLockUnlock(gGPULock);

		IOBufferMemoryDescriptor * memory = gpuMakeMemory(size);
		uint64_t address = 0;
		bool mapped = memory != NULL;

		IOLockLock(gGPULock);
		if (mapped && (!darwin_gpu_ready() || (address = darwin_gpu_address(size)) == 0)) {
			mapped = false;
		}
		for (uint64_t offset = 0; mapped && offset < size; offset += 4096) {
			IOByteCount got = 0;
			addr64_t phys = memory->getPhysicalSegment(offset, &got, kIOMemoryMapperNone);

			mapped = phys != 0 && darwin_gpu_map(address + offset, phys, false);
			if (mapped && ((offset >> 12) + 1) % GPU_SPARE_RUN == 0 && offset + 4096 < size) {
				/* (the lock let go: the GPU elsewhere, the GSI, takes what has come so far as a buffer of its own) */
				mapped = darwin_gpu_mapped();
				IOLockUnlock(gGPULock);
				IOLockLock(gGPULock);
				mapped = mapped && darwin_gpu_ready();
			}
		}
		if (mapped && darwin_gpu_mapped()) {
			slot->memory = memory;
			slot->address = address;
			gSpareMade++;
		} else {
			if (address != 0 && darwin_gpu_ready()) {
				if (darwin_gpu_unmap(address, size)) {
					darwin_gpu_address_free(address, size);
				} else {
					memory->retain();
				}
			}
			if (memory != NULL) {
				memory->release();
			}
			slot->size = 0;
			gSpareBytes -= size;
			clock_interval_to_deadline(5, NSEC_PER_SEC, &deadline);
			slot->making = false;
			(void) IOLockSleepDeadline(gGPULock, &gSpareMade, deadline, THREAD_UNINT);
			continue;
		}
		slot->making = false;
	}
}

static void
spareStart(void)
{
	thread_t thread;

	if (gGPUSpare != 0 &&
	    kernel_thread_start_priority((thread_continue_t) spareThread, NULL, GPU_SPARE_PRIORITY, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
		IOLog("DarwinGPU: pre-allocated spare buffers enabled (%llu-%llu MiB, %u each, %llu MiB max; gpu_spare=0 to disable)\n",
		    GPU_SPARE_FROM >> 20, GPU_SPARE_TO >> 20, GPU_SPARE_EACH, GPU_SPARE_BYTES >> 20);
	}
}

OSDefineMetaClassAndStructors(DarwinGPUUserClient, IOUserClient);

/*
 * The clients there are, for a submission the core does not finish: whose command buffers it was in (gpuSayWhose). A
 * hang during the control centre's animation (scan2's run, 25.11) left a submission and two addresses, and nothing to
 * say which program's work it was.
 */
#define GPU_CLIENTS     64
static DarwinGPUUserClient * gGPUClients[GPU_CLIENTS];

/* With the lock held: what the client has -- its own buffers' bytes, the surfaces' it draws into, how many, what it keeps */
void
DarwinGPUUserClient::memoryUse(uint64_t * own, uint64_t * surfaces, uint32_t * buffers, uint64_t * kept) const
{
	*own = *surfaces = 0;
	*buffers = 0;
	for (uint32_t i = 0; fBuffers != NULL && i < GPU_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL) {
			(*buffers)++;
			*(fBuffers[i].surface != NULL ? surfaces : own) += fBuffers[i].size;
		}
	}
	*kept = fKeptBytes;
}

/* With the lock held: the kept buffers given back longer than AGE ago let go (AGE 0: all of them); the bytes let go */
uint64_t
DarwinGPUUserClient::trimKept(uint64_t now, uint64_t age)
{
	uint64_t freed = 0;

	for (uint32_t i = 0; i < GPU_KEPT; i++) {
		if (fKept[i].memory != NULL && (age == 0 || now - fKept[i].since > age)) {
			freed += fKept[i].size;
			dropKept(&fKept[i]);
		}
	}
	return freed;
}

/*
 * The kept buffers (struct gpu_kept) were let go only when their own program asked for a buffer again: a program gone to
 * the background, or one that stopped animating, held up to GPU_KEPT_BYTES of them for good -- memory that is no
 * task's, which the memory status (jetsam) neither counts against anybody nor can take back. After a few tours of the
 * system the IOKit's wired memory had grown 620 -> 857 MB (28.11, warm2-4). Now every GPU_TRIM_EVERY seconds, those given
 * back longer than darwin_gpu_kept_seconds ago go, and all of them while the system's memory is low (memorystatus_level
 * under GPU_TRIM_LOW per cent) -- and all of them, every program's, before a buffer or a surface is refused for want of
 * memory (darwin_gpu_trim_all).
 */
#define GPU_TRIM_EVERY  5
#define GPU_TRIM_LOW    15
extern "C" unsigned int memorystatus_level;     /* (bsd/kern/kern_memorystatus.c: the memory available, per cent) */
static thread_call_t gGPUTrimCall;
static uint64_t gGPUTrimmed;                    /* bytes let go so, for the report */

extern "C" uint64_t
darwin_gpu_trim_all(void)
{
	uint64_t freed = 0, now = mach_absolute_time();

	if (gGPULock == NULL) {
		return 0;
	}
	IOLockLock(gGPULock);
	for (unsigned i = 0; i < GPU_CLIENTS; i++) {
		if (gGPUClients[i] != NULL) {
			freed += gGPUClients[i]->trimKept(now, 0);
		}
	}
	gGPUTrimmed += freed;
	IOLockUnlock(gGPULock);
	return freed;
}

static void
gpuTrim(thread_call_param_t unused0 __unused, thread_call_param_t unused1 __unused)
{
	uint32_t seconds = darwin_gpu_kept_seconds;
	uint64_t deadline;

	if (memorystatus_level != 0 && memorystatus_level < GPU_TRIM_LOW) {
		darwin_gpu_trim_all();
	} else if (seconds != 0) {
		uint64_t now = mach_absolute_time(), age, freed = 0;

		nanoseconds_to_absolutetime((uint64_t) seconds * NSEC_PER_SEC, &age);
		IOLockLock(gGPULock);
		for (unsigned i = 0; i < GPU_CLIENTS; i++) {
			if (gGPUClients[i] != NULL) {
				freed += gGPUClients[i]->trimKept(now, age);
			}
		}
		gGPUTrimmed += freed;
		IOLockUnlock(gGPULock);
	}
	clock_interval_to_deadline(GPU_TRIM_EVERY, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(gGPUTrimCall, deadline);
}

/* With the lock held: its own buffers by size, and how many of them are its own pages (userBuffer), for the report */
const char *
DarwinGPUUserClient::sizes(void) const
{
	static char text[224];  /* (as line()'s) */
	uint32_t n[5] = { 0 }, pages = 0;
	uint64_t bytes[5] = { 0 }, pageBytes = 0;

	for (uint32_t i = 0; fBuffers != NULL && i < GPU_BUFFERS; i++) {
		const struct gpu_buffer * b = &fBuffers[i];
		unsigned k;

		if (b->memory == NULL || b->surface != NULL) {
			continue;
		}
		for (k = 0; k < 4 && b->size >= (1ull << (20 + 2 * k)); k++) {
		}
		n[k]++;
		bytes[k] += b->size;
		if (b->client) {
			pages++;
			pageBytes += b->size;
		}
	}
	snprintf(text, sizeof(text), "%6s %-20s own by size: under 1 MB %u (%llu MB), to 4 MB %u (%llu), to 16 MB %u (%llu), "
	    "to 64 MB %u (%llu), more %u (%llu); its own pages %u (%llu MB)", "", "", n[0], bytes[0] >> 20, n[1], bytes[1] >> 20,
	    n[2], bytes[2] >> 20, n[3], bytes[3] >> 20, n[4], bytes[4] >> 20, pages, pageBytes >> 20);
	return text;
}

/*
 * What the GPU's clients hold, for sysctl kern.darwin.gpu_memory (bsd/dev/board/gpu/adreno_queue.c): a line a client -- its pid
 * and name, its buffers, the bytes of its own and of the surfaces it draws into, what it keeps for later; for one that
 * holds GPU_REPORT_SIZES or more of its own, a second line with those by size --, the totals, and the surfaces'
 * (MiniIOSurfaceReport). Asked rarely: every buffer of every client is looked at.
 */
#define GPU_REPORT_SIZES        (64ull << 20)   /* a client holding this much of its own: its buffers by size as well */

extern "C" int
darwin_gpu_memory_report(char * out, size_t room)
{
	size_t at = 0;
	uint64_t allOwn = 0, allSurfaces = 0, allKept = 0;
	uint32_t clients = 0;

	if (gGPULock == NULL || room == 0) {
		return 0;
	}
	IOLockLock(gGPULock);
	for (unsigned i = 0; i < GPU_CLIENTS; i++) {
		DarwinGPUUserClient * c = gGPUClients[i];
		uint64_t own, surfaces, kept;
		uint32_t buffers;

		if (c == NULL) {
			continue;
		}
		c->memoryUse(&own, &surfaces, &buffers, &kept);
		clients++;
		allOwn += own;
		allSurfaces += surfaces;
		allKept += kept;
		if (at < room) {
			at += (size_t) snprintf(out + at, room - at, "%s\n", c->line(own, surfaces, buffers, kept));
		}
		if (at < room && own >= GPU_REPORT_SIZES) {
			at += (size_t) snprintf(out + at, room - at, "%s\n", c->sizes());
		}
		/* (what its mappings keep of surfaces and buffers that are gone) */
		uint32_t held[2];
		uint64_t heldBytes[2];
		MiniIOSurfaceHeld(c->task(), held, heldBytes);
		if (at < room && held[0] + held[1] != 0) {
			at += (size_t) snprintf(out + at, room - at, "%27s still maps %u surfaces' memory that are gone (%llu MB), and %u "
			    "buffers' (%llu MB)\n", "", held[1], heldBytes[1] >> 20, held[0], heldBytes[0] >> 20);
		}
	}
	if (at < room) {
		at += (size_t) snprintf(out + at, room - at, "gpu: %u clients, own %llu MB, surfaces %llu MB, kept %llu MB; trimmed %llu MB so far\n",
		    clients, allOwn >> 20, allSurfaces >> 20, allKept >> 20, gGPUTrimmed >> 20);
	}
	IOLockUnlock(gGPULock);
	if (at < room) {
		uint64_t count, bytes, keptBytes;

		MiniIOSurfaceReport(&count, &bytes, &keptBytes);
		at += (size_t) snprintf(out + at, room - at, "surfaces: %llu, %llu MB; %llu MB of memory kept for the next\n", count, bytes >> 20,
		    keptBytes >> 20);
		uint32_t held[2];
		uint64_t heldBytes[2];
		MiniIOSurfaceHeld(NULL, held, heldBytes);
		if (at < room && held[0] + held[1] != 0) {
			at += (size_t) snprintf(out + at, room - at, "still held by somebody: the memory of %u surfaces that are gone, %llu MB, "
			    "and of %u of the GPU's buffers, %llu MB\n", held[1], heldBytes[1] >> 20, held[0], heldBytes[0] >> 20);
		}
		uint64_t syncs, waits, waited;
		MiniIOSurfaceLockReport(&syncs, &waits, &waited);
		if (at < room) {
			at += (size_t) snprintf(out + at, room - at, "surface locks after the GPU drew: %llu, %llu of them waited for it, %llu us in all\n",
			    syncs, waits, waited);
		}
	}
	return (int) (at < room ? at : room - 1);
}

/*
 * With the lock held, boot-arg gpu_hang_dump=1 (a diagnostic): the command buffer a GPU that does not answer is in, for
 * the host to take apart, WORDS of it from ADDRESS on (the GPU's) into the log, eight a line after their place -- and,
 * to DEPTH levels, what its packets run of this program's memory: the command buffers CP_INDIRECT_BUFFER calls and
 * the state groups CP_SET_DRAW_STATE names, so that the draw it is in can be told. "gpu hang: ADDRESS AT/WORDS w0..w7".
 */
#define GPU_HANG_DUMP_MOST      (64 * 1024)     /* words, all levels together */
#define GPU_HANG_DUMP_TARGETS   64

void
DarwinGPUUserClient::dump(uint64_t address, uint32_t words, uint32_t depth)
{
	static uint32_t dumped;
	static uint64_t seen[GPU_HANG_DUMP_TARGETS];
	static uint32_t seenCount;
	uint32_t on = 0, w[8];
	const struct gpu_buffer * b = NULL;

	if (!PE_parse_boot_argn("gpu_hang_dump", &on, sizeof(on)) || on == 0) {
		return;
	}
	if (depth == 0xffffffff) {              /* (a new report) */
		dumped = seenCount = 0;
		return;
	}
	for (uint32_t i = 0; fBuffers != NULL && i < GPU_BUFFERS && b == NULL; i++) {
		if (fBuffers[i].memory != NULL && fBuffers[i].surface == NULL && address >= fBuffers[i].address &&
		    address < fBuffers[i].address + fBuffers[i].size) {
			b = &fBuffers[i];
		}
	}
	for (uint32_t i = 0; i < seenCount; i++) {
		if (seen[i] == address) {
			return;
		}
	}
	if (b == NULL || words == 0 || words > (b->size - (address - b->address)) / 4 || dumped + words > GPU_HANG_DUMP_MOST ||
	    seenCount == GPU_HANG_DUMP_TARGETS) {
		return;
	}
	seen[seenCount++] = address;
	dumped += words;

	uint32_t * all = (uint32_t *) IOMallocZeroData(words * 4);

	if (all == NULL || b->memory->readBytes(address - b->address, all, words * 4) != words * 4) {
		if (all != NULL) {
			IOFreeData(all, words * 4);
		}
		return;
	}
	for (uint32_t at = 0; at < words; at += 8) {
		bzero(w, sizeof(w));
		bcopy(all + at, w, IOMin(words - at, 8u) * 4);
		printf("gpu hang: %llx %05x/%05x %08x %08x %08x %08x %08x %08x %08x %08x\n", (unsigned long long) address, at, words,
		    w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
	}
	/* (a6xx's packets: type 7 the CP's, its count in bits 0-13, its opcode in 16-22; type 4 registers, the count in bits 0-6) */
	for (uint32_t at = 0; depth > 0 && at < words;) {
		const uint32_t h = all[at];

		if ((h >> 28) == 7) {
			const uint32_t op = (h >> 16) & 0x7f, count = h & 0x3fff;
			const uint32_t * p = all + at + 1;

			if (at + 1 + count > words) {
				break;
			}
			if (op == 0x3f && count >= 3) {                        /* CP_INDIRECT_BUFFER: address, size */
				dump(p[0] | (uint64_t) p[1] << 32, p[2] & 0xfffff, depth - 1);
			} else if (op == 0x43) {                                /* CP_SET_DRAW_STATE: count and flags, address */
				for (uint32_t g = 0; g + 2 < count; g += 3) {
					if ((p[g] & 0xffff) != 0) {
						dump(p[g + 1] | (uint64_t) p[g + 2] << 32, p[g] & 0xffff, depth - 1);
					}
				}
			}
			at += 1 + count;
		} else if ((h >> 28) == 4) {
			at += 1 + (h & 0x7f);
		} else {
			at++;
		}
	}
	IOFreeData(all, words * 4);
}

/*
 * With the lock held: the program whose buffer ADDRESS (the GPU's) is in, said, and whether there was one. WORDS: of the
 * command buffer there, 0 if not known
 */
bool
DarwinGPUUserClient::says(uint64_t address, const char * which, uint32_t words)
{
	for (uint32_t i = 0; fBuffers != NULL && i < GPU_BUFFERS; i++) {
		const struct gpu_buffer * b = &fBuffers[i];

		if (b->memory != NULL && address >= b->address && address < b->address + b->size) {
			darwin_tl("DarwinGPU: %s at %#llx is %s's (pid %d): its buffer %u of %llu KB, %#llx into it%s; its submissions %u, the last %u\n",
			    which, (unsigned long long) address, fName, fPid, i + 1, (unsigned long long) (b->size >> 10),
			    (unsigned long long) (address - b->address), b->surface != NULL ? ", a surface's" : "", fSubmits, fLastFence);
			if (words != 0 && b->surface == NULL) {
				dump(0, 0, 0xffffffff);
				dump(address, words, 2);
			}
			return true;
		}
	}
	return false;
}

static void
gpuSayWhose(void)
{
	uint64_t ib[2] = { 0, 0 };
	uint32_t words = 0;
	static const char * const which[2] = { "the first command buffer", "the second command buffer" };

	darwin_gpu_ib(ib, &words);
	for (unsigned k = 0; k < 2; k++) {
		bool said = false;

		for (unsigned i = 0; i < GPU_CLIENTS && !said && ib[k] != 0; i++) {
			said = gGPUClients[i] != NULL && gGPUClients[i]->says(ib[k], which[k], k == 0 ? words : 0);
		}
		if (!said && ib[k] != 0) {
			darwin_tl("DarwinGPU: %s at %#llx is in no client's buffers\n", which[k], (unsigned long long) ib[k]);
		}
	}
}

bool
DarwinGPUUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	/* (held: the requests that wire its pages name it, and a request from whoever has the connection may come after it is gone) */
	fTask = owningTask;
	task_reference(fTask);
	return true;
}

bool
DarwinGPUUserClient::start(IOService * provider)
{
	if (!darwin_gpu_ready() || !IOUserClient::start(provider)) {
		return false;
	}
	fBuffers = IONewZero(struct gpu_buffer, GPU_BUFFERS);
	fWritten = gpuCleaned() ? IONewZero(uint32_t, GPU_BUFFERS) : NULL;   /* (none: fWrittenAll every time) */
	fLeft = IONewZero(struct gpu_left, GPU_LEFT);
	fLeftRoom = fLeft != NULL ? GPU_LEFT : 0;
	fPid = proc_selfpid();
	proc_name(fPid, fName, sizeof(fName));
	fYields = strcmp(fName, "backboardd") != 0;
	if (fBuffers != NULL) {
		bool first = false;

		IOLockLock(gGPULock);
		for (unsigned i = 0; i < GPU_CLIENTS; i++) {
			if (gGPUClients[i] == NULL) {
				gGPUClients[i] = this;
				break;
			}
		}
		if (gGPUTrimCall == NULL) {
			gGPUTrimCall = thread_call_allocate_with_options(gpuTrim, NULL, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
			first = gGPUTrimCall != NULL;
		}
		IOLockUnlock(gGPULock);
		if (first) {
			uint64_t deadline;

			clock_interval_to_deadline(GPU_TRIM_EVERY, NSEC_PER_SEC, &deadline);
			thread_call_enter_delayed(gGPUTrimCall, deadline);
		}
	}
	return fBuffers != NULL;
}

/*
 * With the lock held, and the GPU done with everything it has been given (`idle`). If it is
 * not -- it has stopped answering -- the buffer's memory stays the GPU's for good: it may yet be
 * written, and must not be somebody else's by then.
 */
void
DarwinGPUUserClient::freeBuffer(struct gpu_buffer * slot)
{
	/*
	 * gpuWait() below lets go of the lock: take the buffer out of its handle first and work on a copy, so that
	 * a second close of the same handle (or the client's closing) cannot free the same memory and address twice.
	 */
	struct gpu_buffer saved = *slot;
	struct gpu_buffer * b = &saved;

	slot->memory = NULL;
	slot->surface = NULL;
	slot->map = NULL;
	slot->client = false;
	fBufferCount--;
	fBufferBytes -= b->size;

	bool busy = darwin_gpu_ready() && b->fence != 0 && !darwin_gpu_done(b->fence);

	if (busy && fLeftCount == fLeftRoom) {
		reap();                                 /* (those the GPU is done with by now make room first) */
	}
	if (busy && fLeftCount == fLeftRoom && fLeftRoom < GPU_LEFT_MOST) {
		/* (more room, not a wait: GPU_LEFT_MOST. IONew with gGPULock held: a mutex, which may sleep) */
		const uint32_t room = MIN(fLeftRoom != 0 ? 2 * fLeftRoom : (uint32_t) GPU_LEFT, (uint32_t) GPU_LEFT_MOST);
		struct gpu_left * more = IONewZero(struct gpu_left, room);

		if (more != NULL) {
			if (fLeft != NULL) {
				memcpy(more, fLeft, sizeof(*fLeft) * fLeftCount);
				IODelete(fLeft, struct gpu_left, fLeftRoom);
			}
			fLeft = more;
			fLeftRoom = room;
		}
	}
	if (busy && fLeftCount == fLeftRoom) {
		busy = !gpuWait(b->fence, 1000);        /* (nowhere to keep it: this one is waited for) */
	}
	if (busy && fLeftCount < fLeftRoom) {
		struct gpu_left * left = &fLeft[fLeftCount++];

		left->memory = b->memory;
		left->map = b->map;
		left->surface = b->surface;
		left->client = b->client;
		left->address = b->address;
		left->size = b->size;
		left->fence = b->fence;
		left->flags = b->flags;
	} else {
		if (busy) {
			static uint32_t said;

			/*
			 * The GPU may still write it, its SMMU mapping is left: the pages under it are kept for good -- the buffer's own
			 * memory (for a surface made around its maker's memory that is the snapshot or the maker's pages, not the
			 * surface's state page), and the surface itself, whose going would free the snapshot and let the maker's
			 * pages go
			 */
			b->memory->retain();
			if (b->surface != NULL) {
				b->surface->retain();
			}
			if (said++ < 8) {
				IOLog("DarwinGPU: the GPU is not done with what it was given: a buffer of %llu bytes stays its own\n", b->size);
			}
		} else if (b->surface == NULL && !b->client && darwin_gpu_ready() &&
		    keep(b->memory, b->kernel, b->address, b->size, b->flags)) {
			b->memory = NULL;               /* (now the kept one's) */
		} else if (darwin_gpu_ready()) {
			if (darwin_gpu_unmap(b->address, b->size)) {
				darwin_gpu_address_free(b->address, b->size);
			} else {
				if (b->memory != NULL) b->memory->retain();    /* (the 3D core may still reach them: the pages, and the addresses, stay its own) */
			}
		}
		if (b->map != NULL) {
			b->map->release();
		}
		if (b->memory != NULL && b->surface == NULL) {
			MiniIOSurfaceMemoryBack(b->memory, false);
		} else if (b->memory != NULL) {
			b->memory->release();           /* (the surface's, which has its own) */
		}
		if (b->surface != NULL) {
			MiniIOSurfaceDrop(b->surface);
		}
	}
}

/* The buffers that were given back early and that the GPU is done with now: freed. With the lock held. */
void
DarwinGPUUserClient::reap(void)
{
	for (uint32_t i = 0; i < fLeftCount;) {
		struct gpu_left * left = &fLeft[i];

		if (darwin_gpu_ready() && !darwin_gpu_done(left->fence)) {
			i++;
			continue;
		}
		if (left->surface == NULL && !left->client && darwin_gpu_ready() &&
		    keep(left->memory, NULL, left->address, left->size, left->flags)) {
			left->memory = NULL;
		} else if (darwin_gpu_ready()) {
			if (darwin_gpu_unmap(left->address, left->size)) {
				darwin_gpu_address_free(left->address, left->size);
			} else {
				if (left->memory != NULL) left->memory->retain(); /* (the 3D core may still reach them: the pages, and the addresses, stay its own) */
			}
		}
		if (left->map != NULL) {
			left->map->release();
		}
		if (left->memory != NULL && left->surface == NULL) {
			MiniIOSurfaceMemoryBack(left->memory, false);
		} else if (left->memory != NULL) {
			left->memory->release();
		}
		if (left->surface != NULL) {
			MiniIOSurfaceDrop(left->surface);
		}
		*left = fLeft[--fLeftCount];
	}
}

/*
 * Everything of the client's given back, with the lock held (which freeBuffer() may let go of for a while): its buffers,
 * those given back early that the GPU is done with now, and those kept for it.
 */
void
DarwinGPUUserClient::giveBack(void)
{
	for (unsigned i = 0; i < GPU_PROMISES; i++) {
		if (fPromised[i] != NULL) {
			kept(i);
		}
	}
	for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL) {
			freeBuffer(&fBuffers[i]);
		}
	}
	reap();
	for (uint32_t i = 0; i < GPU_KEPT; i++) {
		dropKept(&fKept[i]);
	}
}

IOReturn
DarwinGPUUserClient::clientClose(void)
{
	if (fBuffers != NULL) {
		IOLockLock(gGPULock);
		for (unsigned i = 0; i < GPU_CLIENTS; i++) {
			if (gGPUClients[i] == this) {
				gGPUClients[i] = NULL;
			}
		}
		/*
		 * Closed before anything is given back, not after: the waits here and in freeBuffer() let go of the lock, and a call
		 * on its way that took it then put its buffer into a place already passed, which nobody gave back -- wired pages,
		 * GPU addresses and a surface held for good. Now nothing is put into the table once this is set (newBuffer,
		 * gemNew) and nothing more is kept (keep).
		 */
		fClosed = true;
		/*
		 * what the client had the GPU do last may still be going on, in these buffers (its own last submission: every fence
		 * of its buffers is one of its own. Not all the GPU had been given -- another program's second of work queued behind
		 * it was waited for here, and then said to be a GPU that had stopped answering, reset or given up for the run)
		 */
		if (darwin_gpu_ready() && fLastFence != 0) {
			gpuWait(fLastFence, 1000);
		}
		giveBack();
		if (fLeftCount != 0) {
			IOLog("DarwinGPU: the GPU is not done with %u buffers of a program that is gone: they stay its own\n", fLeftCount);
		}
		IOLockUnlock(gGPULock);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
DarwinGPUUserClient::free(void)
{
	if (fBuffers != NULL) {
		/*
		 * (what is still here: a buffer given back by a call that was waiting for the GPU while the client closed -- early,
		 * to be freed once the GPU is done -- or everything, for a client that never was closed. Given back as at close;
		 * the table is empty after clientClose() otherwise, as nothing is put into it once it has closed.)
		 */
		if (gGPULock != NULL) {
			IOLockLock(gGPULock);
			fClosed = true;
			giveBack();
			IOLockUnlock(gGPULock);
		}
		IODelete(fBuffers, struct gpu_buffer, GPU_BUFFERS);
		fBuffers = NULL;
	}
	if (fWritten != NULL) {
		IODelete(fWritten, uint32_t, GPU_BUFFERS);
		fWritten = NULL;
	}
	if (fTask != NULL) {
		task_deallocate(fTask);
		fTask = NULL;
	}
	if (fLeft != NULL) {
		IODelete(fLeft, struct gpu_left, fLeftRoom);
		fLeft = NULL;
		fLeftRoom = 0;
	}
	IOUserClient::free();
}

struct gpu_buffer *
DarwinGPUUserClient::buffer(uint32_t handle)
{
	if (handle == 0 || handle > GPU_BUFFERS || fBuffers[handle - 1].memory == NULL) {
		/* (a program that names a buffer it has given back draws into somebody else's next: worth knowing) */
		if (handle != 0 && fStrangers++ < 16) {
			IOLog("DarwinGPU: buffer %u is asked for and is not there\n", handle);
		}
		return NULL;
	}
	return &fBuffers[handle - 1];
}

/*
 * gpuCleaned(), with the lock held: what the GPU wrote into the buffers the program sees, in the submissions done by now,
 * dropped from this processor's caches -- the lines a core fetched while the GPU wrote, which would be read in place of
 * the GPU's. After every wait that found the GPU done (a fence's, a buffer's): when a program reads what it had drawn.
 */
void
DarwinGPUUserClient::dropWritten(void)
{
	const uint32_t n = fWrittenAll ? GPU_BUFFERS : fWrittenCount;
	uint32_t kept = 0;
	bool left = false;
	uint64_t began;

	if (n == 0 || fBuffers == NULL) {
		return;
	}
	began = mach_absolute_time();
	for (uint32_t i = 0; i < n; i++) {
		const uint32_t at = fWrittenAll ? i : fWritten[i];
		struct gpu_buffer * b = &fBuffers[at];

		if (b->memory == NULL || b->gpuWrote == 0) {
			continue;                               /* (given back since, or dropped already) */
		}
		if (!darwin_gpu_done(b->gpuWrote)) {
			if (fWritten != NULL && kept < GPU_BUFFERS) {
				fWritten[kept++] = at;          /* (kept <= i: the list is read ahead of where it is written) */
			} else {
				left = true;
			}
			continue;
		}
		b->gpuWrote = 0;
		if (b->kernel != NULL) {
			darwin_gpu_to_memory(b->kernel, b->flushSize ? b->flushSize : b->size);
		} else {
			pushPhysical(b->memory, 0, b->size);
		}
		gGPUStat.dropped += b->flushSize ? b->flushSize : b->size;
		gGPUStat.drops++;
	}
	fWrittenCount = kept;
	fWrittenAll = left;
	gGPUStat.dropping += mach_absolute_time() - began;
}

/*
 * A handle and addresses of the GPU's for `size` bytes of a memory descriptor, from byte `from`
 * of it on (wired memory; both in whole pages). With the lock held; NULL: there is no room.
 */
struct gpu_buffer *
DarwinGPUUserClient::newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t flags, uint32_t * handle,
    uint64_t shift, uint64_t length)
{
	struct gpu_buffer * b = NULL;
	bool mapped = true;

	/*
	 * (the client has closed: clientClose() is giving its buffers back, or has, and one put in now -- the memory of a call
	 * that was on its way, prepared before the lock was taken -- would be nobody's to give back: wired pages, GPU addresses
	 * and a surface held for good. The caller undoes what it made, as for no room.)
	 */
	if (fClosed) {
		return NULL;
	}
	for (uint32_t n = 0; n < GPU_BUFFERS; n++) {
		uint32_t i = (fNextBuffer + n) % GPU_BUFFERS;

		if (fBuffers[i].memory == NULL) {
			b = &fBuffers[i];
			*handle = i + 1;
			fNextBuffer = i + 1;
			break;
		}
	}
	/*
	 * Memory the GPU has for good (gsi: the display's memory, where the window server's frames are made --
	 * MiniIOSurfaceSetScanout()): at the address it has there, in one piece, nothing entered or given back
	 * (darwin_gpu_fixed()). The pages past `length` are the memory's own that follow, not the last one again.
	 */
	uint64_t fixed = 0;
	if (b != NULL && shift == 0) {
		IOByteCount got = 0;
		const addr64_t first = memory->getPhysicalSegment(from, &got, kIOMemoryMapperNone);

		fixed = first != 0 && got >= size ? darwin_gpu_fixed(first, size) : 0;
	}
	if (b == NULL || (b->address = fixed != 0 ? fixed : darwin_gpu_address(size)) == 0) {
		if (gpuRefusalSaid()) {
			IOLog("DarwinGPU: no %s left for a buffer of %llu bytes\n", b ? "addresses" : "handles", size);
		}
		return NULL;
	}
	for (uint64_t offset = 0; offset < size && mapped && fixed == 0; offset += 4096) {
		IOByteCount got = 0;
		addr64_t phys;

		/*
		 * `shift`: memory that does not start on a page of the GPU's (a program's own, which a
		 * surface was made around): GPU page n holds the physical page that byte n * 4096 - shift
		 * of the memory is in, so the memory's first byte is at the buffer's `shift`. No byte past
		 * `length` is asked for: the last page is the one the last byte is in.
		 */
		if (shift != 0 || length != 0) {
			uint64_t at = offset > shift ? offset - shift : 0;

			if (length != 0 && at >= length) {
				at = length - 1;
			}
			phys = memory->getPhysicalSegment(from + at, &got, kIOMemoryMapperNone) & ~(addr64_t) 4095;
		} else {
			phys = memory->getPhysicalSegment(from + offset, &got, kIOMemoryMapperNone);
		}

		mapped = phys != 0 && darwin_gpu_map(b->address + offset, phys, flags & MSM_BO_GPU_READONLY);
	}
	/* (the buffer whose pages came in: entered, or, where the GPU is elsewhere, perhaps refused there) */
	mapped = fixed != 0 || (darwin_gpu_mapped() && mapped);
	if (!mapped) {
		if (darwin_gpu_unmap(b->address, size)) {
			darwin_gpu_address_free(b->address, size);
		} else {
			/* (the 3D core may still reach those entered: the pages, and the addresses, stay its own -- wired once more,
			 * as whoever called here lets go of what it wired) */
			(void)memory->prepare();
			memory->retain();
		}
		if (gpuRefusalSaid()) {
			IOLog("DarwinGPU: a buffer of %llu bytes cannot be entered into the GPU's address space\n", size);
		}
		return NULL;
	}
	b->size = size;
	b->flags = flags;
	b->seed = 0;
	b->pushed = 0;
	b->seen = false;
	b->fence = 0;
	b->flushSize = 0;
	b->flushed = 0;
	b->gpuWrote = 0;
	b->surface = NULL;
	b->map = NULL;
	b->client = false;
	fBufferCount++;
	fBufferBytes += size;
	return b;
}

/* With the lock held. */
void
DarwinGPUUserClient::dropKept(struct gpu_kept * k)
{
	if (k->memory == NULL) {
		return;
	}
	if (darwin_gpu_ready()) {
		if (darwin_gpu_unmap(k->address, k->size)) {
			darwin_gpu_address_free(k->address, k->size);
		} else {
			k->memory->retain();    /* (the 3D core may still reach them: the pages, and the addresses, stay its own) */
		}
	}
	MiniIOSurfaceMemoryBack(k->memory, false);
	k->memory = NULL;
	fKeptBytes -= k->size;
}

/* With the lock held, the GPU done with the buffer: kept if it is worth it (those kept longest make way). */
bool
DarwinGPUUserClient::keep(IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size, uint32_t flags)
{
	if (flags & GPU_BUFFER_HOST) {
		return false;                   /* the program's own pages: never another's */
	}
	if (fClosed) {
		return false;                   /* (the kept ones were given back as the client closed: none is kept after) */
	}
	struct gpu_kept * place = NULL;

	if (gGPUKeep == 0 || size < GPU_KEEP_FROM || size > GPU_KEPT_BYTES / 4 || memory == NULL ||
	    (kernel == NULL && OSDynamicCast(IOBufferMemoryDescriptor, memory) == NULL)) {
		return false;
	}
	for (;;) {
		struct gpu_kept * oldest = NULL;

		place = NULL;
		for (uint32_t i = 0; i < GPU_KEPT; i++) {
			if (fKept[i].memory == NULL) {
				place = place != NULL ? place : &fKept[i];
			} else if (oldest == NULL || fKept[i].since < oldest->since) {
				oldest = &fKept[i];
			}
		}
		if (place != NULL && fKeptBytes + size <= GPU_KEPT_BYTES) {
			break;
		}
		dropKept(oldest);
	}
	place->memory = memory;
	place->kernel = kernel != NULL ? kernel : (uint8_t *) OSDynamicCast(IOBufferMemoryDescriptor, memory)->getBytesNoCopy();
	place->address = address;
	place->size = size;
	place->flags = flags;
	place->since = mach_absolute_time();
	fKeptBytes += size;
	return true;
}

IOReturn
DarwinGPUUserClient::gemNew(struct msm_gem_new * request)
{
	uint64_t size = round_page_64(request->size), began = mach_absolute_time();
	struct gpu_buffer * b;
	IOBufferMemoryDescriptor * memory;

	if (size == 0 || size > GPU_BUFFER_MAX) {
		return kIOReturnBadArgument;
	}
#if DARWIN_GSI
	/*
	 * Sizes in classes an eighth of a power of two apart, so that a buffer kept serves a size a little different: an
	 * animation asks for sizes that change from frame to frame, and a new buffer is 7 to 16 ms here (POCO X5 Pro).
	 * At most an eighth more memory; the caller never sees past what it asked for.
	 */
	if (size > (128u << 10)) {
		const uint64_t step = (1ull << (63 - __builtin_clzll(size))) >> 3;
		const uint64_t fits = round_page_64((size + step - 1) & ~(step - 1));

		if (fits <= GPU_BUFFER_MAX) {
			size = fits;
		}
	}
#endif
	/* one kept of this size and kind, if there is one (the one kept last: likeliest still in the caches' way) */
	IOLockLock(gGPULock);
	if (fClosed) {
		IOLockUnlock(gGPULock);
		return kIOReturnNotOpen;                /* (nothing is put in the table once the client has closed: newBuffer) */
	}
	struct gpu_kept * found = NULL;
	uint64_t old;

	nanoseconds_to_absolutetime(GPU_KEPT_SECONDS * NSEC_PER_SEC, &old);
	for (uint32_t i = 0; i < GPU_KEPT; i++) {
		struct gpu_kept * k = &fKept[i];

		if (k->memory != NULL && began - k->since > old) {
			dropKept(k);
		}

		if (k->memory != NULL && k->size == size && k->flags == request->flags && (found == NULL || k->since > found->since)) {
			found = k;
		}
	}
	for (uint32_t n = 0; found != NULL && n < GPU_BUFFERS; n++) {
		uint32_t h = (fNextBuffer + n) % GPU_BUFFERS;

		if (fBuffers[h].memory == NULL) {
			b = &fBuffers[h];
			bzero(b, sizeof(*b));
			b->memory = found->memory;
			b->kernel = found->kernel;
			b->address = found->address;
			b->size = found->size;
			b->flags = found->flags;
			fNextBuffer = h + 1;
			fBufferCount++;
			fBufferBytes += size;
			request->handle = h + 1;
			found->memory = NULL;
			fKeptBytes -= size;
			gGPUStat.given_again++;
			IOLockUnlock(gGPULock);
			if (gGPUKeep == 2 && b->kernel != NULL) {
				bzero(b->kernel, (size_t) b->size);
			}
			return kIOReturnSuccess;
		}
	}
	for (uint32_t i = 0; gGPUSpare != 0 && !(request->flags & MSM_BO_GPU_READONLY) && i < GPU_SPARES; i++) {
		struct gpu_spare * s = &gSpares[i];

		if (s->memory == NULL || s->making || s->size != size) {
			continue;
		}
		for (uint32_t n = 0; n < GPU_BUFFERS; n++) {
			uint32_t h = (fNextBuffer + n) % GPU_BUFFERS;

			if (fBuffers[h].memory == NULL) {
				b = &fBuffers[h];
				bzero(b, sizeof(*b));
				b->memory = s->memory;
				b->kernel = NULL;
				b->address = s->address;
				b->size = size;
				b->flags = request->flags;
				fNextBuffer = h + 1;
				fBufferCount++;
				fBufferBytes += size;
				request->handle = h + 1;
				s->memory = NULL;
				s->size = 0;
				gSpareBytes -= size;
				gSpareGiven++;
				spareAsked(size, false);
				IOLockUnlock(gGPULock);
				return kIOReturnSuccess;
			}
		}
		break;
	}
	IOLockUnlock(gGPULock);
	memory = gpuMakeMemory(size);
	if (memory == NULL) {
		/* Why: the same size from the kernel's shared data range directly, for its error */
		static uint32_t asked;
		if (asked++ < 6) {
			vm_offset_t probe = 0;
			kern_return_t kr = kmem_alloc(kernel_map, &probe, (vm_size_t) size, (kma_flags_t)(KMA_DATA_SHARED | KMA_ZERO), VM_KERN_MEMORY_IOKIT);
			IOLog("DarwinGPU: kmem_alloc of the same %llu bytes: %d; free pages %u, wired %u\n", size, kr, vm_page_free_count,
			    vm_page_wire_count);
			if (kr == KERN_SUCCESS) {
				kmem_free(kernel_map, probe, (vm_size_t) size);
			}
		}
		if (gpuRefusalSaid()) {
			blameSay("DarwinGPU: no memory for a buffer of %llu bytes (%u buffers, %llu MB with this client)\n", size,
			    fBufferCount, fBufferBytes >> 20);
		}
		return kIOReturnNoMemory;
	}
	IOLockLock(gGPULock);
	b = newBuffer(memory, 0, size, request->flags, &request->handle);
	if (b != NULL) {
		b->memory = memory;
		b->kernel = NULL;               /* (no kernel mapping is kept: gpu_cached=1 and gpu_keep=2 have nothing to clear) */
		gGPUStat.made++;
		gGPUStat.making += mach_absolute_time() - began;
		spareAsked(size, true);
	}
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		memory->release();
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

IOReturn
DarwinGPUUserClient::hostBuffer(struct darwin_host * request)
{
	const uint64_t start = trunc_page_64(request->address), end = round_page_64(request->address + request->bytes);
	const uint64_t from = request->address - start, size = (request->bytes + 4095) & ~4095ull;
	struct gpu_buffer * b;
	IOMemoryDescriptor * memory;
	IOReturn ret;

	/*
	 * (the size before it is rounded: bytes within 4095 of 2^64 round to a size of 0, which passed, and the GPU address
	 * given for it was given again to the next buffer)
	 */
	if (request->bytes == 0 || request->bytes > GPU_BUFFER_MAX || (request->address & 4095) != 0 || size == 0 ||
	    size > GPU_BUFFER_MAX || end <= start) {
		return kIOReturnBadArgument;
	}
	memory = IOMemoryDescriptor::withAddressRange(start, end - start, kIODirectionInOut, fTask);
	if (memory == NULL) {
		return kIOReturnNoMemory;
	}
	if ((ret = memory->prepare()) != kIOReturnSuccess) {
		memory->release();
		return ret;
	}
	IOMemoryMap * map = memory->map(kIOMapAnywhere);       /* the kernel's view, to push the program's writes out of the cache */
	if (map == NULL) {
		memory->complete();
		memory->release();
		return kIOReturnVMError;
	}
	IOLockLock(gGPULock);
	b = newBuffer(memory, from, size, GPU_BUFFER_HOST | (request->flags & MSM_BO_GPU_READONLY), &request->handle);
	if (b != NULL) {
		b->memory = memory;
		b->map = map;
		b->kernel = (uint8_t *) map->getVirtualAddress() + from;
		b->flushSize = request->bytes;
		b->seen = true;                 /* the program writes it whenever it likes: pushed out for every submission */
	}
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		map->release();
		memory->complete();
		memory->release();
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

/*
 * What a request says of a surface's pixels: where they start in the buffer (OFFSET, the surface's), their rows, size,
 * FourCC and planes. Of a surface of several planes, plane 0's start and rows, as the GPU's side takes them: GPU
 * lays a two-plane texture's first plane over these and is given the second's by the program (texture.hpp,
 * SurfacePlane: "the kernel describes plane 0 alone"). The surface's own bytesPerRow is its maker's word and need not be
 * plane 0's: the camera's 1654x1240 '420f' frames say 2516 bytes, and 1240 rows of that would run past the chroma plane's
 * start (2077184), whose rows are 1664 (17.12).
 */
static void
describePixels(MiniIOSurface * s, struct darwin_surface * request, uint64_t offset)
{
	request->offset = (uint32_t) offset;
	request->rowBytes = s->info.bytesPerRow;
	if (s->info.planeCount > 1) {
		request->offset = (uint32_t) (offset + s->planes[0].offset);
		request->rowBytes = s->planes[0].bytesPerRow;
	}
	request->width = s->info.width;
	request->height = s->info.height;
	request->pixelFormat = s->info.pixelFormat;
	request->planes = s->info.planeCount;
}

/*
 * The memory of an IOSurface as a buffer: its pixels, from the page after the surface's shared
 * state on (MiniIOSurface.h). The surface is held for as long as the buffer is there. A surface
 * that is a buffer of this client's already is that buffer again, as with Linux's handles: so
 * the client must not be giving that buffer back at the same moment (freedreno asks under the
 * lock it gives buffers back under). Asked only to describe (kDarwinDescribe), no buffer is made.
 */
IOReturn
DarwinGPUUserClient::surfaceBuffer(struct darwin_surface * request)
{
	MiniIOSurface * s = MiniIOSurfaceCopy(request->surface);
	struct gpu_buffer * b = NULL;
	IOMemoryDescriptor * memory;
	uint64_t size, began = mach_absolute_time();

	if (s == NULL) {
		return kIOReturnNotFound;
	}
	if (s->client != NULL) {
		return clientSurfaceBuffer(s, request, began);
	}
	size = round_page_64(s->info.allocSize);
	memory = IOSubMemoryDescriptor::withSubRange(s->memory, PAGE_SIZE, size, kIODirectionInOut);
	if (memory == NULL || size == 0 || size > GPU_BUFFER_MAX) {
		OSSafeReleaseNULL(memory);
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	/*
	 * (the GPU's buffer runs past the surface: freedreno lays an image out with its height aligned to four
	 * rows, and SpringBoard's 2622x1206 surfaces -- 1208 rows of 10496 bytes -- were refused for wanting
	 * 14 KB more than they have; the pages past the end repeat the last one, as for a program's memory)
	 */
	/* (a row is no longer than the surface, whatever its maker said: of one without rows nothing ties the two together, and
	 * four rows of 4 GB less a byte were sixteen gigabytes of the GPU's addresses, entered page by page under the lock) */
	uint64_t mapped = round_page_64(size + 4 * MIN((uint64_t)s->info.bytesPerRow, size)) + PAGE_SIZE;

	if (mapped > GPU_BUFFER_MAX) {
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	request->size = mapped;
	describePixels(s, request, s->info.offset);
	if (request->handle == kDarwinDescribe) {
		request->handle = 0;
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnSuccess;
	}

	IOLockLock(gGPULock);
	for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL && fBuffers[i].surface == s) {
			b = &fBuffers[i];
			request->handle = i + 1;
			break;
		}
	}
	if (b != NULL) {
		memory->release();
		MiniIOSurfaceDrop(s);
	} else if ((b = newBuffer(s->memory, PAGE_SIZE, mapped, 0, &request->handle, 0, size)) != NULL) {
		b->memory = memory;
		/* (a frame in the display's memory, the GSI: not cached anywhere -- nothing to push out of the cache for the GPU) */
		b->kernel = s->scanoutPhys != 0 && darwin_gpu_fixed(s->scanoutPhys + PAGE_SIZE, size) != 0 ? NULL : s->kbase + PAGE_SIZE;
		b->flushSize = size;
		b->surface = s;
		gGPUStat.surfaces++;
	}
	gGPUStat.taking += mach_absolute_time() - began;
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

/*
 * A surface made around memory of a program's own (IOSurfaceAddress): its pages are held in place
 * already (MiniIOSurface's prepare()), so they are entered into the GPU's address space as they
 * are. The memory need not start on a page of the GPU's: the buffer starts on the page its first
 * byte is in, and the pixels at that byte's place in it, which goes back to the program as more of
 * the offset. The rows are the program's and the GPU may not take them; that is for the program's
 * side to see in the description (rowBytes). iconservicesagent and SpringBoard hand the window
 * server every icon this way; refused, the home screen's draws had no textures and it stayed black.
 */
IOReturn
DarwinGPUUserClient::clientSurfaceBuffer(MiniIOSurface * s, struct darwin_surface * request, uint64_t began)
{
	struct gpu_buffer * b = NULL;
	uint64_t length = s->info.allocSize, shift = s->clientAddress & 4095, size;

	/* (a page more than the memory: freedreno lays an image out with its height aligned to four
	 * rows, and a 41-row icon was refused for wanting 44; the page past the end repeats the last
	 * one of the memory, so whatever reads there reads the program's own bytes) */
	size = round_page_64(shift + length) + PAGE_SIZE;
	if (length == 0 || size > GPU_BUFFER_MAX) {
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	request->size = size;
	request->offset = (uint32_t) (s->info.offset + shift);
	if (gGPUClientSnapshot && s->kpixels != NULL) {          /* (as the copy below will be) */
		request->size = round_page_64(length + 4 * (uint64_t) s->info.bytesPerRow) + PAGE_SIZE;
		request->offset = (uint32_t) s->info.offset;
	}
	describePixels(s, request, request->offset);
	if (request->handle == kDarwinDescribe) {
		request->handle = 0;
		MiniIOSurfaceDrop(s);
		return kIOReturnSuccess;
	}

	IOLockLock(gGPULock);
	for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL && fBuffers[i].surface == s) {
			b = &fBuffers[i];
			request->handle = i + 1;
			break;
		}
	}
	if (b != NULL) {
		MiniIOSurfaceDrop(s);
	} else if (gGPUClientSnapshot && s->snapshot != NULL) {
		/* the copy made with the surface (MiniIOSurface.h `snapshot`), again if its maker has written it since */
		IOBufferMemoryDescriptor * copy = s->snapshot;

		s->refreshSnapshot();
		uint64_t mapped = copy->getLength();

		request->size = mapped;
		request->offset = (uint32_t) s->info.offset;
		if ((b = newBuffer(copy, 0, mapped, 0, &request->handle)) != NULL) {
			copy->retain();
			b->memory = copy;
			b->kernel = (uint8_t *) copy->getBytesNoCopy();
			b->surface = s;
			b->seed = s->snapshotSeed;
			gGPUStat.surfaces++;
		}
	} else if (gGPUClientSnapshot && s->kpixels != NULL) {
		/*
		 * (boot-arg gpu_client_snapshot, default 1) The pixels as they are now, copied into memory of the GPU's
		 * own, rather than the program's pages themselves: iconservicesagent hands the window server an icon
		 * made around its own memory and then draws the next picture -- a label -- into that same memory, and the
		 * icons on the home screen had the labels of other icons in their lower part. The
		 * window server takes such a surface when it has been drawn; what it is to show is what was there then.
		 */
		IOBufferMemoryDescriptor * copy = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared | (gGPUCached ? 0 : kIOMapWriteCombineCache),
		    (vm_size_t) round_page_64(length + 4 * (uint64_t) s->info.bytesPerRow) + PAGE_SIZE, PAGE_SIZE);

		if (copy != NULL) {
			uint64_t mapped = copy->getLength();

			memcpy(copy->getBytesNoCopy(), s->kpixels, (size_t) length);
			request->size = mapped;
			request->offset = (uint32_t) s->info.offset;
			if ((b = newBuffer(copy, 0, mapped, 0, &request->handle)) != NULL) {
				b->memory = copy;
				b->kernel = (uint8_t *) copy->getBytesNoCopy();
				b->surface = s;
				gGPUStat.surfaces++;
			} else {
				copy->release();
			}
		}
	} else if ((b = newBuffer(s->client, 0, size, s->clientReadOnly ? MSM_BO_GPU_READONLY : 0, &request->handle, shift,
	    length)) != NULL) {
		/* (pages its maker may only read are the GPU's to read only: it reaches them past the maker's mapping, and they
		 * may be a file's, shared with every other program that maps it) */
		s->client->retain();
		b->memory = s->client;
		b->kernel = s->kpixels;
		b->flushSize = length;
		b->surface = s;
		gGPUStat.surfaces++;
	}
	gGPUStat.taking += mach_absolute_time() - began;
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

/*
 * Pages of the client's own as a buffer, as Linux's userptr: wired for as long as the buffer is there,
 * entered into the GPU's address space, and seen by the kernel through a mapping of its own (for the
 * cache: they are ordinary memory, pushed out of this processor's cache at every submission that
 * names them). Vulkan's VK_EXT_external_memory_host over it (Turnip, gpu/compiler/mesa/darwin-drm): Metal's
 * no-copy buffers, CoreAnimation's backing stores.
 */
IOReturn
DarwinGPUUserClient::userBuffer(struct darwin_user_memory * request)
{
	IOMemoryDescriptor * memory = NULL;
	struct gpu_buffer * b;
	uint64_t began = mach_absolute_time();

	if ((request->address & PAGE_MASK) || (request->size & PAGE_MASK) || request->size == 0 ||
	    request->size > GPU_BUFFER_MAX) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("DarwinGPU: pages at %#llx (%llu bytes) of the client's: not whole pages of %u bytes\n",
			    request->address, request->size, (unsigned) PAGE_SIZE);
		}
		return kIOReturnBadArgument;
	}
	/* pages the client may only read (a window server's view of another program's backing store): the GPU reads them only */
	IOReturn prepared = kIOReturnNoMemory;
	for (int pass = 0; pass < 2 && prepared != kIOReturnSuccess; pass++) {
		memory = IOMemoryDescriptor::withAddressRange(request->address, request->size,
		    pass == 0 ? kIODirectionInOut : kIODirectionOut, fTask);
		if (memory == NULL) {
			if (gpuRefusalSaid()) {
				IOLog("DarwinGPU: pages at %#llx (%llu bytes) of the client's: no descriptor\n", request->address,
				    request->size);
			}
			return kIOReturnNoMemory;
		}
		prepared = memory->prepare();
		if (prepared != kIOReturnSuccess) {
			memory->release();
			memory = NULL;
		} else if (pass == 1) {
			request->flags |= MSM_BO_GPU_READONLY;
		}
	}
	if (memory == NULL) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("DarwinGPU: pages at %#llx (%llu bytes) of the client's cannot be wired: %#x\n",
			    request->address, request->size, prepared);
		}
		return kIOReturnVMError;
	}
	IOLockLock(gGPULock);
	b = newBuffer(memory, 0, request->size, request->flags, &request->handle);
	if (b != NULL) {
		b->memory = memory;             /* (its pages unwired as it goes: IOGeneralMemoryDescriptor::free) */
		b->kernel = NULL;
		b->client = true;
		b->seen = true;
		gGPUStat.surfaces++;
	}
	gGPUStat.taking += mach_absolute_time() - began;
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("DarwinGPU: pages at %#llx (%llu bytes) of the client's: no room for them in the GPU\n",
			    request->address, request->size);
		}
		memory->complete();
		memory->release();
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

IOReturn
DarwinGPUUserClient::gemInfo(struct msm_gem_info * request)
{
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnSuccess;

	IOLockLock(gGPULock);
	b = buffer(request->handle);
	if (b == NULL) {
		ret = kIOReturnBadArgument;
	} else if (request->info == MSM_INFO_GET_OFFSET) {
		request->value = (uint64_t) request->handle << 32;      /* nobody maps by it here */
	} else if (request->info == MSM_INFO_GET_IOVA) {
		/*
		 * The address the buffer was given when it was made, and the buffer's until it is
		 * given back. Nothing here ever moves a live buffer, so a caller may ask once and
		 * keep the answer -- which is what freedreno does (fd_bo_init_common).
		 */
		request->value = b->address;
	} else if (request->info == MSM_INFO_SET_IOVA) {
		/*
		 * Where a buffer goes is not the program's to choose here: every client is in the
		 * one SMMU context 0, so an address one program picked would be a place in every
		 * other program's space as well. Linux draws the line in the same place for the
		 * two parameters that describe a space -- VA_START and VA_SIZE are refused unless
		 * the client has page tables of its own (adreno_gpu.c, adreno_get_param) -- and
		 * placing a buffer is the stronger request of the two. Said once, by name, rather
		 * than returned as a bare code nobody can look up.
		 */
		if (!gGPUSaidSetIova) {
			gGPUSaidSetIova = true;
			IOLog("DarwinGPU: a program asked to place buffer %u at %#llx itself: refused. There is one "
			    "page table here for every client, so addresses are the kernel's to give and "
			    "MSM_INFO_GET_IOVA is how to learn them\n", request->handle, request->value);
		}
		ret = kIOReturnUnsupported;
	} else if (request->info == MSM_INFO_GET_FLAGS) {
		request->value = b->flags;
	} else if (request->info != MSM_INFO_SET_NAME) {            /* a name for somebody's debugger: not kept */
		ret = kIOReturnUnsupported;
	}
	IOLockUnlock(gGPULock);
	return ret;
}

/* ---- what a client maps, and its requests ---- */

IOReturn
DarwinGPUUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnBadArgument;

	IOLockLock(gGPULock);
	b = fClosed ? NULL : buffer(type);
	if (b != NULL) {
		b->memory->retain();
		b->seen = true;
		*memory = b->memory;
		*options = 0;
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gGPULock);
	return ret;
}

IOReturn
DarwinGPUUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	union {
		struct msm_param param;
		struct msm_gem_new gemNew;
		struct msm_gem_info gemInfo;
		struct msm_gem_cpu_prep cpuPrep;
		struct msm_gem_submit submit;
		struct msm_wait_fence waitFence;
		struct msm_gem_madvise madvise;
		struct msm_submitqueue queue;
		struct msm_submitqueue_query query;
		struct drm_gem_close close;
		struct darwin_surface surface;
		struct darwin_host host;
		struct darwin_user_memory user;
		struct darwin_show show;
		struct darwin_promise promise;
		struct darwin_worked worked;
		struct darwin_boot_progress progress;
	} r;
	size_t size = args->structureInputSize;
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnSuccess;
	uint64_t zero = 0, patience, waitBegan;

	if (args->structureInput == NULL || size > sizeof(r) || fBuffers == NULL) {
		return kIOReturnBadArgument;
	}
	if (fClosed) {
		/* (its buffers were all given back. Read without the lock, this is only the quick answer: a call that passed it as
		 * the client closed is refused under the lock, where a buffer would go into the table: newBuffer, gemNew) */
		return kIOReturnNotOpen;
	}
	if (!darwin_gpu_ready() && selector != kDarwinShow) {
		return kIOReturnNotReady;                       /* given back: the run is ending */
	}
	bzero(&r, sizeof(r));
	memcpy(&r, args->structureInput, size);

	switch (selector) {
	case kMsmGetParam:
		ret = darwin_gpu_parameter(r.param.param, &r.param.value) ? kIOReturnSuccess : kIOReturnBadArgument;
		break;
	case kMsmSetParam:                              /* the program's name, for Linux's lists of who uses the GPU */
	case kMsmGemCpuFini:
	case kMsmSubmitQueueClose:
		break;
	case kMsmGemNew:
		ret = gemNew(&r.gemNew);
		break;
	case kMsmGemInfo:
		ret = gemInfo(&r.gemInfo);
		break;
	case kMsmGemCpuPrep:                            /* is the GPU done with a buffer: with every submission that named it */
		/*
		 * (with all the GPU had been given, before: anybody's -- a widget's wait for its own buffer waited for the wallpaper's
		 * 40-55 ms frames too. A surface's last submission may be another program's: the later of the two.)
		 */
		waitBegan = mach_absolute_time();
		IOLockLock(gGPULock);
		patience = (r.cpuPrep.op & MSM_PREP_NOSYNC) ? 0 : millisecondsUntil(&r.cpuPrep.timeout);
		{
			b = buffer(r.cpuPrep.handle);

			uint32_t fence = b != NULL ? b->fence : darwin_gpu_last();
			bool done;

			if (b != NULL && b->surface != NULL && (int32_t)(b->surface->drawn - fence) > 0) {
				fence = b->surface->drawn;
			}
			done = gpuWait(fence, patience);
			if (done) {
				dropWritten();
			}
			if (!done) {
				ret = kIOReturnBusy;
				if (patience == 0 && !(r.cpuPrep.op & MSM_PREP_NOSYNC)) {
					waitOver(&r.cpuPrep.timeout, fence);
				}
			}
		}
		IOLockUnlock(gGPULock);
		slowWait("cpu-prep", waitBegan);
		break;
	case kMsmGemSubmit:
		ret = submit(&r.submit);
		break;
	case kMsmWaitFence:
		waitBegan = mach_absolute_time();
		IOLockLock(gGPULock);
		/* a fence that was never issued is never done: refuse it, so that waiting for it cannot make gpuWait() declare the GPU dead for every client */
		if ((int32_t)(r.waitFence.fence - darwin_gpu_last()) > 0) {
			IOLockUnlock(gGPULock);
			ret = kIOReturnBadArgument;
			break;
		}
		patience = millisecondsUntil(&r.waitFence.timeout);
		if (!gpuWait(r.waitFence.fence, patience)) {
			ret = kIOReturnTimeout;
			if (patience == 0) {
				waitOver(&r.waitFence.timeout, r.waitFence.fence);
			}
		} else {
			dropWritten();
		}
		IOLockUnlock(gGPULock);
		slowWait("fence", waitBegan);
		break;
	case kMsmGemMadvise:
		r.madvise.retained = 1;
		break;
	case kMsmSubmitQueueNew:
		r.queue.id = ++fNextQueue;
		break;
	case kMsmSubmitQueueQuery:                      /* how often the GPU has faulted on this client's commands */
		if (r.query.data != 0 && r.query.len >= sizeof(zero)) {
			copyout(&zero, (user_addr_t) r.query.data, sizeof(zero));
		}
		break;
	case kDrmGemClose:
		IOLockLock(gGPULock);
		b = buffer(r.close.handle);
		if (b == NULL) {
			ret = kIOReturnBadArgument;
		} else {
			freeBuffer(b);
			reap();
		}
		IOLockUnlock(gGPULock);
		break;
	case kDarwinGPUWorked:
		/*
		 * Under gGPULock because darwin_gpu_worked() calls gpu_times(), which reads the
		 * scratch page and advances the same counters the submit path advances -- and
		 * submit() holds this lock while it does exactly that. The output goes back
		 * through the common copy at the end of this method, so a caller that passes a
		 * struct of this size in gets it filled on the way out; one that passes fewer
		 * bytes gets as many as it asked for, and the rest of the numbers are lost with
		 * the reset, which is the one way to misuse this request.
		 */
		IOLockLock(gGPULock);
		darwin_gpu_worked(&r.worked.microseconds, &r.worked.submissions, r.worked.by);
		IOLockUnlock(gGPULock);
		break;
	case kDarwinSurface: {
		static uint32_t said;
		uint32_t asked = r.surface.handle;

		ret = surfaceBuffer(&r.surface);
		/* (the first few, and every refusal of the first forty: which surfaces a program could not have) */
		if (said < 40 && (ret != kIOReturnSuccess || said < 12)) {
			said++;
			IOLog("DarwinGPU: surface %u%s for pid %d: %#x (%ux%u '%c%c%c%c', %u a row, offset %u, %llu bytes)\n",
			    r.surface.surface, asked == kDarwinDescribe ? " described" : "", proc_selfpid(), ret, r.surface.width,
			    r.surface.height, (char) (r.surface.pixelFormat >> 24), (char) (r.surface.pixelFormat >> 16),
			    (char) (r.surface.pixelFormat >> 8), (char) r.surface.pixelFormat, r.surface.rowBytes,
			    r.surface.offset, r.surface.size);
		}
		break;
	}
	case kDarwinPromise:
		ret = promise(&r.promise);
		break;
	case kDarwinShow:
		ret = show(&r.show);
		break;
	case kDarwinBootProgress:
		darwin_boot_progress(r.progress.done, r.progress.expected);
		break;
	case kDarwinHost:
		ret = hostBuffer(&r.host);
		break;
	case kDarwinUserMemory:
		ret = userBuffer(&r.user);
		break;
	default:
		if (gpuRefusalSaid()) {
			IOLog("DarwinGPU: request %#x (%zu bytes) is not known here\n", selector, size);
		}
		ret = kIOReturnUnsupported;
		break;
	}
	if (ret == kIOReturnSuccess && args->structureOutput != NULL) {
		if (args->structureOutputSize > size) {
			args->structureOutputSize = (uint32_t) size;
		}
		memcpy(args->structureOutput, &r, args->structureOutputSize);
	}
	return ret;
}

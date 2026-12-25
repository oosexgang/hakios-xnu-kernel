/*
 * The GPU's user client (iokit/Kernel/BoardGPU.cpp, BoardGPUSubmit.cpp), compiled as it is over the stand-in for IOKit
 * (fakeiokit/). The test is the programs, their surfaces, and the GPU behind darwin_gpu_...(): it knows which page stands at
 * which of the GPU's addresses, gives an address again only once it was given back, and is done with a submission when the
 * test says so. A page the GPU can still reach must be neither anybody else's nor let go.
 *
 *   board_gpu_test SCENARIO        one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>
#include <set>

#include "fakeiokit.h"

#define IOLog           said_line
static void said_line(const char * format, ...) __attribute__((format(printf, 1, 2)));
typedef int integer_t, kma_flags_t;
#define KMA_DATA_SHARED KMA_DATA
#define IOMin(a, b)     MIN(a, b)
extern "C" void proc_name(int pid, char * name, int size);
extern "C" void proc_signal(int pid, int signal);
#include "BoardGPU.cpp"
#include "BoardGPUSubmit.cpp"
#undef IOLog

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define MB              (1ull << 20)

static volatile unsigned lines;
static void
said_line(const char * format, ...)
{
	va_list args;

	__sync_add_and_fetch(&lines, 1);
	va_start(args, format);
	vprintf(format, args);
	va_end(args);
}

/* ---- the GPU ---- */

/* (all of it with gGPULock held, as the kernel's is) */
static std::map<uint64_t, uint64_t> entered;            /* the GPU's address -> the page there */
static std::set<uint64_t> read_only;
static std::map<uint64_t, uint64_t> given;              /* addresses given: from, bytes */
static uint32_t last_fence, retired;
static volatile bool refuse_mapped;                     /* the other side does not take the buffer whose pages came in */
static volatile unsigned refuse_after = ~0u;            /* ... nor any after so many */
static bool stuck_tlb;                                  /* the SMMU does not say it has forgotten */
static volatile unsigned mapped_calls, refused_calls;
static std::vector<std::pair<uint64_t, uint32_t> > ran;

uint32_t gpu_log, gpu_va, darwin_gpu_fair_ms, darwin_gpu_kept_seconds = 60;
unsigned int vm_page_free_count, vm_page_wire_count, memorystatus_level = 90;

bool darwin_gpu_ready(void) { return true; }
bool darwin_gpu_parameter(uint32_t, uint64_t * value) { *value = 1; return true; }
uint64_t
darwin_gpu_address(uint64_t size)
{
	uint64_t at = 0x100000000ull;   /* the first run that is free: one given back is given again at once */

	for (std::map<uint64_t, uint64_t>::iterator g = given.begin(); g != given.end() && at + size > g->first; ++g) {
		at = g->first + g->second;
	}
	given[at] = size;
	for (uint64_t o = 0; o < size; o += 4096) {
		CHECK(entered.count(at + o) == 0, "%#llx is given, and a page is still there", (unsigned long long) (at + o));
	}
	return at;
}
void
darwin_gpu_address_free(uint64_t address, uint64_t size)
{
	std::map<uint64_t, uint64_t>::iterator g = given.find(address);

	CHECK(g != given.end() && g->second == size, "%#llx, %llu bytes: not given so", (unsigned long long) address,
	    (unsigned long long) size);
	if (g != given.end()) {
		given.erase(g);
	}
}
void
darwin_gpu_space(uint64_t * used, uint32_t * live, uint64_t * largest, unsigned * holes, unsigned * most, uint64_t * lost,
    uint32_t * refused)
{
	*used = *largest = *lost = 0;
	*live = *refused = 0;
	*holes = *most = 0;
}
bool
darwin_gpu_map(uint64_t address, uint64_t phys, bool ro)
{
	CHECK(entered.count(address) == 0, "%#llx is entered twice", (unsigned long long) address);
	entered[address] = phys;
	if (ro) {
		read_only.insert(address);
	}
	return true;
}
bool
darwin_gpu_mapped(void)
{
	if (++mapped_calls > refuse_after || refuse_mapped) {
		refused_calls++;
		return false;
	}
	return true;
}
bool
darwin_gpu_unmap(uint64_t address, uint64_t size)
{
	if (stuck_tlb) {
		return false;
	}
	entered.erase(entered.lower_bound(address), entered.lower_bound(address + size));
	read_only.erase(read_only.lower_bound(address), read_only.lower_bound(address + size));
	return true;
}
void darwin_gpu_to_memory(void *, uint64_t) { }
uint32_t
darwin_gpu_submit(const uint64_t * addresses, const uint32_t * words, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++) {
		ran.push_back(std::make_pair(addresses[i], words[i]));
	}
	return ++last_fence;
}
bool darwin_gpu_done(uint32_t fence) { return (int32_t) (retired - fence) >= 0; }
uint32_t darwin_gpu_last(void) { return last_fence; }
void darwin_gpu_worked(uint64_t * us, uint32_t * n, uint32_t by[7]) { *us = 0; *n = 0; bzero(by, 7 * sizeof(by[0])); }
void darwin_gpu_ib(uint64_t ib[2], uint32_t * words) { ib[0] = ib[1] = 0; *words = 0; }
void darwin_gpu_report(const char *) { }
bool darwin_gpu_recover(void) { return false; }
void darwin_gpu_stop(void) { }
uint64_t darwin_gpu_fixed(uint64_t, uint64_t) { return 0; }

/* ---- the rest of the kernel ---- */

extern "C" void flush_dcache64(addr64_t, unsigned, int) { }
extern "C" void darwin_cputop_start(void) { }
extern "C" void proc_name(int, char * name, int size) { strlcpy(name, "a program", (size_t) size); }
extern "C" void proc_signal(int, int) { }
struct started { thread_continue_t continuation; void * parameter; };
static void *
starts(void * p)
{
	struct started s = *(struct started *) p;

	delete (struct started *) p;
	s.continuation(s.parameter, THREAD_AWAKENED);
	return NULL;
}
extern "C" kern_return_t
kernel_thread_start_priority(thread_continue_t continuation, void * parameter, integer_t, thread_t *)
{
	pthread_t thread;

	return pthread_create(&thread, NULL, starts, new started { continuation, parameter }) == 0 ? KERN_SUCCESS : KERN_FAILURE;
}

extern "C" void darwin_tl(const char *, ...) { }
void darwin_boot_progress(uint32_t, uint32_t) { }
void darwin_display_poll_settle(void) { }
uint32_t darwin_display_settle_us(const void *) { return 0; }
static unsigned shown;                                  /* pictures put on the panel, and the last one's size */
static uint32_t shown_width, shown_height;
void MiniIOMobileFramebufferPanel(uint32_t * width, uint32_t * height) { *width = 64; *height = 32; }
void
MiniIOMobileFramebufferShow(const uint8_t *, uint32_t width, uint32_t height, uint32_t)
{
	shown++;
	shown_width = width;
	shown_height = height;
}

/* ---- surfaces ---- */

static MiniIOSurface * the_surface;
static bool surface_gone;

void MiniIOSurface::free(void) { OSObject::free(); }
bool MiniIOSurface::refreshSnapshot(void) { return false; }
MiniIOSurface *
MiniIOSurfaceCopy(uint32_t sid)
{
	if (the_surface == NULL || surface_gone || sid != the_surface->sid) {
		return NULL;
	}
	the_surface->holders++;
	return the_surface;
}
void
MiniIOSurfaceDrop(MiniIOSurface * s)
{
	if (--s->holders == 0) {        /* (as MiniIOSurface::free does: its maker's pages are let go) */
		surface_gone = true;
		if (s->client != NULL) {
			s->client->complete();
			s->client->release();
		}
		if (s->memory != NULL) {
			s->memory->release();
		}
	}
}
void MiniIOSurfaceMemoryBack(IOMemoryDescriptor * memory, bool) { memory->release(); }
void MiniIOSurfaceSeedForGPU(MiniIOSurface * s) { s->shared()->seed++; s->gpuSeeds++; }
void MiniIOSurfaceReport(uint64_t * n, uint64_t * bytes, uint64_t * kept) { *n = *bytes = *kept = 0; }
void MiniIOSurfaceLockReport(uint64_t * syncs, uint64_t * waits, uint64_t * us) { *syncs = *waits = *us = 0; }
void MiniIOSurfaceHeld(task_t, uint32_t count[2], uint64_t bytes[2]) { count[0] = count[1] = 0; bytes[0] = bytes[1] = 0; }

/* ---- the programs ---- */

static IOService * service;

static DarwinGPUUserClient *
opened(task_t task)
{
	DarwinGPUUserClient * client = new DarwinGPUUserClient();

	if (service == NULL) {
		service = new IOService();
		service->init(NULL);
		if (gGPULock == NULL) {
			gGPULock = IOLockAlloc();
		}
	}
	if (!client->initWithTask(task, NULL, 0, NULL) || !client->attach(service) || !client->start(service)) {
		fake_panic("the client does not start");
	}
	return client;
}

static void
closed(DarwinGPUUserClient * client)
{
	client->clientClose();
	client->detach(service);
	client->release();
}

template <typename T> static IOReturn
call(IOUserClient * client, uint32_t selector, T * r)
{
	IOExternalMethodArguments a = {};

	a.structureInput = a.structureOutput = r;
	a.structureInputSize = a.structureOutputSize = sizeof(*r);
	return client->externalMethod(selector, &a, NULL, NULL, NULL);
}

/* a buffer of SIZE bytes: its handle, 0 if there is none */
static uint32_t
buffer_of(IOUserClient * client, uint64_t size, uint32_t flags = 0)
{
	struct msm_gem_new r = { size, flags, 0 };

	return call(client, kMsmGemNew, &r) == kIOReturnSuccess ? r.handle : 0;
}

static uint64_t
address_of(IOUserClient * client, uint32_t handle)
{
	struct msm_gem_info r = {};

	r.handle = handle;
	r.info = MSM_INFO_GET_IOVA;
	return call(client, kMsmGemInfo, &r) == kIOReturnSuccess ? r.value : 0;
}

static IOReturn
close_buffer(IOUserClient * client, uint32_t handle)
{
	struct drm_gem_close r = { handle, 0 };

	return call(client, kDrmGemClose, &r);
}

/* how many of the GPU's pages from ADDRESS on have something in them */
static uint64_t
pages_at(uint64_t address, uint64_t size)
{
	IOLockLock(gGPULock);
	uint64_t n = (uint64_t) std::distance(entered.lower_bound(address), entered.lower_bound(address + size));
	IOLockUnlock(gGPULock);
	return n;
}

static bool
comes(volatile unsigned * what, unsigned to)
{
	for (unsigned ms = 0; ms < 10000 && *what < to; ms++) {
		usleep(1000);
	}
	return *what >= to;
}

static IOReturn
submit(IOUserClient * client, uint32_t handle, uint32_t offset, uint32_t size, uint32_t * fence)
{
	struct msm_gem_submit_bo * bo = (struct msm_gem_submit_bo *) fake_program_memory(fake_current_task, sizeof(*bo), true);
	struct msm_gem_submit_cmd * cmd = (struct msm_gem_submit_cmd *) fake_program_memory(fake_current_task, sizeof(*cmd), true);
	struct msm_gem_submit r = {};
	IOReturn ret;

	bo->handle = handle;
	bo->flags = MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE;
	cmd->type = MSM_SUBMIT_CMD_BUF;
	cmd->submit_offset = offset;
	cmd->size = size;
	r.nr_bos = r.nr_cmds = 1;
	r.bos = (uintptr_t) bo;
	r.cmds = (uintptr_t) cmd;
	ret = call(client, kMsmGemSubmit, &r);
	*fence = r.fence;
	return ret;
}

/* ---- scenarios ---- */

/* buffers made, given back while the GPU is at them, and all the rest as the program ends */
static void
buffers(void)
{
	task_t task = fake_current_task = fake_program();
	DarwinGPUUserClient * client = opened(task);
	uint32_t a = buffer_of(client, 5000), b = buffer_of(client, 2 * MB), fence = 0;
	const uint64_t at = address_of(client, a), there = address_of(client, b);

	CHECK(a != 0 && b != 0 && a != b && at != 0 && there != 0, "handles %u and %u", a, b);
	CHECK(pages_at(at, PAGE_SIZE) == PAGE_SIZE / 4096 && pages_at(there, 2 * MB) == 2 * MB / 4096, "every page is entered");
	CHECK(buffer_of(client, 0) == 0 && buffer_of(client, ~0ull) == 0 && buffer_of(client, GPU_BUFFER_MAX + 1) == 0, "no such size");

	CHECK(submit(client, a, 16, 64, &fence) == kIOReturnSuccess && fence == 1 && ran.size() == 1 && ran[0].first == at + 16 &&
	    ran[0].second == 16, "one submission, fence %u", fence);
	CHECK(submit(client, a, PAGE_SIZE - 32, 64, &fence) != kIOReturnSuccess, "commands past the buffer's end");
	CHECK(submit(client, a, 0xfffffffcu, 64, &fence) != kIOReturnSuccess, "commands far past the buffer's end");
	CHECK(submit(client, a, 2, 64, &fence) != kIOReturnSuccess && submit(client, 77, 0, 64, &fence) != kIOReturnSuccess,
	    "commands between words, or in no buffer");
	CHECK(ran.size() == 1, "none of those reached the GPU");

	CHECK(close_buffer(client, a) == kIOReturnSuccess && close_buffer(client, a) != kIOReturnSuccess, "given back once");
	CHECK(pages_at(at, PAGE_SIZE) == PAGE_SIZE / 4096, "the GPU is still at it: its pages stay");
	retired = 1;
	closed(client);
	CHECK(entered.empty() && given.empty(), "%zu pages and %zu ranges are left", entered.size(), given.size());
}

/* a spare buffer the other side did not take is nobody's buffer (gsi: darwin-gpud refuses) */
static void
spare_refused(void)
{
	task_t task = fake_current_task = fake_program();

	gGPULock = IOLockAlloc();
	spareStart();
	DarwinGPUUserClient * client = opened(task);

	refuse_after = 1;               /* the program's own is taken, the spares it sets off are not */
	CHECK(buffer_of(client, 4 * MB) != 0, "the program's own");
	CHECK(comes(&refused_calls, 1), "a spare is tried");
	usleep(300000);                 /* (and is given up, or, wrongly, whole by now) */
	refuse_after = ~0u;
	const unsigned before = mapped_calls;
	uint32_t b = buffer_of(client, 4 * MB);

	CHECK(b != 0 && mapped_calls > before, "the next is made and entered itself: no spare was taken in");
	CHECK(pages_at(address_of(client, b), 4 * MB) == 4 * MB / 4096, "every page of it is entered");
}

/* spares taken: the program's next buffer is one, whole, and given back whole */
static void
spare(void)
{
	task_t task = fake_current_task = fake_program();

	gGPULock = IOLockAlloc();
	spareStart();
	DarwinGPUUserClient * client = opened(task);
	uint32_t a = buffer_of(client, 4 * MB);

	CHECK(a != 0 && comes(&gSpareMade, 1), "a spare is made");
	uint32_t b = buffer_of(client, 4 * MB);
	const uint64_t at = address_of(client, b);

	CHECK(b != 0 && gSpareGiven == 1, "and given: %u", gSpareGiven);
	CHECK(pages_at(at, 4 * MB) == 4 * MB / 4096, "every page of it is entered");
	CHECK(close_buffer(client, a) == kIOReturnSuccess && close_buffer(client, b) == kIOReturnSuccess, "given back");
	closed(client);
	CHECK(pages_at(at, 4 * MB) == 0, "nothing of it is left");
}

/* the SMMU does not say it has forgotten the pages of a buffer that was refused: the pages and their addresses stay the GPU's */
static void
refused_and_stuck(void)
{
	task_t task = fake_current_task = fake_program();
	DarwinGPUUserClient * client = opened(task);
	const uint64_t memory = fake_memory_left;

	refuse_mapped = stuck_tlb = true;
	CHECK(buffer_of(client, MB) == 0, "refused");
	refuse_mapped = stuck_tlb = false;
	CHECK(fake_memory_left == memory - MB, "its memory is not given back: %llu bytes are gone",
	    (unsigned long long) (memory - fake_memory_left));
	uint32_t a = buffer_of(client, MB);             /* (darwin_gpu_address() and _map() look: nothing of the other's is there) */
	CHECK(a != 0, "the next one has addresses of its own");

	/* ... the same for a surface around its maker's pages, which are wired by the surface alone */
	uint8_t * pages = fake_program_memory(task, PAGE_SIZE, true);
	MiniIOSurface * s = the_surface = new MiniIOSurface();

	gGPUClientSnapshot = 0;
	s->init();
	s->kbase = (uint8_t *) calloc(1, PAGE_SIZE);
	s->holders = 1;
	s->sid = 7;
	s->info.width = s->info.height = 32;
	s->info.bytesPerRow = 128;
	s->info.allocSize = 4096;
	s->client = IOMemoryDescriptor::withAddressRange((uintptr_t) pages, PAGE_SIZE, kIODirectionInOut, task);
	s->clientAddress = (uintptr_t) pages;
	s->kpixels = pages;
	CHECK(s->client->prepare() == kIOReturnSuccess, "wired");
	IOMemoryDescriptor * wired = s->client;
	wired->retain();
	struct darwin_surface r = {};
	r.surface = 7;
	refuse_mapped = stuck_tlb = true;
	CHECK(call(client, kDarwinSurface, &r) != kIOReturnSuccess, "refused");
	refuse_mapped = stuck_tlb = false;
	MiniIOSurfaceDrop(s);
	CHECK(surface_gone && wired->prepared > 0, "the surface is gone, and its pages are still wired: %d", wired->prepared);
}

/* pages of the program's own: those it may only read are the GPU's to read only; not whole pages, or not its own, are not taken */
static void
user_memory(void)
{
	task_t task = fake_current_task = fake_program(), other = fake_program();
	DarwinGPUUserClient * client = opened(task);
	uint8_t * mine = fake_program_memory(task, 2 * PAGE_SIZE, true), * constant = fake_program_memory(task, PAGE_SIZE, false);
	uint8_t * theirs = fake_program_memory(other, PAGE_SIZE, true);
	struct darwin_user_memory r = { (uintptr_t) mine, 2 * PAGE_SIZE, 0, 0 };

	CHECK(call(client, kDarwinUserMemory, &r) == kIOReturnSuccess && r.handle != 0, "its own");
	uint64_t at = address_of(client, r.handle);
	CHECK(entered[at] == (uintptr_t) mine && entered[at + PAGE_SIZE] == (uintptr_t) mine + PAGE_SIZE && read_only.empty(), "as they are");
	r = { (uintptr_t) constant, PAGE_SIZE, 0, 0 };
	CHECK(call(client, kDarwinUserMemory, &r) == kIOReturnSuccess && read_only.size() == PAGE_SIZE / 4096, "read only: %zu pages",
	    read_only.size());
	r = { (uintptr_t) theirs, PAGE_SIZE, 0, 0 };
	CHECK(call(client, kDarwinUserMemory, &r) != kIOReturnSuccess, "another program's");
	r = { (uintptr_t) mine + 4096, PAGE_SIZE, 0, 0 };
	CHECK(call(client, kDarwinUserMemory, &r) == kIOReturnBadArgument, "not from a page's start");
	struct darwin_host h = { (uintptr_t) mine, 5000, 0, 0 };
	CHECK(call(client, kDarwinHost, &h) == kIOReturnSuccess && pages_at(address_of(client, h.handle), 8192) == 2, "5000 bytes: two pages");
	h = { (uintptr_t) mine, ~0ull - 100, 0, 0 };
	CHECK(call(client, kDarwinHost, &h) == kIOReturnBadArgument, "bytes that round to none");
	closed(client);
	CHECK(entered.empty() && given.empty(), "%zu pages and %zu ranges are left", entered.size(), given.size());
}

/* a program that asks for what there is not, again and again, does not fill the log */
static void
quiet(void)
{
	task_t task = fake_current_task = fake_program();
	DarwinGPUUserClient * client = opened(task);
	const uint64_t memory = fake_memory_left;

	fake_memory_left = 0;
	for (unsigned i = 0; i < 1000; i++) {
		CHECK(buffer_of(client, MB) == 0, "there is no memory");
	}
	fake_memory_left = memory;
	CHECK(lines < 100, "no memory: %u lines", lines);
	lines = 0;
	refuse_mapped = true;
	for (unsigned i = 0; i < 1000; i++) {
		CHECK(buffer_of(client, PAGE_SIZE) == 0, "not entered");
	}
	refuse_mapped = false;
	CHECK(lines < 100, "not entered: %u lines", lines);
	CHECK(entered.empty() && given.empty(), "%zu pages and %zu ranges are left", entered.size(), given.size());
}

/* pixels on the panel: root's alone, and no more of them than the panel has */
static void
panel(void)
{
	task_t task = fake_current_task = fake_program();
	DarwinGPUUserClient * client = opened(task);
	struct darwin_show r = { (uintptr_t) fake_program_memory(task, 100 * 100 * 4, true), 100, 100, 400, 0 };

	CHECK(call(client, kDarwinShow, &r) == kIOReturnSuccess && shown == 1 && shown_width == 64 && shown_height == 32,
	    "%u x %u shown", shown_width, shown_height);
	fake_uid = 501;
	CHECK(call(client, kDarwinShow, &r) == kIOReturnNotPrivileged && shown == 1, "not root");
	fake_uid = 0;
	r.rowBytes = 399;
	CHECK(call(client, kDarwinShow, &r) == kIOReturnBadArgument && shown == 1, "rows shorter than the picture");
}

/* the display's wait for a frame whose submission is still being recorded, and who may have it wait */
static volatile int waited;             /* 0 not yet, 1 given, -1 given up */
static void *
waits_for(void * surface)
{
	waited = MiniIOSurfaceGiven((MiniIOSurface *) surface, 300) ? 1 : -1;
	return NULL;
}

static void
promised(void)
{
	task_t task = fake_current_task = fake_program();
	DarwinGPUUserClient * client = opened(task), * other = opened(task);
	MiniIOSurface * s = the_surface = new MiniIOSurface();
	struct darwin_promise r = { 7, 1 };
	pthread_t display;

	s->init();
	s->holders = 1;
	s->sid = 7;
	CHECK(call(client, kDarwinPromise, &r) == kIOReturnSuccess && r.made == 0, "not for one the display never had");
	CHECK(s->promised == 0 && s->holders == 1, "%u promised, %d hold it", s->promised, (int) s->holders);
	s->everShown = true;
	r.made = 1;
	CHECK(call(client, kDarwinPromise, &r) == kIOReturnSuccess && r.made == 1, "taken");
	pthread_create(&display, NULL, waits_for, s);
	usleep(20000);
	CHECK(waited == 0, "the display waits");
	r.made = 0;
	CHECK(call(other, kDarwinPromise, &r) != kIOReturnSuccess && s->promised == 1, "another client does not keep it");
	CHECK(call(client, kDarwinPromise, &r) == kIOReturnSuccess, "kept");
	pthread_join(display, NULL);
	CHECK(waited == 1 && s->holders == 1, "and waits no longer");
	for (unsigned i = 0; i < GPU_PROMISES + 2; i++) {
		r.made = 1;
		CHECK(call(client, kDarwinPromise, &r) == kIOReturnSuccess && r.made == (i < GPU_PROMISES), "%u", i);
	}
	waits_for(s);
	CHECK(waited == -1, "one that is not kept is given up");
	r.surface = 8;
	r.made = 1;
	CHECK(call(client, kDarwinPromise, &r) != kIOReturnSuccess, "no such surface");
	closed(client);
	CHECK(s->promised == 0 && s->holders == 1, "gone with their client: %u, %d", s->promised, (int) s->holders);
	closed(other);
	MiniIOSurfaceDrop(s);
}

int
main(int argc, char ** argv)
{
	static const struct { const char * name; void (* run)(void); } scenarios[] = {
		{ "buffers", buffers }, { "spare", spare }, { "spare_refused", spare_refused }, { "refused_and_stuck", refused_and_stuck },
		{ "user_memory", user_memory }, { "quiet", quiet }, { "panel", panel }, { "promised", promised },
	};

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
			_exit(failures ? 1 : 0);        /* (the thread that makes spares never ends) */
		}
	}
	return argc < 2 ? 0 : 2;
}

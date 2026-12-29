/*
 * The GPU's user clients of the GSI: DarwinMali (iokit/Kernel/GsiMali.cpp) with the kernel's side of the phone's Mali under it
 * (bsd/dev/gsi/gsi_mali.c), and the clients of reims-vgpu's Metal (iokit/Kernel/GsiGpu.cpp), compiled as they are over the
 * stand-in for IOKit (fakeiokit/). The test is the programs, the surfaces, and darwin-gpud behind its channels: it holds a job to
 * the memory it was given until the job is done, and has no more channels than the kernel gets.
 *
 *   gsi_gpu_test SCENARIO          one scenario a process: the drivers keep their state in statics
 */
#include <sys/mman.h>
#include <unistd.h>
#include <set>

#include "fakeiokit.h"

#define TASK_NULL       ((task_t) NULL)
#define IOLog           printf
#define private         public          /* (a client closed between two steps of a call) */
typedef struct fake_task * pmap_t;
static pmap_t get_task_pmap(task_t task);
#include "GsiMali.cpp"
#include "GsiGpu.cpp"
#undef private
#undef IOLog

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* a task's address space: the task has to be there still, whoever it is that asks */
static pmap_t
get_task_pmap(task_t task)
{
	if (task->holds <= 0) {
		fake_panic("the address space of a task that is gone");
	}
	return task;
}

/* ---- the surfaces ---- */

#define SURFACES 1200
static pthread_mutex_t surfaces_lock = PTHREAD_MUTEX_INITIALIZER;
static MiniIOSurface * surfaces[SURFACES];
static unsigned surfaces_there;

void MiniIOSurface::free(void) { OSObject::free(); }

static MiniIOSurface *
listed(MiniIOSurface * s)
{
	s->init();
	s->kbase = (uint8_t *) calloc(1, PAGE_SIZE);
	s->holders = 1;
	for (uint32_t sid = 1; sid < SURFACES; sid++) {
		if (surfaces[sid] == NULL) {
			surfaces[sid] = s;
			s->sid = sid;
			surfaces_there++;
			return s;
		}
	}
	fake_panic("too many surfaces");
}

/* a surface of the kernel's memory: a page of state, then the pixels */
static MiniIOSurface *
surface(uint32_t width, uint32_t height)
{
	MiniIOSurface * s = new MiniIOSurface();

	s->info.width = width;
	s->info.height = height;
	s->info.bytesPerRow = width * 4;
	s->info.bytesPerElement = 4;
	s->info.pixelFormat = 'BGRA';
	s->info.allocSize = width * 4 * height;
	s->memory = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, PAGE_SIZE + round_page(s->info.allocSize));
	s->kpixels = s->memory->bytes + PAGE_SIZE;
	return listed(s);
}

/* ... around SIZE bytes of its maker's own at ADDRESS */
static MiniIOSurface *
surface_around(task_t maker, uint8_t * address, uint32_t size, bool read_only)
{
	MiniIOSurface * s = new MiniIOSurface();

	s->info.width = size / 4;
	s->info.height = 1;
	s->info.bytesPerRow = s->info.allocSize = size;
	s->info.bytesPerElement = 4;
	s->client = IOMemoryDescriptor::withAddressRange((uintptr_t) address, size, read_only ? kIODirectionOut : kIODirectionInOut, maker);
	s->clientAddress = (uintptr_t) address;
	s->clientReadOnly = read_only;
	if (s->client->prepare() != kIOReturnSuccess) {
		fake_panic("the maker's memory is not there");
	}
	s->kpixels = address;
	return listed(s);
}

MiniIOSurface *
MiniIOSurfaceCopy(uint32_t sid)
{
	pthread_mutex_lock(&surfaces_lock);
	MiniIOSurface * s = sid < SURFACES ? surfaces[sid] : NULL;

	if (s != NULL) {
		s->holders++;
	}
	pthread_mutex_unlock(&surfaces_lock);
	return s;
}

void
MiniIOSurfaceDrop(MiniIOSurface * s)
{
	pthread_mutex_lock(&surfaces_lock);
	if (s->holders == 0 || surfaces[s->sid] != s) {
		fake_panic("a surface let go once too often");
	}
	if (--s->holders == 0) {
		surfaces[s->sid] = NULL;
		surfaces_there--;
		if (s->client != NULL) {
			s->client->complete();
			s->client->release();
		}
		OSSafeReleaseNULL(s->memory);
		::free(s->kbase);
		s->release();
	}
	pthread_mutex_unlock(&surfaces_lock);
}

static volatile unsigned seeds_moved;
void
MiniIOSurfaceSeedForGPU(MiniIOSurface * s)
{
	s->shared()->seed++;
	s->gpuSeeds++;
	__sync_add_and_fetch(&seeds_moved, 1);
}

/* ---- darwin-gpud ---- */

#define REGION          (64ull << 20)
#define REGION_GPU      0x4000000000ull
#define NO_MEMORY       (-12)                   /* (Linux's) */
#define TIMED_OUT       (-110)
#define GONE            (-32)

struct gsi_gpu_channel {
	bool taken;
	alignas(16) uint8_t bytes[sizeof(struct gsi_gpu_msg) + GSI_GPU_STRUCT_MAX];
};
struct entered {                                /* what is in the GPU's address space, by its address */
	uint32_t        kind;                   /* GSI_GPU_KBASE_MEM_*; 0: pages of the machine's */
	uint64_t        size;
	bool            read_only, going;
	uint32_t        after;
	std::vector<struct gsi_gpu_kbase_run> runs;
	std::string     code;
};
static pthread_mutex_t gpud_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gpud_moved = PTHREAD_COND_INITIALIZER;
static struct gsi_gpu_channel channels[GSI_GPU_CHANNELS];
static unsigned channels_taken;
static uint8_t * region;
static struct gsi_gpu_kbase_page * page;
static std::map<uint64_t, struct entered> space;
static uint64_t next_gpu = 0x100000000ull;
static std::map<uint64_t, struct entered> building_there;
static std::vector<struct gsi_gpu_kbase_chain> ran;
static bool gpu_stands;                         /* what is submitted stays with the GPU until finish() */
static bool gpud_gone, no_more_memory;
static unsigned calls_of[16];
static uint32_t kind = GSI_GPU_KIND_KBASE;
static std::vector<std::pair<uint64_t, unsigned> > pushed_out;  /* flush_dcache64()'s */

/* (with the lock) the GPU done with everything up to NUMBER: what was to go with it goes */
static void
retire(uint32_t number)
{
	page->retired = number;
	for (std::map<uint64_t, struct entered>::iterator at = space.begin(); at != space.end();) {
		if (at->second.going && (int32_t) (number - at->second.after) >= 0) {
			space.erase(at++);
		} else {
			++at;
		}
	}
	pthread_cond_broadcast(&gpud_moved);
}

static void
finish(uint32_t number)
{
	pthread_mutex_lock(&gpud_lock);
	retire(number);
	pthread_mutex_unlock(&gpud_lock);
}

static struct timespec
in_ms(uint64_t ms)
{
	struct timespec t;

	clock_gettime(CLOCK_REALTIME, &t);
	t.tv_nsec += (long) (ms % 1000) * 1000000;
	t.tv_sec += (time_t) (ms / 1000) + t.tv_nsec / 1000000000;
	t.tv_nsec %= 1000000000;
	return t;
}

/* (with the lock) one of kbase's calls */
static int
kbase(struct gsi_gpu_msg * m)
{
	const uint8_t * data = (const uint8_t *) (m + 1);

	calls_of[m->selector & 15]++;
	switch (m->selector) {
	case GSI_GPU_KBASE_ALLOC: {
		struct entered e = {};

		if (no_more_memory) {
			return NO_MEMORY;
		}
		e.kind = (uint32_t) m->a[1];
		e.size = m->a[0];
		e.code.resize(e.kind == GSI_GPU_KBASE_MEM_CODE ? e.size : 0);
		m->a[0] = next_gpu;
		m->nscalars = 1;
		space[next_gpu] = e;
		next_gpu += (e.size + 0xffff) & ~0xffffull;
		return 0;
	}
	case GSI_GPU_KBASE_WRITE: {
		std::map<uint64_t, struct entered>::iterator at = space.find(m->a[0]);

		if (at == space.end() || at->second.kind != GSI_GPU_KBASE_MEM_CODE || m->a[1] > at->second.size || m->bytes > at->second.size - m->a[1]) {
			return -22;
		}
		at->second.code.replace(m->a[1], m->bytes, (const char *) data, m->bytes);
		return 0;
	}
	case GSI_GPU_KBASE_FREE: {
		std::map<uint64_t, struct entered>::iterator at = space.find(m->a[0]);

		if (at == space.end() || at->second.going) {
			fake_panic("%#llx let go, which is not in the GPU's address space", (unsigned long long) m->a[0]);
		}
		if (m->a[1] == 0 || (int32_t) (page->retired - (uint32_t) m->a[1]) >= 0) {
			space.erase(at);
		} else {
			at->second.going = true;
			at->second.after = (uint32_t) m->a[1];
		}
		return 0;
	}
	case GSI_GPU_KBASE_MAP: {
		struct entered & e = building_there[m->a[3]];
		const struct gsi_gpu_kbase_run * run = (const struct gsi_gpu_kbase_run *) (const void *) data;
		uint64_t have = 0;

		for (size_t i = 0; i < e.runs.size(); i++) {
			have += e.runs[i].bytes;
		}
		if (have != m->a[1]) {
			return -22;
		}
		for (uint32_t i = 0; i < m->bytes / sizeof(*run); i++) {
			e.runs.push_back(run[i]);
			have += run[i].bytes;
		}
		if (!(m->a[2] & GSI_GPU_KBASE_LAST)) {
			return 0;
		}
		e.size = m->a[0];
		e.read_only = (m->a[2] & GSI_GPU_KBASE_READ_ONLY) != 0;
		if (have != e.size || no_more_memory) {
			building_there.erase(m->a[3]);
			return have != m->a[0] ? -22 : NO_MEMORY;
		}
		space[next_gpu] = e;
		building_there.erase(m->a[3]);
		m->a[0] = next_gpu;
		m->nscalars = 1;
		next_gpu += (space[next_gpu].size + 0xffff) & ~0xffffull;
		return 0;
	}
	case GSI_GPU_KBASE_SUBMIT: {
		const struct gsi_gpu_kbase_chain * c = (const struct gsi_gpu_kbase_chain *) (const void *) data;

		if ((uint32_t) m->a[0] != page->submitted + 1 || m->bytes != m->a[1] * sizeof(*c)) {
			fake_panic("submission %llu after %u", (unsigned long long) m->a[0], page->submitted);
		}
		page->submitted = (uint32_t) m->a[0];
		ran.insert(ran.end(), c, c + m->a[1]);
		if (!gpu_stands) {
			retire(page->submitted);
		}
		return 0;
	}
	case GSI_GPU_KBASE_WAIT: {
		const struct timespec until = in_ms(MIN(m->a[1], 60000ull));

		while ((int32_t) (page->retired - (uint32_t) m->a[0]) < 0) {
			if (pthread_cond_timedwait(&gpud_moved, &gpud_lock, &until) != 0) {
				return (int32_t) (page->retired - (uint32_t) m->a[0]) < 0 ? TIMED_OUT : 0;
			}
		}
		return 0;
	}
	default:
		return -22;
	}
}

/* what the clients of reims-vgpu's Metal have open there, and what a call of theirs has gpud ask of the kernel */
static std::set<uint64_t> open_there;
static int32_t (*asks)(gsi_gpu_upcall_t up, void * client, struct gsi_gpu_msg * m);

extern "C" {
uint64_t gsi_gpu_region_size(void) { return REGION; }
uint32_t gsi_gpu_kind(void) { return kind; }

struct gsi_gpu_channel *
gsi_gpu_take(void)
{
	pthread_mutex_lock(&gpud_lock);
	for (;;) {
		if (gpud_gone) {
			pthread_mutex_unlock(&gpud_lock);
			return NULL;
		}
		for (unsigned i = 0; i < GSI_GPU_CHANNELS; i++) {
			if (!channels[i].taken) {
				channels[i].taken = true;
				channels_taken++;
				pthread_mutex_unlock(&gpud_lock);
				return &channels[i];
			}
		}
		pthread_cond_wait(&gpud_moved, &gpud_lock);
	}
}

void
gsi_gpu_give(struct gsi_gpu_channel * ch)
{
	pthread_mutex_lock(&gpud_lock);
	if (!ch->taken) {
		fake_panic("a channel given back twice");
	}
	ch->taken = false;
	channels_taken--;
	pthread_cond_broadcast(&gpud_moved);
	pthread_mutex_unlock(&gpud_lock);
}

struct gsi_gpu_msg * gsi_gpu_message(struct gsi_gpu_channel * ch) { return (struct gsi_gpu_msg *) (void *) ch->bytes; }

int32_t
gsi_gpu_exchange(struct gsi_gpu_channel * ch, gsi_gpu_upcall_t up, void * client)
{
	struct gsi_gpu_msg * m = gsi_gpu_message(ch);

	if (up != NULL) {
		m->ret = kIOReturnSuccess;
		m->bytes = m->op == GSI_GPU_CALL ? m->bytes : 0;
		if (m->op == GSI_GPU_OPEN) {
			open_there.insert(m->client);
		} else if (m->op == GSI_GPU_CLOSE) {
			CHECK(open_there.erase(m->client) == 1, "client %llu closed, which is not open", (unsigned long long) m->client);
		} else if (asks != NULL) {
			m->ret = asks(up, client, m);
		}
		return kIOReturnSuccess;
	}
	pthread_mutex_lock(&gpud_lock);
	const bool gone = gpud_gone;
	m->ret = gone ? GONE : kbase(m);
	pthread_mutex_unlock(&gpud_lock);
	return gone ? kIOReturnNotReady : kIOReturnSuccess;
}

int32_t gsi_user_tgid(pmap_t) { return 100; }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size) { return (vm_offset_t) (uintptr_t) fake_at_physical(phys, size); }
uint64_t kvtophys(vm_offset_t va) { return va; }
void flush_dcache64(addr64_t phys, unsigned bytes, int) { pushed_out.push_back(std::make_pair(phys, bytes)); }
static unsigned dropped_from_caches;
void darwin_gpu_to_memory(void *, uint64_t) { dropped_from_caches++; }
}

/* the phone's Mali there, and the service on it */
static void
mali(void)
{
	region = (uint8_t *) mmap(NULL, REGION, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	fake_physical(GSI_GPU_REGION_PHYS, region, REGION);
	page = (struct gsi_gpu_kbase_page *) (void *) region;
	page->magic = GSI_GPU_KBASE_MAGIC;
	page->version = GSI_GPU_KBASE_VERSION;
	page->state = GSI_GPU_KBASE_READY;
	page->region_gpu = REGION_GPU;
	page->region_bytes = REGION;
	page->window = GSI_GPU_KBASE_PAGE;
	page->param[0] = 0x6221;
	strlcpy(page->name, "Mali-G72 MP3", sizeof(page->name));
	if (!darwin_gsi_mali_start()) {
		fake_panic("the Mali is not taken");
	}
	GsiMaliStart();
}

/* ---- the programs ---- */

static DarwinMaliUserClient *
opened(task_t task)
{
	IOService * service = IOService::getPlatform()->clients[0];
	DarwinMaliUserClient * client = OSTypeAlloc(DarwinMaliUserClient);

	if (!client->initWithTask(task, NULL, 0, NULL) || !client->attach(service) || !client->start(service)) {
		fake_panic("the client does not start");
	}
	return client;
}

static void
closed(IOUserClient * client)
{
	IOService * from = client->getProvider();

	client->clientClose();
	client->detach(from);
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

static uint32_t
made(DarwinMaliUserClient * client, uint32_t size, uint32_t flags, uint64_t * gpu = NULL)
{
	struct drm_panfrost_create_bo r = { size, flags, 0, 0, 0 };

	if (call(client, kPanfrostCreateBO, &r) != kIOReturnSuccess) {
		return 0;
	}
	if (gpu != NULL) {
		*gpu = r.offset;
	}
	return r.handle;
}

static IOReturn
given_back(DarwinMaliUserClient * client, uint32_t handle)
{
	struct drm_gem_close r = { handle, 0 };

	return call(client, kDrmGemClose, &r);
}

static uint8_t *
mapped(DarwinMaliUserClient * client, uint32_t handle)
{
	struct drm_panfrost_mmap_bo r = { handle, 0, 0 };

	return call(client, kPanfrostMmapBO, &r) == kIOReturnSuccess ? (uint8_t *) (uintptr_t) r.offset : NULL;
}

/* a chain at JC given with HANDLES; its number, 0: refused */
static uint32_t
submitted(DarwinMaliUserClient * client, uint64_t jc, std::vector<uint32_t> handles, uint32_t requirements = 0)
{
	struct drm_panfrost_submit r = {};

	r.jc = jc;
	r.bo_handles = (uintptr_t) handles.data();
	r.bo_handle_count = (uint32_t) handles.size();
	r.requirements = requirements;
	return call(client, kPanfrostSubmit, &r) == kIOReturnSuccess ? (uint32_t) r.jc : 0;
}

static IOReturn
waited(DarwinMaliUserClient * client, uint64_t seq, int64_t ms)
{
	struct mali_wait r = { seq, ms * 1000000 };

	return call(client, kDarwinMaliWait, &r);
}

static uint64_t
parameter(DarwinMaliUserClient * client, uint32_t which)
{
	struct drm_panfrost_get_param r = { which, 0, 0 };

	return call(client, kPanfrostGetParam, &r) == kIOReturnSuccess ? r.value : ~0ull;
}

/* ---- the scenarios ---- */

static void
buffers(void)
{
	mali();
	task_t task = fake_program();
	DarwinMaliUserClient * client = opened(task);
	const uint64_t whole = parameter(client, kMaliParamFree);
	uint64_t gpu = 0, again = 0;

	CHECK(parameter(client, 0) == 0x6221 && parameter(client, 0x9999) == ~0ull, "what the GPU is");
	CHECK(whole == REGION - GSI_GPU_KBASE_PAGE && parameter(client, kMaliParamRegion) == whole, "%llu bytes", (unsigned long long) whole);

	/* data: a piece of the region, zeroed, the program's to write */
	const uint32_t data = made(client, 100000, PANFROST_BO_NOEXEC, &gpu);
	uint8_t * bytes = mapped(client, data);
	CHECK(data != 0 && bytes != NULL && gpu == REGION_GPU + (uint64_t) (bytes - region), "a buffer of data");
	CHECK(mapped(client, data) == bytes && fake_at(task, (uintptr_t) bytes, 100000, true) == bytes, "one mapping of it");
	CHECK(parameter(client, kMaliParamFree) == whole - 7 * MALI_GRAIN, "what is left of the window");
	memset(bytes, 0x5a, 100000);
	CHECK(given_back(client, data) == kIOReturnSuccess && given_back(client, data) == kIOReturnBadArgument, "given back once");
	CHECK(fake_at(task, (uintptr_t) bytes, 1, false) == NULL && mapped(client, data) == NULL, "its mapping goes with it");
	CHECK(parameter(client, kMaliParamFree) == whole, "all of the window there again");
	const uint32_t next = made(client, 100000, PANFROST_BO_NOEXEC, &again);
	bytes = mapped(client, next);
	CHECK(again == gpu && bytes[0] == 0 && bytes[99999] == 0, "the next one of that memory starts as zeros");

	/* code: kbase's, never the program's, filled through gpud */
	uint8_t * text = fake_program_memory(task, 65536, true);
	for (unsigned i = 0; i < 65536; i++) {
		text[i] = (uint8_t) (i * 7 + 1);
	}
	const uint32_t code = made(client, 65536, 0, &gpu);
	struct mali_upload up = { code, 0, 16, (uintptr_t) text, 65000 };
	CHECK(mapped(client, code) == NULL && space[gpu].kind == GSI_GPU_KBASE_MEM_CODE, "a buffer of code");
	CHECK(call(client, kDarwinMaliUpload, &up) == kIOReturnSuccess && memcmp(&space[gpu].code[16], text, 65000) == 0 &&
	    space[gpu].code[0] == 0, "filled");
	up.offset = 1000;
	CHECK(call(client, kDarwinMaliUpload, &up) == kIOReturnBadArgument, "past its end");
	up.offset = ~0ull - 10;
	CHECK(call(client, kDarwinMaliUpload, &up) == kIOReturnBadArgument, "past the end of the numbers");
	up.handle = next;
	up.offset = 0;
	CHECK(call(client, kDarwinMaliUpload, &up) == kIOReturnBadArgument, "into one of data");
	const uint32_t heap = made(client, 128 << 20, PANFROST_BO_NOEXEC | PANFROST_BO_HEAP, &gpu);
	struct drm_panfrost_get_bo_offset where = { heap, 0, 0 };
	CHECK(heap != 0 && space[gpu].kind == GSI_GPU_KBASE_MEM_HEAP && space[gpu].size == 128 << 20, "the tiler's heap");
	CHECK(call(client, kPanfrostGetBOOffset, &where) == kIOReturnSuccess && where.offset == gpu, "where it is");

	/* what there is not */
	CHECK(made(client, 0, PANFROST_BO_NOEXEC) == 0 && made(client, 600u << 20, PANFROST_BO_NOEXEC) == 0 &&
	    made(client, ~0u, PANFROST_BO_NOEXEC) == 0 && made(client, 4096, 0x100) == 0, "no size, too much, a flag there is not");
	CHECK(made(client, 65u << 20, PANFROST_BO_NOEXEC) == 0, "more than the window");
	no_more_memory = true;
	CHECK(made(client, 4096, 0) == 0 && made(client, 4096, PANFROST_BO_HEAP) == 0, "kbase has no more");
	no_more_memory = false;
	const size_t there = space.size();
	closed(client);
	CHECK(there == 2 && space.empty(), "%zu buffers left in the GPU's address space", space.size());
	fake_program_gone(task);
}

/* the window in pieces: every order of giving back leaves it whole */
static void
window(void)
{
	mali();
	task_t task = fake_program();
	DarwinMaliUserClient * client = opened(task);
	const uint64_t whole = parameter(client, kMaliParamFree);
	std::vector<uint32_t> all;
	std::map<uint64_t, uint64_t> taken;

	srandom(7);
	for (unsigned step = 0; step < 6000; step++) {
		if (all.size() < 200 && random() % 2) {
			uint64_t gpu;
			const uint32_t size = 1 + (uint32_t) (random() % 200000);
			const uint32_t handle = made(client, size, PANFROST_BO_NOEXEC | kMaliBoUnzeroed, &gpu);

			if (handle != 0) {
				const uint64_t bytes = (size + MALI_GRAIN - 1) & ~(MALI_GRAIN - 1);
				std::map<uint64_t, uint64_t>::iterator after = taken.lower_bound(gpu);

				CHECK(after == taken.end() || gpu + bytes <= after->first, "step %u: over the next one", step);
				CHECK(after == taken.begin() || (--after, after->first + after->second <= gpu), "step %u: over the one before", step);
				CHECK(gpu >= REGION_GPU + GSI_GPU_KBASE_PAGE && gpu + bytes <= REGION_GPU + REGION, "step %u: outside the window", step);
				taken[gpu] = bytes;
				all.push_back(handle);
			}
		} else if (!all.empty()) {
			const size_t which = (size_t) random() % all.size();
			struct drm_panfrost_get_bo_offset where = { all[which], 0, 0 };

			CHECK(call(client, kPanfrostGetBOOffset, &where) == kIOReturnSuccess, "step %u", step);
			taken.erase(where.offset);
			CHECK(given_back(client, all[which]) == kIOReturnSuccess, "step %u", step);
			all[which] = all.back();
			all.pop_back();
		}
	}
	for (size_t i = 0; i < all.size(); i++) {
		given_back(client, all[i]);
	}
	CHECK(parameter(client, kMaliParamFree) == whole && gMaliExtentCount == 1, "%u pieces", gMaliExtentCount);
	const uint32_t everything = made(client, (uint32_t) whole, PANFROST_BO_NOEXEC | kMaliBoUnzeroed);
	CHECK(everything != 0 && made(client, 1, PANFROST_BO_NOEXEC) == 0, "the whole of it");
	closed(client);
	fake_program_gone(task);
}

/* what a job uses stays until it is done, whoever has given it back */
static void
in_use(void)
{
	mali();
	task_t task = fake_program();
	DarwinMaliUserClient * client = opened(task);
	uint64_t gpu, other, code_gpu;
	const uint32_t data = made(client, 16384, PANFROST_BO_NOEXEC, &gpu);
	const uint32_t code = made(client, 16384, 0, &code_gpu);
	uint8_t * own = fake_program_memory(task, PAGE_SIZE, true);
	struct mali_user_memory pages = { (uintptr_t) own, PAGE_SIZE, 0, 0 };
	MiniIOSurface * s = surface(64, 64);
	struct mali_surface pixels = {};

	pixels.surface = s->sid;
	CHECK(call(client, kDarwinMaliSurface, &pixels) == kIOReturnSuccess && pixels.handle != 0, "a surface's");
	CHECK(call(client, kDarwinMaliUserMemory, &pages) == kIOReturnSuccess && pages.handle != 0, "pages of the program's");
	gpu_stands = true;
	const uint32_t first = submitted(client, 0x1000, { data, code, pages.handle, pixels.handle });
	const uint32_t second = submitted(client, 0x2000, {});
	CHECK(first == 1 && second == 2 && ran.size() == 2 && ran[0].jc == 0x1000 && ran[0].requirements == 0, "given to the GPU");
	CHECK(submitted(client, 0, {}) == 0, "no chain");
	const int prepared = s->memory->prepared;
	given_back(client, data);
	given_back(client, code);
	given_back(client, pixels.handle);
	given_back(client, pages.handle);
	MiniIOSurfaceDrop(s);
	CHECK(made(client, 16384, PANFROST_BO_NOEXEC, &other) != 0 && other != gpu, "its memory is not given out again meanwhile");
	CHECK(surfaces_there == 1 && prepared == 1 && s->memory->prepared == 1 && space.size() == 3, "the surface is there meanwhile");
	CHECK(waited(client, first, 0) == kIOReturnTimeout && waited(client, first, 30) == kIOReturnTimeout, "not done");
	finish(1);
	CHECK(waited(client, first, 1000) == kIOReturnSuccess && waited(client, second, 0) == kIOReturnTimeout, "the first is done");
	CHECK(made(client, 16384, PANFROST_BO_NOEXEC, &other) != 0 && other == gpu, "its memory given out again");
	CHECK(submitted(client, 0x3000, {}) == 3, "the third");
	CHECK(surfaces_there == 0 && space.empty(), "what the first used is gone: %u, %zu", surfaces_there, space.size());

	/* a chain that faulted: said to who waits for its number, once it is done */
	page->fault_number[0] = 3;
	page->fault_event[0] = 0x58;
	page->fault_count = 1;
	finish(3);
	CHECK(waited(client, 3, 1000) == kIOReturnIOError && waited(client, 2, 1000) == kIOReturnSuccess, "the third's fault");
	closed(client);
	fake_program_gone(task);
}

static void
surface_buffers(void)
{
	mali();
	task_t task = fake_program();
	DarwinMaliUserClient * client = opened(task);
	MiniIOSurface * s = surface(100, 60);
	struct mali_surface r = {};

	r.surface = s->sid;
	r.handle = kMaliDescribe;
	CHECK(call(client, kDarwinMaliSurface, &r) == kIOReturnSuccess && r.handle == 0 && r.width == 100 && r.rowBytes == 400 &&
	    r.size == 24576 && space.empty(), "told of");
	CHECK(call(client, kDarwinMaliSurface, &r) == kIOReturnSuccess && r.handle != 0 && s->holders == 2, "a buffer of it");
	const uint32_t handle = r.handle;
	r.handle = 0;
	CHECK(call(client, kDarwinMaliSurface, &r) == kIOReturnSuccess && r.handle == handle && s->holders == 2, "asked for again, the same");
	CHECK(space[r.gpu].runs.size() == 1 && space[r.gpu].runs[0].phys == (uintptr_t) s->kpixels && !space[r.gpu].read_only, "its pages");
	r.surface = 77;
	CHECK(call(client, kDarwinMaliSurface, &r) == kIOReturnNotFound, "one there is not");

	/* out of the caches at the first submission, not at the next, and after a processor wrote it */
	CHECK(submitted(client, 0x1000, { handle | kMaliSubmitSampled }) == 1 && pushed_out.size() == 1 &&
	    pushed_out[0].first == (uintptr_t) s->kpixels && pushed_out[0].second >= s->info.allocSize, "out of the caches");
	CHECK(s->drawn == 0 && seeds_moved == 0, "only read");
	submitted(client, 0x1000, { handle | kMaliSubmitSampled, handle });
	CHECK(s->drawn == 2 && seeds_moved == 1, "drawn into");
	pushed_out.clear();
	s->shared()->seed++;
	submitted(client, 0x1000, { handle | kMaliSubmitSampled });
	CHECK(pushed_out.size() == 1, "written by a processor: %zu", pushed_out.size());
	CHECK(GsiMaliSurfaceDrawn(s, 100) && dropped_from_caches == 1 && GsiMaliSurfaceDrawn(s, 100) && dropped_from_caches == 1, "read back once");
	gpu_stands = true;
	submitted(client, 0x1000, { handle });
	CHECK(!GsiMaliSurfaceDrawn(s, 0) && !GsiMaliSurfaceDrawn(s, 20), "the GPU has it");
	finish(4);
	CHECK(GsiMaliSurfaceDrawn(s, 0) && dropped_from_caches == 2, "done");
	gpu_stands = false;

	/* around memory of its maker's that starts in the middle of a page, and memory that may only be read */
	uint8_t * own = fake_program_memory(task, 4 * PAGE_SIZE, true);
	MiniIOSurface * around = surface_around(task, own + 4096 + 100, 20000, false);
	r.surface = around->sid;
	r.handle = 0;
	CHECK(call(client, kDarwinMaliSurface, &r) == kIOReturnSuccess && r.offset == 100 && r.size == 20480, "from the middle of a page");
	CHECK(space[r.gpu].runs.size() == 1 && space[r.gpu].runs[0].phys == (uintptr_t) own + 4096 && space[r.gpu].runs[0].bytes == 20480, "its pages");
	pushed_out.clear();
	submitted(client, 0x1000, { r.handle });
	CHECK(pushed_out.size() == 1 && pushed_out[0].first == (uintptr_t) own + 4196 && pushed_out[0].second <= 20000, "no more than its own bytes");
	struct mali_sync some = { r.handle, 0, 0, 150 };
	pushed_out.clear();
	CHECK(call(client, kDarwinMaliSync, &some) == kIOReturnSuccess && pushed_out.size() == 1 && pushed_out[0].second == 50, "a part of it");
	some.size = 1 << 20;
	CHECK(call(client, kDarwinMaliSync, &some) == kIOReturnBadArgument, "past its end");
	uint8_t * file = fake_program_memory(task, PAGE_SIZE, false);
	MiniIOSurface * picture = surface_around(task, file, PAGE_SIZE, true);
	r.surface = picture->sid;
	r.handle = 0;
	CHECK(call(client, kDarwinMaliSurface, &r) == kIOReturnSuccess && r.handle != 0, "a picture its maker may only read");
	CHECK(r.handle != 0 && space[r.gpu].read_only, "nor may the GPU write it");

	/* one kbase does not take leaves nothing behind */
	MiniIOSurface * last = surface(16, 16);
	no_more_memory = true;
	r.surface = last->sid;
	r.handle = 0;
	CHECK(call(client, kDarwinMaliSurface, &r) == kIOReturnNoMemory && last->holders == 1 && last->memory->prepared == 0, "refused");
	no_more_memory = false;
	closed(client);
	CHECK(s->holders == 1 && around->holders == 1 && picture->holders == 1 && space.empty(), "all of it let go");
	CHECK(s->memory->prepared == 0 && around->client->prepared == 1, "and its pages");
	fake_program_gone(task);
}

static void
user_memory(void)
{
	mali();
	task_t task = fake_program();
	DarwinMaliUserClient * client = opened(task);
	uint8_t * own = fake_program_memory(task, 4 * PAGE_SIZE, true);
	uint8_t * file = fake_program_memory(task, PAGE_SIZE, false);
	struct mali_user_memory r = { (uintptr_t) own, 4 * PAGE_SIZE, 0, 0 };
	struct drm_panfrost_get_bo_offset where = {};

	CHECK(call(client, kDarwinMaliUserMemory, &r) == kIOReturnSuccess, "its own");
	where.handle = r.handle;
	CHECK(call(client, kPanfrostGetBOOffset, &where) == kIOReturnSuccess && space[where.offset].size == 4 * PAGE_SIZE &&
	    !space[where.offset].read_only, "where");
	r = { (uintptr_t) file, PAGE_SIZE, 0, 0 };
	CHECK(call(client, kDarwinMaliUserMemory, &r) == kIOReturnVMError, "to be written, which it may not");
	r.flags = kMaliUserReadOnly;
	CHECK(call(client, kDarwinMaliUserMemory, &r) == kIOReturnSuccess, "to be read");
	where.handle = r.handle;
	CHECK(call(client, kPanfrostGetBOOffset, &where) == kIOReturnSuccess && space[where.offset].read_only, "by the GPU too");
	r = { (uintptr_t) own + 4096, PAGE_SIZE, 0, 0 };
	CHECK(call(client, kDarwinMaliUserMemory, &r) == (4096 & PAGE_MASK ? kIOReturnBadArgument : kIOReturnSuccess), "not whole pages");
	r = { (uintptr_t) own, 1ull << 40, 0, 0 };
	CHECK(call(client, kDarwinMaliUserMemory, &r) == kIOReturnBadArgument, "too much");
	r = { (uintptr_t) region, PAGE_SIZE, 0, 0 };
	CHECK(call(client, kDarwinMaliUserMemory, &r) == kIOReturnVMError, "not the program's");
	closed(client);
	CHECK(space.empty(), "%zu left", space.size());
	fake_program_gone(task);
}

static void *
waits_for_nothing(void * client)
{
	(void) waited((DarwinMaliUserClient *) client, page->submitted + 1000, 60000);
	return NULL;
}

/* a wait takes one of gpud's channels: for a submission nobody gave, a minute of it for nothing, and every program stands */
static void
waits(void)
{
	mali();
	task_t task = fake_program(), other = fake_program();
	DarwinMaliUserClient * client = opened(task), * others = opened(other);
	pthread_t threads[GSI_GPU_CHANNELS + 4];

	CHECK(waited(client, 0, 1000) == kIOReturnSuccess, "for none");
	submitted(client, 0x1000, {});
	CHECK(waited(client, 1, -1) == kIOReturnSuccess, "for one that is done");
	for (unsigned i = 0; i < GSI_GPU_CHANNELS + 4; i++) {
		pthread_create(&threads[i], NULL, waits_for_nothing, client);
	}
	usleep(200000);
	CHECK(channels_taken == 0, "%u of gpud's %u channels wait for what nobody gave", channels_taken, GSI_GPU_CHANNELS);
	CHECK(waited(client, 2, 20) == kIOReturnBadArgument, "refused");
	if (channels_taken == 0) {
		CHECK(made(others, 4096, 0) != 0 && submitted(others, 0x1000, {}) == 2 && waited(others, 2, 1000) == kIOReturnSuccess, "another program's");
		for (unsigned i = 0; i < GSI_GPU_CHANNELS + 4; i++) {
			pthread_join(threads[i], NULL);
		}
		closed(client);
		closed(others);
	}
}

/*
 * A connection is a port, and a port can be handed to another program: the one that opened it ends, and the next program made
 * stands where it stood. What the connection does is for the program that opened it, or for nobody.
 */
static void
handed_on(void)
{
	mali();
	task_t task = fake_program();
	DarwinMaliUserClient * client = opened(task);
	uint8_t * own = fake_program_memory(task, PAGE_SIZE, true);
	const uint32_t handle = made(client, 16384, PANFROST_BO_NOEXEC);
	struct mali_user_memory r = { (uintptr_t) own, PAGE_SIZE, 0, 0 };
	struct mali_status told = {};

	fake_program_gone(task);
	task_t next = fake_program();
	uint8_t * its = fake_program_memory(next, PAGE_SIZE, true);
	CHECK(mapped(client, handle) == NULL, "a buffer mapped into another program");
	CHECK(call(client, kDarwinMaliStatus, &told) != kIOReturnSuccess, "gpud's page mapped into another program");
	r.address = (uintptr_t) its;
	CHECK(call(client, kDarwinMaliUserMemory, &r) != kIOReturnSuccess, "another program's memory the GPU's");
	CHECK(next != task, "its task given out again while the connection has it");
	closed(client);
	fake_program_gone(next);

	/* and the same of the clients of Metal's, which tell gpud whose they are when they close */
	kind = GSI_GPU_KIND_REIMS;
	IOUserClient * device = NULL;
	task = fake_program();
	CHECK(GsiGpuNewUserClient(IOService::getPlatform(), task, NULL, kUmGpuTypeAccelerator, NULL, &device) == kIOReturnSuccess, "open");
	CHECK(open_there.size() == 1, "in gpud too");
	fake_program_gone(task);
	closed(device);
	CHECK(open_there.empty(), "and closed there");
}

struct late {
	DarwinMaliUserClient *  client;
	IOReturn                result;
};
static void *
asks_late(void * p)
{
	struct late * late = (struct late *) p;
	struct mali_status told = {};

	late->result = call(late->client, kDarwinMaliStatus, &told);
	return NULL;
}

static void
after_the_end(void)
{
	mali();
	task_t task = fake_program();
	const int before_it = fake_objects;
	DarwinMaliUserClient * client = opened(task);
	struct mali_status told = {};
	const int objects = fake_objects;

	CHECK(call(client, kDarwinMaliStatus, &told) == kIOReturnSuccess && told.size == GSI_GPU_KBASE_PAGE, "gpud's page");
	CHECK(fake_at(task, told.address, GSI_GPU_KBASE_PAGE, false) == region && fake_at(task, told.address, 4, true) == NULL, "to be read alone");
	client->clientClose();
	CHECK(fake_objects == objects, "%d objects left", fake_objects - objects);
	CHECK(call(client, kDarwinMaliStatus, &told) == kIOReturnNotOpen && made(client, 4096, PANFROST_BO_NOEXEC) == 0, "closed");
	/* (a call that was past the first look as another thread closed it) */
	pthread_t thread;
	struct late late = { opened(task), kIOReturnSuccess };
	const int before = fake_objects;
	IOLockLock(gMaliLock);
	pthread_create(&thread, NULL, asks_late, &late);
	usleep(50000);
	late.client->fClosed = true;
	IOLockUnlock(gMaliLock);
	pthread_join(thread, NULL);
	CHECK(late.result == kIOReturnNotOpen && fake_objects == before, "a mapping made after the end");
	late.client->fClosed = false;
	closed(late.client);
	client->detach(client->getProvider());
	client->release();
	CHECK(fake_objects == before_it, "%d objects left", fake_objects - before_it);

	/* gpud gone, and the GPU with it: every call says so, nothing waits */
	client = opened(task);
	const uint32_t handle = made(client, 4096, PANFROST_BO_NOEXEC);
	gpu_stands = true;
	const uint32_t seq = submitted(client, 0x1000, { handle });
	gpud_gone = true;
	CHECK(made(client, 4096, 0) == 0 && submitted(client, 0x1000, { handle }) == 0, "nobody to ask");
	CHECK(waited(client, seq, 1000) == kIOReturnSuccess, "nothing to wait for");
	closed(client);
	char report[1024];
	CHECK(GsiMaliReport(report, sizeof(report)) > 0 && strstr(report, "3 clients, 0 buffers (0 surfaces)") != NULL, "%s", report);
	fake_program_gone(task);
}

/* the surfaces a command buffer of Metal's writes: named, waited for, retired */
static IOReturn
names(IOUserClient * client, const std::vector<uint64_t> & words)
{
	IOExternalMethodArguments a = {};

	a.structureInput = words.data();
	a.structureInputSize = (uint32_t) (words.size() * sizeof(uint64_t));
	return client->externalMethod(kUmGpuRgfxSurfaceWrites, &a, NULL, NULL, NULL);
}

static IOReturn
retires(IOUserClient * client, uint64_t queue, uint64_t seqno)
{
	const uint64_t in[2] = { queue, seqno };
	IOExternalMethodArguments a = {};

	a.scalarInput = in;
	a.scalarInputCount = 2;
	return client->externalMethod(kUmGpuRgfxSurfaceRetire, &a, NULL, NULL, NULL);
}

static IOUserClient *
metal(task_t task, uint32_t type)
{
	IOUserClient * client = NULL;

	kind = GSI_GPU_KIND_REIMS;
	if (region == NULL) {
		region = (uint8_t *) mmap(NULL, REGION, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
		fake_physical(GSI_GPU_REGION_PHYS, region, REGION);
	}
	if (GsiGpuNewUserClient(IOService::getPlatform(), task, NULL, type, NULL, &client) != kIOReturnSuccess) {
		return NULL;
	}
	return client;
}

static void
written_surfaces(void)
{
	task_t task = fake_program();
	IOUserClient * client = metal(task, kUmGpuTypeAccelerator), * second = metal(task, kUmGpuTypeAccelerator);
	MiniIOSurface * a = surface(8, 8), * b = surface(8, 8);

	CHECK(names(client, { 1, 10, 2, 0, a->sid, 0, b->sid }) == kIOReturnSuccess && a->gpuWrites == 1 && a->holders == 2 &&
	    a->shared()->seed == 1, "two of them");
	CHECK(names(second, { 1, 10, 1, 0, a->sid }) == kIOReturnSuccess && a->gpuWrites == 2, "another client's");
	CHECK(!GsiGpuSurfaceWritten(a, 0) && !GsiGpuSurfaceWritten(a, 20), "not written yet");
	CHECK(retires(client, 2, 99) == kIOReturnSuccess && retires(client, 1, 9) == kIOReturnSuccess && a->gpuWrites == 2, "another queue, one before");
	CHECK(retires(client, 1, 10) == kIOReturnSuccess && a->gpuWrites == 1 && b->gpuWrites == 0 && b->holders == 1, "its own");
	CHECK(retires(second, 1, 12) == kIOReturnSuccess && GsiGpuSurfaceWritten(a, 0) && a->holders == 1, "written");

	/* a list that is not what it says */
	CHECK(names(client, { 1, 11 }) == kIOReturnBadArgument && names(client, { 1, 11, 1 }) == kIOReturnBadArgument &&
	    names(client, { 1, 11, 0, 0, a->sid }) == kIOReturnBadArgument, "shorter, longer");
	CHECK(names(client, std::vector<uint64_t>(kUmGpuWritesWords + 2, 1)) == kIOReturnBadArgument, "too long");
	CHECK(names(client, { 1, 11, 0 }) == kIOReturnSuccess, "none");
	CHECK(names(client, { 1, 11, 3, 0, 999, 0, 0, 0, ~0ull }) == kIOReturnSuccess && gUmGpuWriteCount == 0, "surfaces there are not");
	CHECK(names(client, { 1, 11, 1ull << 60 }) == kIOReturnBadArgument, "a count whose bytes are past 64 bits");
	CHECK(names(client, { 1, 11, (1ull << 60) + 1, 0, a->sid }) == kIOReturnBadArgument, "and one more");

	/* more than there is room for, and a client that goes with its own pending */
	std::vector<uint64_t> many = { 1, 20, 64 };
	for (unsigned i = 0; i < 64; i++) {
		many.push_back(0);
		many.push_back(a->sid);
	}
	for (unsigned i = 0; i < 9; i++) {
		CHECK(names(client, many) == kIOReturnSuccess, "list %u", i);
	}
	CHECK(gUmGpuWriteCount == kUmGpuWritesMax && a->gpuWrites == kUmGpuWritesMax && a->holders == kUmGpuWritesMax + 1, "%u", gUmGpuWriteCount);
	closed(client);
	CHECK(gUmGpuWriteCount == 0 && a->gpuWrites == 0 && a->holders == 1, "gone with it");
	closed(second);
	CHECK(open_there.empty(), "%zu left open in gpud", open_there.size());
	CHECK(metal(task, 'none') == NULL, "a type there is not");
	fake_program_gone(task);
	MiniIOSurfaceDrop(a);
	MiniIOSurfaceDrop(b);
}

/* GPU driver over the phone's Vulkan: its clients alone, whose surfaces the display waits for too */
static void
vulkan_clients(void)
{
	task_t task = fake_program();
	MiniIOSurface * a = surface(8, 8);

	CHECK(metal(task, GSI_GPU_VULKAN_CLIENT) == NULL, "none where the GPU is reims-vgpu's");
	kind = GSI_GPU_KIND_VULKAN;
	IOUserClient * client = NULL;
	CHECK(GsiGpuNewUserClient(IOService::getPlatform(), task, NULL, kUmGpuTypeAccelerator, NULL, &client) == kIOReturnUnsupported &&
	    GsiGpuNewUserClient(IOService::getPlatform(), task, NULL, kUmGpuTypeDevice, NULL, &client) == kIOReturnUnsupported, "reims-vgpu's here");
	CHECK(GsiGpuNewUserClient(IOService::getPlatform(), task, NULL, GSI_GPU_VULKAN_CLIENT, NULL, &client) == kIOReturnSuccess &&
	    open_there.size() == 1, "its own");
	if (client == NULL) {
		return;
	}
	CHECK(names(client, { 0, 5, 1, 0, a->sid }) == kIOReturnSuccess && !GsiGpuSurfaceWritten(a, 0), "being drawn");
	CHECK(retires(client, 0, 5) == kIOReturnSuccess && GsiGpuSurfaceWritten(a, 0), "drawn");
	CHECK(names(client, { 0, 6, 1, 0, a->sid }) == kIOReturnSuccess, "once more");
	closed(client);
	CHECK(a->gpuWrites == 0 && open_there.empty(), "gone with it");
	fake_program_gone(task);
	MiniIOSurfaceDrop(a);
}

/* what gpud asks of the calling thread: a window in the program, and the region's blocks in it */
static uint64_t asked[4], answer[GSI_GPU_SCALARS];
static uint32_t asked_kind, asked_count;
static int32_t
asks_that(gsi_gpu_upcall_t up, void * client, struct gsi_gpu_msg * m)
{
	m->nscalars = 0;
	return up(client, asked_kind, asked, asked_count, answer);
}

static IOReturn
upcall(IOUserClient * client, uint32_t what, std::vector<uint64_t> in)
{
	IOExternalMethodArguments a = {};

	asked_kind = what;
	asked_count = (uint32_t) in.size();
	memset(asked, 0, sizeof(asked));
	std::copy(in.begin(), in.end(), asked);
	asks = asks_that;
	return client->externalMethod(1, &a, NULL, NULL, NULL);
}

static void
windows(void)
{
	task_t task = fake_program();
	IOUserClient * client = metal(task, kUmGpuTypeAccelerator);
	const int objects = fake_objects;

	CHECK(upcall(client, GSI_GPU_UP_MAP, { 0, 0, kUmGpuPage, 0 }) == kIOReturnNotOpen, "no window yet");
	CHECK(upcall(client, GSI_GPU_UP_RESERVE, { REGION + 1, 0 }) == kIOReturnBadArgument && upcall(client, GSI_GPU_UP_RESERVE, { 0, 0 }) ==
	    kIOReturnBadArgument, "larger than the region, and none");
	CHECK(upcall(client, GSI_GPU_UP_RESERVE, { 1 << 20, 0 }) == kIOReturnSuccess, "a window");
	const uint64_t base = answer[0];
	CHECK(fake_at(task, base, 1 << 20, false) != NULL && fake_at(task, base, 1, true) == NULL, "in the program, to be read");
	CHECK(upcall(client, GSI_GPU_UP_RESERVE, { 1 << 20, 0 }) == kIOReturnSuccess && answer[0] == base, "the same one");
	CHECK(upcall(client, GSI_GPU_UP_MAP, { base, kUmGpuPage, kUmGpuPage, 0 }) == kIOReturnSuccess, "a block in it");
	CHECK(upcall(client, GSI_GPU_UP_UNMAP, { base, kUmGpuPage }) == kIOReturnSuccess, "and out");
	const struct { uint64_t va, offset, length; } wrong[] = {
		{ base - kUmGpuPage, 0, kUmGpuPage }, { base + (1 << 20), 0, kUmGpuPage }, { base, 0, (1 << 20) + kUmGpuPage },
		{ base + 1, 0, kUmGpuPage }, { base, 0, 0 }, { base, REGION, kUmGpuPage }, { base, 0 - kUmGpuPage, kUmGpuPage },
		{ base + kUmGpuPage, 0, 0 - kUmGpuPage }, { 0, 0, kUmGpuPage },
	};
	for (unsigned i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
		CHECK(upcall(client, GSI_GPU_UP_MAP, { wrong[i].va, wrong[i].offset, wrong[i].length, 0 }) == kIOReturnBadArgument, "wrong %u", i);
	}
	uint8_t * own = fake_program_memory(task, PAGE_SIZE, true);
	CHECK(upcall(client, GSI_GPU_UP_PHYS, { (uintptr_t) own, 16 }) == kIOReturnSuccess && answer[0] == (uintptr_t) own, "where its memory is");
	CHECK(upcall(client, GSI_GPU_UP_PHYS, { (uintptr_t) region, 16 }) != kIOReturnSuccess, "what is not its own");
	CHECK(upcall(client, GSI_GPU_UP_RELEASE, {}) == kIOReturnSuccess && fake_objects == objects, "%d objects left", fake_objects - objects);
	asks = NULL;
	closed(client);
	fake_program_gone(task);
}

int
main(int argc, char ** argv)
{
	static const struct { const char * name; void (* run)(void); } scenarios[] = {
		{ "buffers", buffers }, { "window", window }, { "in_use", in_use }, { "surface_buffers", surface_buffers },
		{ "user_memory", user_memory }, { "waits", waits }, { "handed_on", handed_on }, { "after_the_end", after_the_end },
		{ "written_surfaces", written_surfaces }, { "vulkan_clients", vulkan_clients }, { "windows", windows },
	};

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
			_exit(failures ? 1 : 0);        /* (threads of a program may still wait) */
		}
	}
	return argc < 2 ? 0 : 2;
}

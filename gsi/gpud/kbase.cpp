/*
 * Darwin GSI: darwin-gpud's Mali -- the phone's own, through Arm's kbase driver (/dev/mali0 of a job manager's
 * kbase, interface 11), the Arcturus way (osfmk/gsi/gsi_gpu.h, GSI_GPU_KIND_KBASE; the kernel's side is
 * bsd/dev/gsi/gsi_mali.c). Nothing here draws or compiles: the kernel and the programs over it write the GPU's job
 * descriptors themselves, and this puts memory into the GPU's address space and runs the job chains it is given, on one
 * kbase context of its own.
 *
 * The memory:
 *
 *   - the region, which every process of the machine maps (GSI_FD_GPU): a buffer of Android's ION (or of a dma-buf
 *   heap)
 *     that the processors do not cache, imported into kbase once (UMM) and kept on the GPU (a sticky resource), so
 *     that its byte X is the GPU's byte region_gpu + X. Its first page is ours (struct gsi_gpu_kbase_page); the rest is
 *     the kernel's to give out as it likes, with no call. What a core writes there is in memory when the GPU reads it,
 *     and the other way round: nobody cleans a cache for it;
 *   - kbase's own memory, which no processor of the machine reaches (ALLOC): a target only the GPU draws into, the
 *     tiler's heap (which kbase grows at the GPU's faults past what it has), shaders in kbase's executable window
 *     (which only gpud writes: WRITE);
 *   - pages of the machine's memory (MAP: an IOSurface's, a program's own): made contiguous in this program's address
 *     space a second time (mremap of an old size of 0: the same pages, no copy) and imported as a user buffer
 *     (kbase's own job pins them in this process, SOFT_EXT_RES_MAP, and the sticky resource keeps them on the GPU, as
 *     kbase_drm.c's bo_userptr() does). These the processors cache and the Mali does not see in their caches: the
 *     kernel cleans and drops the lines (gsi_gpu_kbase_page's coherent 0).
 *
 * kbase chooses every GPU address (no fixed one: its get_unmapped_area refuses MAP_FIXED), so the kernel learns each
 * from the answers here, and the region's from the page.
 *
 * A submission: the kernel's job chains, one kbase atom each, each after the one before it (an order dependency), so
 * that they end in the order given and `retired` is the last submission whose chains have all ended. A thread reads
 * kbase's events; a chain that did not end DONE is told in the log with its jobs' headers.
 *
 * Before the hello, a test of the whole of it on the GPU: a chain of write-value jobs into the region, into kbase's
 * memory and into pages of a memfd mapped as MAP maps the machine's, each word read back where a core can.
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>

#include <map>
#include <vector>

#include "kbase/mali_kbase_uapi.h"
#include "gsi_gpu.h"

#ifndef MREMAP_FIXED
#define MREMAP_MAYMOVE          1
#define MREMAP_FIXED            2
#endif

namespace {

constexpr uint64_t PAGE = 4096;
constexpr uint8_t STAY_ATOM = 0;                /* the atom number of kbase's jobs that keep MAP's pages; chains 1..255 */
constexpr uint64_t EXEC_PAGES = 1ull << 20;     /* kbase's EXEC_VA zone: 4 GB */
constexpr uint64_t REGION_DEFAULT_MB = 192;

/* ---- the dma-buf sources (Linux's uapi) ------------------------------------------------------------------------ */

/* ION, Linux 4.12 to 5.10 (drivers/staging/android/uapi/ion.h) */
struct ion_allocation_data {
	uint64_t len;
	uint32_t heap_id_mask, flags, fd, unused;
};
struct ion_heap_data {
	char name[32];
	uint32_t type, heap_id, reserved0, reserved1, reserved2;
};
struct ion_heap_query {
	uint32_t cnt, reserved0;
	uint64_t heaps;
	uint32_t reserved1, reserved2;
};
#define ION_IOC_ALLOC           _IOWR('I', 0, struct ion_allocation_data)
#define ION_IOC_HEAP_QUERY      _IOWR('I', 8, struct ion_heap_query)
constexpr uint32_t ION_HEAP_TYPE_SYSTEM = 0;

/* dma-buf heaps, Linux 5.6 on (include/uapi/linux/dma-heap.h) */
struct dma_heap_allocation_data {
	uint64_t len;
	uint32_t fd, fd_flags;
	uint64_t heap_flags;
};
#define DMA_HEAP_IOCTL_ALLOC    _IOWR('H', 0, struct dma_heap_allocation_data)

/* ---- state -------------------------------------------------------------------------------------------------- */

int kfd = -1;
uint16_t kbase_major, kbase_minor;    /* the driver's interface */
bool exec_zone;                         /* kbase gave code a window of its own (MEM_EXEC_INIT) */
uint64_t props[KBASE_GPUPROP_COUNT];
uint8_t *ram;                           /* the machine's memory, mapped whole */
uint64_t ram_phys, ram_bytes;
int region_fd = -1;
uint8_t *region;                        /* the region, ours to read and write (not cached) */
uint64_t region_bytes, region_gpu;
void *region_cookie;                    /* kbase's mapping of it, which put it at region_gpu */
void *tracking = MAP_FAILED;            /* kbase's tracking page */
volatile gsi_gpu_kbase_page *page;
int stop_fd = -1;                       /* the event reader's end */
pthread_t reader_thread;
bool reading;                           /* there is one */

pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t ended;                   /* a chain ended (CLOCK_MONOTONIC) */

/* the chains: numbered from 1 here, chain n kbase's atom (n - 1) % 255 + 1 */
uint64_t sent_seq, done_seq;
uint64_t jc_of_atom[256], seq_of_atom[256], sent_ns_of_atom[256];
uint64_t last_end_ns;
struct submission {
	uint32_t number;
	uint64_t last_seq;                      /* its last chain's */
};
std::vector<submission> pending;        /* given, not all ended: oldest first */
uint32_t giving;                        /* the submission submit() is giving now (its chains not all given), or 0 */

/* memory of ALLOC's and MAP's, by its GPU address */
struct memory {
	uint64_t bytes;
	uint32_t kind;                          /* GSI_GPU_KBASE_MEM_*, or 0: MAP's */
	uint8_t *cpu;                           /* ours to write (CODE), or the pages' second mapping (MAP); else NULL */
	void *cookie;                           /* kbase's mapping that put it at its address (SAME_VA), or NULL */
};
std::map<uint64_t, memory> memories;
struct freeing {
	uint64_t gpu;
	uint32_t after;                         /* once this submission is done */
};
std::vector<freeing> to_free;
/* MAP's buffers coming in, by the kernel's name for each */
struct building {
	uint64_t bytes, got;
	uint8_t *reserve;                       /* the pages, contiguous here */
};
std::map<uint64_t, building> builds;

void
say(const char *fmt, ...)
{
	va_list ap;
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	fprintf(stderr, "darwin-gpud %5ld.%03ld: kbase: ", (long)t.tv_sec, t.tv_nsec / 1000000);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

uint64_t
now_ns()
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}

int
kioctl(unsigned long request, void *arg)
{
	int r;

	do {
		r = ioctl(kfd, request, arg);
	} while (r == -1 && errno == EINTR);
	return r == -1 ? -errno : 0;
}

/* [at, at + bytes) out of this processor's caches to memory, and dropped from them (EL0's DC CIVAC: Linux's SCTLR_EL1.UCI) */
void
to_memory(const void *at, uint64_t bytes)
{
	for (uintptr_t line = (uintptr_t)at & ~(uintptr_t)63; line < (uintptr_t)at + bytes; line += 64)
		__asm__ volatile("dc civac, %0" : : "r"(line) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

/* bytes of shared memory at from (a mapping of a file's) at to as well: the same pages */
int
alias(const void *from, void *to, uint64_t bytes)
{
	void *p = (void *)syscall(SYS_mremap, from, 0, bytes, MREMAP_MAYMOVE | MREMAP_FIXED, to);

	return p == MAP_FAILED ? -errno : p == to ? 0 : -EFAULT;
}

/* ---- the GPU ------------------------------------------------------------------------------------------------- */

/* Mesa's names (src/panfrost/model/pan_model.c), by the product's id without its architecture's revision (bits 7..4) */
const char *
model_name(uint32_t product)
{
	static const struct {
		uint32_t id;
		const char *name;
	} models[] = {
		{ 0x6000, "G71" }, { 0x6201, "G72" }, { 0x7000, "G51" }, { 0x7003, "G31" }, { 0x7201, "G76" },
		{ 0x7202, "G52" }, { 0x7402, "G52 r1" }, { 0x9001, "G57" }, { 0x9003, "G57" }, { 0x9204, "G68" },
		{ 0x9000, "G77" }, { 0x9002, "G78" },
	};
	for (const auto &m : models)
		if (m.id == (product & 0xff0f))
			return m.name;
	return nullptr;
}

int
read_props()
{
	struct kbase_ioctl_get_gpuprops gp = {};
	const int size = ioctl(kfd, KBASE_IOCTL_GET_GPUPROPS, &gp);

	if (size <= 0)
		return -errno;
	std::vector<uint8_t> b((size_t)size);
	gp.buffer = (uint64_t)(uintptr_t)b.data();
	gp.size = (uint32_t)size;
	if (ioctl(kfd, KBASE_IOCTL_GET_GPUPROPS, &gp) < 0)
		return -errno;
	for (int at = 0; at + 4 <= size;) {
		uint32_t key;
		uint64_t v = 0;

		memcpy(&key, &b[(size_t)at], 4);
		at += 4;
		const int len = 1 << (key & 3);
		if (at + len > size)
			break;
		memcpy(&v, &b[(size_t)at], (size_t)len);
		at += len;
		if ((key >> 2) < KBASE_GPUPROP_COUNT)
			props[key >> 2] = v;
	}
	return 0;
}

/* kbase's context: ours, the GPU's properties read; 0 or -errno */
int
open_gpu()
{
	struct kbase_ioctl_version_check vc = { KBASE_UK_MAJOR, KBASE_UK_MINOR };
	struct kbase_ioctl_set_flags sf = {};
	int r;

	kfd = open("/dev/mali0", O_RDWR | O_CLOEXEC);
	if (kfd < 0) {
		r = -errno;
		say("/dev/mali0: %s", strerror(errno));
		return r;
	}
	if ((r = kioctl(KBASE_IOCTL_VERSION_CHECK, &vc)) || vc.major != KBASE_UK_MAJOR) {
		say("kbase's interface is %u.%u, not a job manager's %u.x%s%s", vc.major, vc.minor, KBASE_UK_MAJOR,
		    r ? ": " : "", r ? strerror(-r) : "");
		return r ? r : -EPROTONOSUPPORT;
	}
	kbase_major = vc.major;
	kbase_minor = vc.minor;
	if ((r = kioctl(KBASE_IOCTL_SET_FLAGS, &sf))) {
		say("SET_FLAGS: %s", strerror(-r));
		return r;
	}
	/* (the tracking page: its mapping makes the context this process's -- no allocation before) */
	tracking = mmap(nullptr, PAGE, PROT_NONE, MAP_SHARED, kfd, (off_t)BASE_MEM_MAP_TRACKING_HANDLE);
	if (tracking == MAP_FAILED) {
		r = -errno;
		say("the tracking page: %s", strerror(errno));
		return r;
	}
	if ((r = read_props())) {
		say("GET_GPUPROPS: %s", strerror(-r));
		return r;
	}
	struct kbase_ioctl_mem_exec_init ei = { EXEC_PAGES };
	exec_zone = kioctl(KBASE_IOCTL_MEM_EXEC_INIT, &ei) == 0;
	if (!exec_zone)
		say("EXEC_VA's zone: %s (code where SAME_VA puts it)", strerror(errno));
	page = nullptr;
	return 0;
}

/* ---- memory ------------------------------------------------------------------------------------------------- */

/*
 * The region: N bytes the processors do not cache, as a dma-buf (-errno if none is to be had). A dma-buf heap's
 * "system-uncached" where there is one (Android 13 on), else ION's system heap without ION_FLAG_CACHED.
 */
int
make_region(uint64_t bytes, const char **from)
{
	int h = open("/dev/dma_heap/system-uncached", O_RDONLY | O_CLOEXEC);

	if (h >= 0) {
		dma_heap_allocation_data d = { bytes, 0, O_RDWR | O_CLOEXEC, 0 };
		const int r = ioctl(h, DMA_HEAP_IOCTL_ALLOC, &d) == 0 ? (int)d.fd : -errno;

		close(h);
		*from = "the dma-buf heap system-uncached";
		return r;
	}
	h = open("/dev/ion", O_RDONLY | O_CLOEXEC);
	if (h < 0)
		return -ENODEV;
	ion_heap_data heaps[32];
	ion_heap_query q = { 32, 0, (uint64_t)(uintptr_t)heaps, 0, 0 };
	int id = -1, r;

	if (ioctl(h, ION_IOC_HEAP_QUERY, &q) == 0)
		for (uint32_t i = 0; i < q.cnt && i < 32; i++)
			if (heaps[i].type == ION_HEAP_TYPE_SYSTEM && id < 0)
				id = (int)heaps[i].heap_id;
	if (id < 0) {
		close(h);
		return -ENODEV;
	}
	ion_allocation_data a = { bytes, 1u << (id & 31), 0, 0, 0 };
	r = ioctl(h, ION_IOC_ALLOC, &a) == 0 ? (int)a.fd : -errno;
	close(h);
	*from = "ION's system heap, uncached";
	return r;
}

/* the dma-buf fd imported into kbase and kept on the GPU: its GPU address (0 and -errno in *err if not) */
uint64_t
import_dmabuf(int fd, uint64_t bytes, void **cookie, int *err)
{
	union kbase_ioctl_mem_import mi = {};
	int f = fd;

	mi.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR |
		      BASE_MEM_COHERENT_LOCAL;
	mi.in.phandle = (uint64_t)(uintptr_t)&f;
	mi.in.type = BASE_MEM_IMPORT_TYPE_UMM;
	if ((*err = kioctl(KBASE_IOCTL_MEM_IMPORT, &mi)))
		return 0;
	if (!(mi.out.flags & BASE_MEM_NEED_MMAP) || mi.out.va_pages * PAGE < bytes) {
		struct kbase_ioctl_mem_free mf = { mi.out.gpu_va };
		(void)kioctl(KBASE_IOCTL_MEM_FREE, &mf);
		*err = -EINVAL;
		return 0;
	}
	/* (SAME_VA: the GPU's address is where the cookie's mapping is; that mapping is not ours to use) */
	void *k = mmap(nullptr, mi.out.va_pages * PAGE, PROT_NONE, MAP_SHARED, kfd, (off_t)mi.out.gpu_va);
	if (k == MAP_FAILED) {
		struct kbase_ioctl_mem_free mf = { mi.out.gpu_va };
		*err = -errno;
		(void)kioctl(KBASE_IOCTL_MEM_FREE, &mf);
		return 0;
	}
	uint64_t va = (uint64_t)(uintptr_t)k;
	struct kbase_ioctl_sticky_resource_map sm = { 1, (uint64_t)(uintptr_t)&va };
	if ((*err = kioctl(KBASE_IOCTL_STICKY_RESOURCE_MAP, &sm))) {
		munmap(k, mi.out.va_pages * PAGE);
		return 0;
	}
	*cookie = k;
	return va;
}

/*
 * BYTES of this program's memory at P (a shared mapping's: the machine's pages, or a memfd's) imported as a user buffer
 * and kept on the GPU (kbase_drm.c's bo_userptr()): its GPU address, at a cookie's mapping of kbase's that the CPU
 * does not reach; 0 and -errno in *err if not. (With the lock: the stay's atom is one.)
 */
uint64_t
import_user(const uint8_t *p, uint64_t bytes, bool read_only, void **cookie, int *err)
{
	base_mem_import_user_buffer ub = { (uint64_t)(uintptr_t)p, bytes };
	union kbase_ioctl_mem_import mi = {};

	mi.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD |
		      (read_only ? 0 : BASE_MEM_PROT_GPU_WR) | BASE_MEM_COHERENT_LOCAL | BASE_MEM_CACHED_CPU;
	mi.in.phandle = (uint64_t)(uintptr_t)&ub;
	mi.in.type = BASE_MEM_IMPORT_TYPE_USER_BUFFER;
	if ((*err = kioctl(KBASE_IOCTL_MEM_IMPORT, &mi)))
		return 0;
	if (!(mi.out.flags & BASE_MEM_NEED_MMAP)) {
		struct kbase_ioctl_mem_free mf = { mi.out.gpu_va };
		(void)kioctl(KBASE_IOCTL_MEM_FREE, &mf);
		*err = -EINVAL;
		return 0;
	}
	void *k = mmap(nullptr, mi.out.va_pages * PAGE, PROT_NONE, MAP_SHARED, kfd, (off_t)mi.out.gpu_va);
	if (k == MAP_FAILED) {
		struct kbase_ioctl_mem_free mf = { mi.out.gpu_va };
		*err = -errno;
		(void)kioctl(KBASE_IOCTL_MEM_FREE, &mf);
		return 0;
	}
	uint64_t va = (uint64_t)(uintptr_t)k;
	/*
	 * Without the system's coherency kbase pins a user buffer's pages only for a job that names it, from the process
	 * that submits it: a job of kbase's own (SOFT_EXT_RES_MAP) names it, which pins them here and maps it to stay; its
	 * event comes only if it failed. STICKY_RESOURCE_MAP then takes one more reference of the stay (it fails where
	 * there is none), and is not let go: kbase's STICKY_RESOURCE_UNMAP is a forced release that ends the stay too.
	 */
	base_external_resource_list stay = { 1, { { va } } };
	base_jd_atom_v2 a = {};
	a.jc = (uint64_t)(uintptr_t)&stay;
	a.extres_list = (uint64_t)(uintptr_t)&stay.ext_res[0];
	a.nr_extres = 1;
	a.core_req = BASE_JD_REQ_SOFT_EXT_RES_MAP | BASE_JD_REQ_EXTERNAL_RESOURCES | BASE_JD_REQ_EVENT_ONLY_ON_FAILURE;
	a.atom_number = STAY_ATOM;
	struct kbase_ioctl_job_submit js = { (uint64_t)(uintptr_t)&a, 1, sizeof(a) };
	struct kbase_ioctl_sticky_resource_map sm = { 1, (uint64_t)(uintptr_t)&va };
	if ((*err = kioctl(KBASE_IOCTL_JOB_SUBMIT, &js)) == 0)
		*err = kioctl(KBASE_IOCTL_STICKY_RESOURCE_MAP, &sm);
	if (*err) {
		(void)kioctl(KBASE_IOCTL_STICKY_RESOURCE_UNMAP, &sm);
		munmap(k, mi.out.va_pages * PAGE);
		return 0;
	}
	*cookie = k;
	return va;
}

/* ALLOC: kbase's own memory of KIND; its GPU address, or 0 and -errno in *err */
uint64_t
alloc(uint64_t bytes, uint32_t kind, uint64_t initial, memory *m, int *err)
{
	union kbase_ioctl_mem_alloc ma = {};
	uint64_t pages = (bytes + PAGE - 1) / PAGE;

	if (pages == 0 || (kind != GSI_GPU_KBASE_MEM_PRIVATE && kind != GSI_GPU_KBASE_MEM_HEAP && kind != GSI_GPU_KBASE_MEM_CODE)) {
		*err = -EINVAL;
		return 0;
	}
	ma.in.va_pages = ma.in.commit_pages = pages;
	/* (shareable within the GPU, as panfrost maps all its memory: its units see each other's writes) */
	ma.in.flags = BASE_MEM_PROT_GPU_RD | BASE_MEM_COHERENT_LOCAL;
	if (kind == GSI_GPU_KBASE_MEM_HEAP) {
		/* (grows by 2 MB at each fault of the GPU's past what is there) */
		const uint64_t first = initial != 0 ? (initial + PAGE - 1) / PAGE : 512;
		ma.in.commit_pages = first < pages ? first : pages;
		ma.in.extension = 512;
		ma.in.flags |= BASE_MEM_PROT_GPU_WR | BASE_MEM_GROW_ON_GPF | BASE_MEM_SAME_VA;
	} else if (kind == GSI_GPU_KBASE_MEM_CODE) {
		/* (in the EXEC_VA zone, where the GPU may not write; ours to write, not cached) */
		ma.in.flags |= BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_EX;
		if (!exec_zone)
			ma.in.flags |= BASE_MEM_SAME_VA;
	} else {
		/* (a thread's local storage must not cross a line of 4 GB) */
		ma.in.flags |= BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA;
		if (pages <= (1ull << 20))
			ma.in.flags |= BASE_MEM_GPU_VA_SAME_4GB_PAGE;
	}
	if ((*err = kioctl(KBASE_IOCTL_MEM_ALLOC, &ma)))
		return 0;
	const bool same_va = ma.in.flags & BASE_MEM_SAME_VA;
	void *k = mmap(nullptr, pages * PAGE, kind == GSI_GPU_KBASE_MEM_CODE ? PROT_READ | PROT_WRITE : PROT_NONE, MAP_SHARED,
		       kfd, (off_t)ma.out.gpu_va);
	if (k == MAP_FAILED) {
		struct kbase_ioctl_mem_free mf = { ma.out.gpu_va };
		*err = -errno;
		(void)kioctl(KBASE_IOCTL_MEM_FREE, &mf);
		return 0;
	}
	m->bytes = pages * PAGE;
	m->kind = kind;
	m->cpu = kind == GSI_GPU_KBASE_MEM_CODE ? (uint8_t *)k : nullptr;
	m->cookie = k;
	return same_va ? (uint64_t)(uintptr_t)k : ma.out.gpu_va;
}

/* (with the lock) memory of ALLOC's or MAP's off the GPU and given back */
void
let_go(uint64_t gpu, const memory &m)
{
	if (m.kind == 0) {
		/*
		 * (MAP's: off the GPU and its pages let go, then kbase's mapping, which frees the import; then ours.) Letting the
		 * pages go, kbase gives them back as Linux's DMA API has it for a device that does not see the caches
		 * (dma_unmap_page, DMA_BIDIRECTIONAL): their lines are invalidated -- dropped, dirty or not. What a core has
		 * written into them since (a surface the GPU drew in long ago, written by the processor now) would be lost:
		 * written back to memory first.
		 */
		to_memory(m.cpu, m.bytes);
		uint64_t va = gpu;
		struct kbase_ioctl_sticky_resource_map su = { 1, (uint64_t)(uintptr_t)&va };
		int r = kioctl(KBASE_IOCTL_STICKY_RESOURCE_UNMAP, &su);

		if (r)
			say("STICKY_RESOURCE_UNMAP of the pages at %#" PRIx64 ": %s", gpu, strerror(-r));
		munmap(m.cookie, m.bytes);
		munmap(m.cpu, m.bytes);
		page->mapped--;
		page->mapped_bytes -= m.bytes;
		return;
	}
	munmap(m.cookie, m.bytes);
	if ((uint64_t)(uintptr_t)m.cookie != gpu) {
		/* (the exec zone's: freed apart from its mapping) */
		struct kbase_ioctl_mem_free mf = { gpu };
		(void)kioctl(KBASE_IOCTL_MEM_FREE, &mf);
	}
	page->allocated--;
	page->allocated_bytes -= m.bytes;
}

/* (with the lock) what was to go once submission RETIRED was done, gone */
void
free_done(uint32_t retired)
{
	size_t kept = 0;

	for (size_t i = 0; i < to_free.size(); i++) {
		const freeing f = to_free[i];
		auto it = memories.find(f.gpu);

		if ((int32_t)(retired - f.after) >= 0 && it != memories.end()) {
			let_go(it->first, it->second);
			memories.erase(it);
		} else if (it != memories.end()) {
			to_free[kept++] = f;
		}
	}
	to_free.resize(kept);
}

/* ---- the kernel's calls: memory -------------------------------------------------------------------------------- */

int
do_alloc(uint64_t bytes, uint32_t kind, uint64_t initial, uint64_t *gpu)
{
	memory m = {};
	int e;

	*gpu = alloc(bytes, kind, initial, &m, &e);
	if (*gpu == 0)
		return e;
	memories[*gpu] = m;
	page->allocated++;
	page->allocated_bytes += m.bytes;
	return 0;
}

int
do_write(uint64_t gpu, uint64_t offset, const uint8_t *data, uint32_t bytes)
{
	auto it = memories.find(gpu);

	if (it == memories.end() || it->second.kind != GSI_GPU_KBASE_MEM_CODE || offset > it->second.bytes ||
	    bytes > it->second.bytes - offset)
		return -EINVAL;
	memcpy(it->second.cpu + offset, data, bytes);
	__asm__ volatile("dsb sy" ::: "memory");
	return 0;
}

int
do_free(uint64_t gpu, uint32_t after)
{
	auto it = memories.find(gpu);

	if (it == memories.end())
		return -ENOENT;
	for (const freeing &f : to_free)
		if (f.gpu == gpu)
			return -EALREADY;
	to_free.push_back({ gpu, after });
	free_done(page->retired);
	return 0;
}

int
do_map(uint64_t bytes, uint64_t offset, uint32_t flags, uint64_t name, const gsi_gpu_kbase_run *runs, uint32_t n,
       uint64_t *gpu)
{
	auto it = builds.find(name);

	if (bytes == 0 || bytes % PAGE || offset % PAGE)
		return -EINVAL;
	if (offset == 0) {
		if (it != builds.end()) {
			munmap(it->second.reserve, it->second.bytes);
			builds.erase(it);
		}
		void *r = mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (r == MAP_FAILED)
			return -ENOMEM;
		it = builds.emplace(name, building { bytes, 0, (uint8_t *)r }).first;
	}
	if (it == builds.end() || it->second.bytes != bytes || it->second.got != offset)
		return -EINVAL;
	building &b = it->second;
	int e = 0;

	for (uint32_t i = 0; i < n && !e; i++) {
		const gsi_gpu_kbase_run &run = runs[i];

		if (run.phys < ram_phys || run.bytes == 0 || (run.phys | run.bytes) % PAGE || run.phys - ram_phys > ram_bytes ||
		    run.bytes > ram_bytes - (run.phys - ram_phys) || run.bytes > b.bytes - b.got) {
			e = -EINVAL;
			break;
		}
		e = alias(ram + (run.phys - ram_phys), b.reserve + b.got, run.bytes);
		b.got += run.bytes;
	}
	if (!e && (flags & GSI_GPU_KBASE_LAST)) {
		memory m = {};

		if (b.got != b.bytes) {
			e = -EINVAL;
		} else {
			*gpu = import_user(b.reserve, b.bytes, flags & GSI_GPU_KBASE_READ_ONLY, &m.cookie, &e);
			if (*gpu != 0) {
				m.bytes = b.bytes;
				m.kind = 0;
				m.cpu = b.reserve;
				memories[*gpu] = m;
				page->mapped++;
				page->mapped_bytes += m.bytes;
				builds.erase(it);
				return 0;
			}
		}
	}
	if (e) {
		munmap(b.reserve, b.bytes);
		builds.erase(it);
	}
	return e;
}

/* ---- job chains ---------------------------------------------------------------------------------------------- */

/* (with the lock) the region's, ALLOC's code or MAP's memory at the GPU's VA..VA + LEN, where a core reads it */
const uint32_t *
cpu_of(uint64_t va, uint64_t len)
{
	if (va >= region_gpu && va - region_gpu <= region_bytes && len <= region_bytes - (va - region_gpu))
		return (const uint32_t *)(region + (va - region_gpu));
	auto it = memories.upper_bound(va);
	if (it == memories.begin())
		return nullptr;
	--it;
	if (it->second.cpu == nullptr || va - it->first > it->second.bytes || len > it->second.bytes - (va - it->first))
		return nullptr;
	return (const uint32_t *)(it->second.cpu + (va - it->first));
}

const char *
event_name(uint32_t e)
{
	switch (e) {
	case 0x01: return "DONE";
	case 0x02: return "STOPPED";
	case 0x04: return "TERMINATED (the address space faulted)";
	case 0x40: return "JOB_CONFIG_FAULT";
	case 0x41: return "JOB_POWER_FAULT";
	case 0x42: return "JOB_READ_FAULT";
	case 0x43: return "JOB_WRITE_FAULT";
	case 0x44: return "JOB_AFFINITY_FAULT";
	case 0x48: return "JOB_BUS_FAULT";
	case 0x50: return "INSTR_INVALID_PC";
	case 0x51: return "INSTR_INVALID_ENC";
	case 0x58: return "DATA_INVALID_FAULT";
	case 0x59: return "TILE_RANGE_FAULT";
	case 0x5a: return "ADDR_RANGE_FAULT";
	case 0x60: return "OUT_OF_MEMORY";
	case 0x4003: return "JOB_INVALID (kbase's)";
	}
	return (e & 0xc0) == 0xc0 ? "a translation or permission fault" : "?";
}

/* (with the lock) a job chain that ended in a fault: each job's header (status, type, the address it faulted at) */
void
tell_chain(uint64_t jc)
{
	for (int n = 0; jc != 0 && n < 64; n++) {
		const uint32_t *j = cpu_of(jc, 32);

		if (j == nullptr) {
			say("  job at %#" PRIx64 ": not where a core reads it", jc);
			return;
		}
		const uint64_t fault = j[2] | (uint64_t)j[3] << 32, next = j[6] | (uint64_t)j[7] << 32;
		if (j[0] != 1 || n == 0) {
			say("  job %d at %#" PRIx64 ": status %#x, type %u, index %u, deps %#x, fault at %#" PRIx64, n, jc, j[0],
			    (j[4] >> 1) & 0x7f, j[4] >> 16, j[5], fault);
			if (j[0] != 1)
				for (int k = 8; k < 32; k += 8)
					if (const uint32_t *w = cpu_of(jc + 4 * (uint64_t)k, 32))
						say("    job+%d: %08x %08x %08x %08x %08x %08x %08x %08x", k * 4, w[0], w[1], w[2],
						    w[3], w[4], w[5], w[6], w[7]);
		}
		jc = next;
	}
}

/* (with the lock) the submissions whose last chains have ended: retired, and what was to go with them gone */
void
retire()
{
	size_t done = 0;
	uint32_t retired = page->retired;

	while (done < pending.size() && pending[done].last_seq <= done_seq)
		retired = pending[done++].number;
	if (done == 0)
		return;
	pending.erase(pending.begin(), pending.begin() + (ptrdiff_t)done);
	/*
	 * (what was to go with them goes before the kernel is told they are done: it may then give the pages a buffer of the
	 * machine's had to somebody else, which kbase must have let go -- and invalidated in the caches -- by then)
	 */
	free_done(retired);
	__atomic_store_n(&page->retired, retired, __ATOMIC_RELEASE);
}

void *
reader(void *)
{
	base_jd_event_v2 ev[16];

	for (;;) {
		pollfd p[2] = { { kfd, POLLIN, 0 }, { stop_fd, POLLIN, 0 } };

		if (poll(p, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			say("poll of the GPU's events: %s", strerror(errno));
			return nullptr;
		}
		if (p[1].revents)
			return nullptr;
		const ssize_t n = read(kfd, ev, sizeof(ev));
		if (n < (ssize_t)sizeof(ev[0]))
			continue;
		const uint64_t now = now_ns();

		pthread_mutex_lock(&lock);
		for (ssize_t i = 0; i < n / (ssize_t)sizeof(ev[0]); i++) {
			const uint8_t atom = ev[i].atom_number;

			if (atom == STAY_ATOM) {
				say("the job that keeps pages of the machine's on the GPU ended %s (%#x)",
				    event_name(ev[i].event_code), ev[i].event_code);
				continue;
			}
			const uint64_t seq = seq_of_atom[atom];
			if (ev[i].event_code != BASE_JD_EVENT_DONE) {
				/* (the submission it is of: the first pending whose last chain is not before it; else the one
				 * being given, which submit() let the lock go for while it waited for an atom) */
				uint32_t number = giving;
				for (const submission &s : pending) {
					if (s.last_seq >= seq) {
						number = s.number;
						break;
					}
				}
				if (number != 0) {
					const uint32_t at = page->fault_count % GSI_GPU_KBASE_FAULTS;
					page->fault_number[at] = number;
					page->fault_event[at] = ev[i].event_code;
					page->fault_count++;
				}
				page->faults++;
				if (page->faults <= 16) {
					say("job chain %" PRIu64 " (atom %u) ended %s (%#x)", seq, atom, event_name(ev[i].event_code),
					    ev[i].event_code);
					tell_chain(jc_of_atom[atom]);
				}
			}
			/* (the GPU's time on it: from when it was given, or the last end after that, to this end) */
			const uint64_t from = sent_ns_of_atom[atom] > last_end_ns ? sent_ns_of_atom[atom] : last_end_ns;
			page->gpu_nanoseconds += now > from ? now - from : 0;
			page->timed++;
			last_end_ns = now;
			if (seq > done_seq)
				done_seq = seq;
		}
		retire();
		pthread_cond_broadcast(&ended);
		pthread_mutex_unlock(&lock);
	}
}

/* (with the lock) until chain SEQ has ended, at most MS milliseconds: 0 or -ETIMEDOUT */
int
wait_seq(uint64_t seq, unsigned ms)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	t.tv_sec += ms / 1000;
	t.tv_nsec += (long)(ms % 1000) * 1000000;
	if (t.tv_nsec >= 1000000000) {
		t.tv_sec++;
		t.tv_nsec -= 1000000000;
	}
	while (done_seq < seq)
		if (pthread_cond_timedwait(&ended, &lock, &t) == ETIMEDOUT)
			return done_seq < seq ? -ETIMEDOUT : 0;
	return 0;
}

/* (with the lock) submission NUMBER: the chains, in order */
int
submit(uint32_t number, const gsi_gpu_kbase_chain *chains, unsigned n)
{
	int e = 0;

	if (n == 0 || n > GSI_GPU_KBASE_CHAINS)
		return -EINVAL;
	for (unsigned i = 0; i < n; i++)
		if (chains[i].jc == 0 || (chains[i].requirements & ~GSI_GPU_KBASE_FRAGMENT))
			return -EINVAL;
	giving = number;
	for (unsigned i = 0; i < n && !e; i++) {
		const uint64_t seq = sent_seq + 1;

		/* (an atom's number is free again once the chain 255 before it has ended: its event read) */
		if (seq > 255 && (e = wait_seq(seq - 255, 10000))) {
			say("submission %u: atom %u still the GPU's after 10 s", number, (unsigned)((seq - 1) % 255 + 1));
			break;
		}
		const uint8_t atom = (uint8_t)((seq - 1) % 255 + 1);
		base_jd_atom_v2 a = {};
		a.jc = chains[i].jc;
		a.atom_number = atom;
		a.udata.blob[0] = seq;
		a.core_req = (chains[i].requirements & GSI_GPU_KBASE_FRAGMENT) ? BASE_JD_REQ_FS :
			     BASE_JD_REQ_CS | BASE_JD_REQ_T | BASE_JD_REQ_COHERENT_GROUP;
		if (seq - 1 > done_seq) {
			a.pre_dep[0].atom_id = (uint8_t)((seq - 2) % 255 + 1);
			a.pre_dep[0].dependency_type = BASE_JD_DEP_TYPE_ORDER;
		}
		seq_of_atom[atom] = seq;
		jc_of_atom[atom] = chains[i].jc;
		sent_ns_of_atom[atom] = now_ns();
		struct kbase_ioctl_job_submit js = { (uint64_t)(uintptr_t)&a, 1, sizeof(a) };
		if ((e = kioctl(KBASE_IOCTL_JOB_SUBMIT, &js))) {
			say("submission %u: JOB_SUBMIT of chain %u at %#" PRIx64 ": %s", number, i, chains[i].jc, strerror(-e));
			seq_of_atom[atom] = 0;
			break;
		}
		sent_seq = seq;
	}
	/* (what was given ends; what was not counts as ended with the chain before it) */
	pending.push_back({ number, sent_seq });
	giving = 0;
	page->submitted = number;
	retire();
	return e;
}

/* (with the lock) everything given waited for, at most MS milliseconds: 0 or -ETIMEDOUT */
int
drain(unsigned ms)
{
	return wait_seq(sent_seq, ms);
}

/* (with the lock) everything of the kernel's let go */
void
free_all()
{
	for (auto &it : memories)
		let_go(it.first, it.second);
	memories.clear();
	to_free.clear();
	for (auto &it : builds)
		munmap(it.second.reserve, it.second.bytes);
	builds.clear();
}

/* ---- the kernel's calls -------------------------------------------------------------------------------------- */

struct channel_buffer {
	gsi_gpu_msg m;
	uint8_t data[GSI_GPU_STRUCT_MAX];
};

int
serve_call(const gsi_gpu_msg &m, const uint8_t *data, gsi_gpu_msg *out)
{
	uint64_t gpu = 0;
	int e;

	pthread_mutex_lock(&lock);
	switch (m.selector) {
	case GSI_GPU_KBASE_ALLOC:
		e = m.nscalars < 2 ? -EINVAL : do_alloc(m.a[0], (uint32_t)m.a[1], m.nscalars > 2 ? m.a[2] : 0, &gpu);
		if (!e) {
			out->a[0] = gpu;
			out->nscalars = 1;
		}
		break;
	case GSI_GPU_KBASE_WRITE:
		e = m.nscalars < 2 ? -EINVAL : do_write(m.a[0], m.a[1], data, m.bytes);
		break;
	case GSI_GPU_KBASE_FREE:
		e = m.nscalars < 2 ? -EINVAL : do_free(m.a[0], (uint32_t)m.a[1]);
		break;
	case GSI_GPU_KBASE_MAP:
		e = m.nscalars < 4 || m.bytes % sizeof(gsi_gpu_kbase_run) ? -EINVAL :
		    do_map(m.a[0], m.a[1], (uint32_t)m.a[2], m.a[3], (const gsi_gpu_kbase_run *)data,
			   m.bytes / (uint32_t)sizeof(gsi_gpu_kbase_run), &gpu);
		if (!e && (m.a[2] & GSI_GPU_KBASE_LAST)) {
			out->a[0] = gpu;
			out->nscalars = 1;
		}
		break;
	case GSI_GPU_KBASE_SUBMIT:
		e = m.nscalars < 2 || m.a[1] > GSI_GPU_KBASE_CHAINS || m.bytes != m.a[1] * sizeof(gsi_gpu_kbase_chain) ? -EINVAL :
		    submit((uint32_t)m.a[0], (const gsi_gpu_kbase_chain *)data, (unsigned)m.a[1]);
		break;
	case GSI_GPU_KBASE_WAIT: {
		struct timespec t;
		const uint32_t number = (uint32_t)m.a[0];
		const unsigned ms = m.nscalars < 2 || m.a[1] > 60000 ? 60000 : (unsigned)m.a[1];

		clock_gettime(CLOCK_MONOTONIC, &t);
		t.tv_sec += ms / 1000;
		t.tv_nsec += (long)(ms % 1000) * 1000000;
		if (t.tv_nsec >= 1000000000) {
			t.tv_sec++;
			t.tv_nsec -= 1000000000;
		}
		e = 0;
		while (m.nscalars >= 1 && (int32_t)(page->retired - number) < 0)
			if (pthread_cond_timedwait(&ended, &lock, &t) == ETIMEDOUT) {
				e = (int32_t)(page->retired - number) < 0 ? -ETIMEDOUT : 0;
				break;
			}
		if (m.nscalars < 1)
			e = -EINVAL;
		break;
	}
	case GSI_GPU_KBASE_STOP:
		if (drain(1000))
			say("the kernel is going: chains still the GPU's");
		free_all();
		__atomic_store_n(&page->state, (uint32_t)GSI_GPU_KBASE_STOPPED, __ATOMIC_RELEASE);
		say("the kernel is going: everything of its let go");
		e = 0;
		break;
	default:
		e = -ENOSYS;
	}
	if (e && m.selector != GSI_GPU_KBASE_SUBMIT && !(m.selector == GSI_GPU_KBASE_WAIT && e == -ETIMEDOUT))
		say("call %#x (%#" PRIx64 ", %#" PRIx64 "): %s", m.selector, m.a[0], m.a[1], strerror(-e));
	pthread_mutex_unlock(&lock);
	return e;
}

void *
channel_main(void *arg)
{
	const int fd = (int)(intptr_t)arg;
	channel_buffer *b = new channel_buffer;

	for (;;) {
		ssize_t n = recv(fd, b, sizeof(*b), 0);
		gsi_gpu_msg out;

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		memset(&out, 0, sizeof(out));
		out.magic = GSI_GPU_MAGIC;
		out.op = GSI_GPU_RETURN;
		if ((size_t)n < sizeof(gsi_gpu_msg) || b->m.magic != GSI_GPU_MAGIC || b->m.bytes > (size_t)n - sizeof(gsi_gpu_msg)) {
			say("channel %d: a malformed message (%zd bytes)", fd, n);
			out.ret = -EINVAL;
		} else if (b->m.op != GSI_GPU_CALL || b->m.client != 0) {
			out.ret = (int32_t)0xe00002c7;  /* kIOReturnUnsupported: nothing of reims-vgpu's is here */
		} else {
			out.ret = serve_call(b->m, b->data, &out);
		}
		if (send(fd, &out, sizeof(out), MSG_NOSIGNAL) < 0)
			break;
	}
	delete b;
	return nullptr;
}

/* ---- the start's test ---------------------------------------------------------------------------------------- */

/* a chain of COUNT write-value jobs at JOBS (ours, at the GPU's JOBS_GPU), job i writing WORD + i at TARGET + 4 i */
void
write_values(uint32_t *jobs, uint64_t jobs_gpu, uint64_t target, uint32_t word, unsigned count)
{
	memset(jobs, 0, 64 * (size_t)count);
	for (unsigned i = 0; i < count; i++) {
		uint32_t *j = jobs + 16 * i;
		const uint64_t next = i + 1 < count ? jobs_gpu + 64 * (uint64_t)(i + 1) : 0;
		const uint64_t at = target + 4 * (uint64_t)i;

		j[4] = 1u | 2u << 1 | (i + 1) << 16;    /* a 64-bit descriptor, type 2 (write value), index i + 1 */
		j[6] = (uint32_t)next;
		j[7] = (uint32_t)(next >> 32);
		j[8] = (uint32_t)at;
		j[9] = (uint32_t)(at >> 32);
		j[10] = 6;                              /* immediate, 32 bits */
		j[12] = word + i;
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

/*
 * the chain at JC run as a submission of ours, waited for: 0, or -errno. With WATCH, its COUNT words read over and over
 * by this core while the GPU works (into SEEN), as a reader polling memory the GPU writes does: lines of them stay in
 * its cache, from before the GPU wrote, unless dropped after.
 */
int
run_one(uint64_t jc, const volatile uint32_t *watch = nullptr, unsigned count = 0, uint32_t *seen = nullptr)
{
	gsi_gpu_kbase_chain c = { jc, 0, 0 };
	int e;

	pthread_mutex_lock(&lock);
	const uint32_t faults = page->faults;
	const uint32_t number = page->submitted + 1;
	e = submit(number, &c, 1);
	if (!e && watch) {
		pthread_mutex_unlock(&lock);
		const uint64_t until = now_ns() + 2000000000ull;
		while ((int32_t)(page->retired - number) < 0 && now_ns() < until)
			for (unsigned i = 0; i < count; i++)
				*seen |= watch[i];
		pthread_mutex_lock(&lock);
	}
	if (!e)
		e = drain(2000);
	if (!e && page->faults != faults)
		e = -EIO;
	pthread_mutex_unlock(&lock);
	return e;
}

unsigned
count_right(const volatile uint32_t *w, uint32_t word, unsigned count)
{
	unsigned right = 0;

	for (unsigned i = 0; i < count; i++)
		right += w[i] == word + i;
	return right;
}

int
first_test()
{
	const uint64_t window = GSI_GPU_KBASE_PAGE;
	uint32_t *jobs = (uint32_t *)(region + window);
	const uint64_t jobs_gpu = region_gpu + window;
	volatile uint32_t *target = (volatile uint32_t *)(region + window + 0x10000);
	uint64_t began = now_ns();
	unsigned right;
	int e;

	/* the region: the GPU's writes read where every core reads them */
	write_values(jobs, jobs_gpu, region_gpu + window + 0x10000, 0xc0de0000, 64);
	e = run_one(jobs_gpu);
	right = count_right(target, 0xc0de0000, 64);
	say("the start's test: 64 of 64 words written into the region? %u right, %" PRIu64 " us%s%s", right,
	    (now_ns() - began) / 1000, e ? ": " : "", e ? strerror(-e) : "");
	if (e || right != 64)
		return e ? e : -EIO;

	/* kbase's own memory: the GPU writes it (nothing reads it here but the GPU's end) */
	uint64_t priv = 0, heap = 0, code = 0;
	pthread_mutex_lock(&lock);
	e = do_alloc(1 << 20, GSI_GPU_KBASE_MEM_PRIVATE, 0, &priv);
	if (!e)
		e = do_alloc(64 << 20, GSI_GPU_KBASE_MEM_HEAP, 2 << 20, &heap);
	if (!e)
		e = do_alloc(1 << 16, GSI_GPU_KBASE_MEM_CODE, 0, &code);
	if (!e) {
		static const uint8_t nothing[256] = {};
		e = do_write(code, 0, nothing, sizeof(nothing));
	}
	pthread_mutex_unlock(&lock);
	if (!e) {
		write_values(jobs, jobs_gpu, priv + 4096, 0xbeef0000, 16);
		e = run_one(jobs_gpu);
	}
	say("the start's test: kbase's memory (private at %#" PRIx64 ", heap at %#" PRIx64 ", code at %#" PRIx64 ") %s%s",
	    priv, heap, code, e ? "not: " : "written by the GPU", e ? strerror(-e) : "");
	pthread_mutex_lock(&lock);
	for (uint64_t gpu : { priv, heap, code })
		if (gpu != 0)
			(void)do_free(gpu, 0);
	pthread_mutex_unlock(&lock);
	if (e)
		return e;

	/*
	 * MAP's way, over a memfd of our own as the machine's memory is one: its pages made contiguous a second time and
	 * imported. The hazards of a GPU that does not see the cores' caches: the first half of the target written by
	 * this core before (its lines, written back after the GPU's, would be read in place of the GPU's words unless
	 * cleaned before the submission), the second half read by it over and over while the GPU writes (lines it holds
	 * from before the GPU wrote, unless dropped after).
	 */
	const uint64_t size = 0x10000;
	int mfd = (int)syscall(SYS_memfd_create, "darwin-kbase-test", 0);
	if (mfd < 0 || ftruncate(mfd, (off_t)size))
		return -errno;
	uint8_t *own = (uint8_t *)mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	close(mfd);
	if (own == MAP_FAILED)
		return -errno;
	uint8_t *saved_ram = ram;
	const uint64_t saved_phys = ram_phys, saved_bytes = ram_bytes;
	uint64_t mapped = 0;
	uint32_t seen = 0;
	volatile uint32_t *t = (volatile uint32_t *)own;
	const gsi_gpu_kbase_run runs[2] = { { 0x40000000 + 0x8000, 0x8000 }, { 0x40000000, 0x8000 } };

	/* (the memfd's two halves given in the other order, as runs of the machine's pages are: the GPU's first half is
	 * the memfd's second) */
	pthread_mutex_lock(&lock);
	ram = own;
	ram_phys = 0x40000000;
	ram_bytes = size;
	e = do_map(size, 0, 0, 1, runs, 1, &mapped);
	if (!e)
		e = do_map(size, 0x8000, GSI_GPU_KBASE_LAST, 1, runs + 1, 1, &mapped);
	ram = saved_ram;
	ram_phys = saved_phys;
	ram_bytes = saved_bytes;
	pthread_mutex_unlock(&lock);
	if (e) {
		say("the start's test: a memfd's pages not mapped as the machine's are: %s", strerror(-e));
		munmap(own, size);
		return e;
	}
	for (unsigned i = 0; i < 64; i++)
		t[0x2000 + i] = 0x55550000 | i;
	to_memory(own + 0x8000, 256);
	began = now_ns();
	write_values(jobs, jobs_gpu, mapped, 0xfeed0000, 128);
	e = run_one(jobs_gpu, t + 0x2040, 64, &seen);
	to_memory(own, size);   /* (lines a core may have fetched ahead while the GPU wrote) */
	right = count_right(t + 0x2000, 0xfeed0000, 128);
	say("the start's test: %u of 128 words written by the GPU into pages mapped as the machine's are right, %" PRIu64
	    " us (the caches cleaned before, dropped after)%s%s", right, (now_ns() - began) / 1000, e ? ": " : "",
	    e ? strerror(-e) : "");
	if (right != 128)
		say("the start's test: word 0 %#x, word 64 %#x (the half written before %#x, the other read as %#x)", t[0x2000],
		    t[0x2040], 0x55550000u, seen);
	pthread_mutex_lock(&lock);
	(void)do_free(mapped, 0);
	pthread_mutex_unlock(&lock);
	munmap(own, size);
	if (e || right != 128)
		return e ? e : -EIO;

	/*
	 * the round trip: a chain given and waited for, 200 times; then 500 given at once, each its own. (The GPU writes a
	 * job's end into its header -- its status, its first task not done -- so a job is written again for each run, as a
	 * driver writes its descriptors anew.)
	 */
	uint64_t worst = 0;
	began = now_ns();
	for (int i = 0; i < 200 && !e; i++) {
		const uint64_t t0 = now_ns();
		write_values(jobs, jobs_gpu, region_gpu + window + 0x10000, (uint32_t)i, 1);
		e = run_one(jobs_gpu);
		worst = now_ns() - t0 > worst ? now_ns() - t0 : worst;
	}
	right = e ? 0 : count_right(target, 199, 1);
	say("the start's test: 200 chains, each waited for: %s, %" PRIu64 " us each, at worst %" PRIu64 " us", e ?
	    strerror(-e) : right ? "all done" : "the last's word NOT written", (now_ns() - began) / 200000, worst / 1000);
	if (e || !right)
		return e ? e : -EIO;
	began = now_ns();
	for (unsigned i = 0; i < 500; i++)
		write_values(jobs + 16 * i, jobs_gpu + 64 * (uint64_t)i, region_gpu + window + 0x10000 + 4 * (uint64_t)i,
			     0xa0000000 + i, 1);
	pthread_mutex_lock(&lock);
	for (unsigned i = 0; i < 500 && !e; i++) {
		gsi_gpu_kbase_chain c = { jobs_gpu + 64 * (uint64_t)i, 0, 0 };
		e = submit(page->submitted + 1, &c, 1);
	}
	if (!e)
		e = drain(5000);
	pthread_mutex_unlock(&lock);
	right = count_right(target, 0xa0000000, 500);
	say("the start's test: 500 chains at once: %s after %" PRIu64 " us, %u of 500 words right", e ? strerror(-e) :
	    "all done", (now_ns() - began) / 1000, right);
	if (!e && right != 500)
		e = -EIO;
	memset(region + window, 0, 0x10000 + 4096);
	return e;
}

/*
 * The display's memory (gsi_boot.h's struct gsi_display): a dma-buf the display's frames are fetched from, the GPU's
 * for good from here on, at an address of kbase's the page says (the kernel's buffers there are at it).
 */
void
take_scanout(int fd)
{
	const off_t bytes = lseek(fd, 0, SEEK_END);
	void *cookie = nullptr;
	int e = 0;
	const uint64_t gpu = bytes > 0 ? import_dmabuf(fd, (uint64_t)bytes, &cookie, &e) : 0;

	if (gpu == 0) {
		say("the display's memory (%lld bytes) not taken: %s; the window server's frames are copied", (long long)bytes,
		    strerror(e ? -e : EINVAL));
	} else {
		page->scanout_gpu = gpu;
		page->scanout_bytes = (uint64_t)bytes;
		say("the display's memory (%lld KB) the GPU's for good at %#" PRIx64, (long long)bytes >> 10, gpu);
	}
	close(fd);      /* (kbase holds it now) */
}

/* panfrost's GET_PARAM, by its number, as kbase_drm.c answers it */
uint64_t
param(unsigned p)
{
	const uint64_t *r = props;

	switch (p) {
	case 0: return r[KBASE_GPUPROP_RAW_GPU_ID] >> 16;               /* GPU_PROD_ID */
	case 1: return r[KBASE_GPUPROP_RAW_GPU_ID] & 0xffff;            /* GPU_REVISION */
	case 2: return r[KBASE_GPUPROP_RAW_SHADER_PRESENT];
	case 3: return r[KBASE_GPUPROP_RAW_TILER_PRESENT];
	case 4: return r[KBASE_GPUPROP_RAW_L2_PRESENT];
	case 5: return r[KBASE_GPUPROP_RAW_STACK_PRESENT];
	case 6: return r[KBASE_GPUPROP_RAW_AS_PRESENT];
	case 7: return r[KBASE_GPUPROP_RAW_JS_PRESENT];
	case 8: return r[KBASE_GPUPROP_RAW_L2_FEATURES];
	case 9: return r[KBASE_GPUPROP_RAW_CORE_FEATURES];
	case 10: return r[KBASE_GPUPROP_RAW_TILER_FEATURES];
	case 11: return r[KBASE_GPUPROP_RAW_MEM_FEATURES];
	case 12: return r[KBASE_GPUPROP_RAW_MMU_FEATURES];
	case 13: return r[KBASE_GPUPROP_RAW_THREAD_FEATURES];
	case 14: return r[KBASE_GPUPROP_RAW_THREAD_MAX_THREADS];
	case 15: return r[KBASE_GPUPROP_RAW_THREAD_MAX_WORKGROUP_SIZE];
	case 16: return r[KBASE_GPUPROP_RAW_THREAD_MAX_BARRIER_SIZE];
	case 17: return r[KBASE_GPUPROP_RAW_COHERENCY_MODE];
	case 18: case 19: case 20: return r[KBASE_GPUPROP_RAW_TEXTURE_FEATURES_0 + (p - 18)];
	case 21: return r[KBASE_GPUPROP_RAW_TEXTURE_FEATURES_3];
	case 38: return r[KBASE_GPUPROP_COHERENCY_NUM_CORE_GROUPS];
	case 39: return r[KBASE_GPUPROP_RAW_THREAD_TLS_ALLOC];
	case 40: return 0;                                              /* AFBC_FEATURES */
	case 43: return 1u << 1;                                        /* ALLOWED_JM_CTX_PRIORITIES: medium */
	case 44: return 0;                                              /* SELECTED_COHERENCY: none (no memory here asks for it) */
	}
	if (p >= 22 && p <= 37)
		return r[KBASE_GPUPROP_RAW_JS_FEATURES_0 + (p - 22)];
	return 0;
}

/*
 * No Mali of kbase's for the kernel after all, and gpud goes on with another GPU: whatever of it there is let go. Each mapping
 * of kbase's and of the region goes, not only their descriptors: one left would keep kbase's context, or the region's memory --
 * 192 MB that nothing swaps out -- for as long as gpud runs.
 */
void
give_up()
{
	if (reading) {
		const uint64_t one = 1;

		(void)!write(stop_fd, &one, sizeof(one));
		pthread_join(reader_thread, nullptr);
		reading = false;
	}
	if (stop_fd >= 0)
		close(stop_fd);
	if (page != nullptr) {
		pthread_mutex_lock(&lock);
		free_all();
		pthread_mutex_unlock(&lock);
	}
	page = nullptr;
	if (region != nullptr)
		munmap(region, region_bytes);
	region = nullptr;
	if (region_cookie != nullptr)
		munmap(region_cookie, region_bytes);
	region_cookie = nullptr;
	if (region_fd >= 0)
		close(region_fd);
	if (tracking != MAP_FAILED)
		munmap(tracking, PAGE);
	tracking = MAP_FAILED;
	if (kfd >= 0)
		close(kfd);
	stop_fd = region_fd = kfd = -1;
}

} // namespace

/*
 * DARWIN_GPU=mali (gpud.cpp's main()): the GPU kbase's, the region made, the start's test passed, the channels served.
 * The region's descriptor (GSI_FD_GPU's, for the hello), or -1: then no Mali of kbase's is to be had, and gpud goes on
 * as if it had not been asked (reims-vgpu's device over Vulkan). DARWIN_KBASE_REGION_MB: the region's size.
 */
int
kbase_start(void *ram_map, uint64_t phys, uint64_t bytes, int channels, int scan_fd, uint64_t *region_size)
{
	const char *from = "";
	uint64_t mb = REGION_DEFAULT_MB;
	int e;

	ram = (uint8_t *)ram_map;
	ram_phys = phys;
	ram_bytes = bytes;
	if (const char *s = getenv("DARWIN_KBASE_REGION_MB"))
		mb = strtoull(s, nullptr, 0);
	region_bytes = ((mb << 20) + (2 << 20) - 1) & ~(uint64_t)((2 << 20) - 1);
	if (region_bytes < (4 << 20) || region_bytes > GSI_GPU_REGION_MAX) {
		say("the region of %" PRIu64 " MB is not to be had (4 MB to %llu MB)", mb, GSI_GPU_REGION_MAX >> 20);
		return -1;
	}
	if (open_gpu()) {
		give_up();
		return -1;
	}
	region_fd = make_region(region_bytes, &from);
	if (region_fd < 0) {
		say("the region (%" PRIu64 " MB) not made: %s", region_bytes >> 20, strerror(-region_fd));
		give_up();
		return -1;
	}
	void *own = mmap(nullptr, region_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, region_fd, 0);
	if (own != MAP_FAILED)
		region = (uint8_t *)own;
	region_gpu = own != MAP_FAILED ? import_dmabuf(region_fd, region_bytes, &region_cookie, &e) : 0;
	if (own == MAP_FAILED || region_gpu == 0) {
		say("the region (%" PRIu64 " MB of %s) not the GPU's: %s", region_bytes >> 20, from,
		    own == MAP_FAILED ? strerror(errno) : strerror(-e));
		give_up();
		return -1;
	}
	page = (volatile gsi_gpu_kbase_page *)region;
	memset((void *)page, 0, GSI_GPU_KBASE_PAGE);
	page->magic = GSI_GPU_KBASE_MAGIC;
	page->version = GSI_GPU_KBASE_VERSION;
	page->pid = (uint32_t)getpid();
	page->coherent = 0;
	page->region_gpu = region_gpu;
	page->region_bytes = region_bytes;
	page->window = GSI_GPU_KBASE_PAGE;
	page->kbase_major = kbase_major;
	page->kbase_minor = kbase_minor;
	for (unsigned p = 0; p < GSI_GPU_KBASE_PARAMS; p++)
		page->param[p] = param(p);
	const uint64_t id = props[KBASE_GPUPROP_RAW_GPU_ID];
	const char *model = model_name((uint32_t)(id >> 16));
	char name[32];
	const int cores = __builtin_popcountll(props[KBASE_GPUPROP_RAW_SHADER_PRESENT]);
	if (model != nullptr)
		snprintf(name, sizeof(name), "Mali-%s MP%d", model, cores);
	else
		snprintf(name, sizeof(name), "Mali %#x MP%d", (unsigned)(id >> 16), cores);
	memcpy((void *)page->name, name, sizeof(name));

	pthread_condattr_t ca;
	pthread_condattr_init(&ca);
	pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
	pthread_cond_init(&ended, &ca);
	stop_fd = eventfd(0, EFD_CLOEXEC);
	reading = pthread_create(&reader_thread, nullptr, reader, nullptr) == 0;

	say("%s (GPU_ID %#" PRIx64 ", cores %#" PRIx64 ") through kbase %u.%u: the region %" PRIu64 " MB of %s at the GPU's "
	    "%#" PRIx64, name, id, props[KBASE_GPUPROP_RAW_SHADER_PRESENT], kbase_major, kbase_minor,
	    region_bytes >> 20, from, region_gpu);
	if ((e = first_test())) {
		say("the start's test failed (%s): no Mali of kbase's for the kernel", strerror(-e));
		give_up();
		return -1;
	}
	/* (the kernel's submissions are numbered from 1: the test's forgotten, none of them pending now) */
	page->submitted = page->retired = 0;
	page->faults = 0;
	page->fault_count = 0;
	page->gpu_nanoseconds = 0;
	page->timed = 0;
	if (scan_fd >= 0)
		take_scanout(scan_fd);
	page->state = GSI_GPU_KBASE_READY;
	for (int i = 0; i < channels; i++) {
		pthread_attr_t attr;
		pthread_t t;
		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, 256 * 1024);
		pthread_create(&t, &attr, channel_main, (void *)(intptr_t)(GSI_GPU_GPUD_CHANNEL_FD + i));
		pthread_attr_destroy(&attr);
	}
	*region_size = region_bytes;
	return region_fd;
}

/* the launcher is gone: what is pending waited for, everything let go */
void
kbase_end()
{
	if (page == nullptr)
		return;
	pthread_mutex_lock(&lock);
	(void)drain(1000);
	free_all();
	pthread_mutex_unlock(&lock);
}

/*
 * Darwin arch/um: which memory a phone's kbase Mali takes without a copy, and what its GPU's writes there show the
 * processors. Run as root on a phone with /dev/mali0 (a job manager kbase, interface 11):
 *
 *   kbase-probe [-m MB] [SOURCE...]        (no SOURCE: every one the phone has)
 *
 * The sources: each ION heap (ion:NAME, ion:NAME:cached), each dma-buf heap (heap:NAME), udmabuf of a sealed memfd
 * (udmabuf), and the process's own memory (user: kbase's import of a user buffer, pinned by a job of kbase's own that
 * names it, then kept sticky; user:memfd the same of a memfd's shared mapping, as a guest's RAM is; user:nosoft without
 * that job; user:early lets STICKY_RESOURCE_UNMAP go before the GPU's writes, as kbase's unmap is a forced release that
 * ends the soft job's stay too). Each is imported into kbase (UMM for a dma-buf) at one address for the processors and
 * the GPU, mapped on the GPU to stay (STICKY_RESOURCE_MAP; :nosticky leaves that out, which works only where kbase maps
 * a dma-buf at its import), and written by the GPU: a write-value job puts a word at the first, the middle and the last
 * 8 bytes of it (a Bifrost or later Mali its own word, a Midgard zeros, its only immediate). The words are then read
 * through kbase's mapping, through it again after MEM_SYNC's invalidate, and through the source's own mapping (after
 * DMA_BUF_IOCTL_SYNC for a dma-buf). Each source has a kbase context of its own, so a fault (which ends the context)
 * stays its own. Each step's time and kbase's answer are printed; nothing is left behind.
 *
 * Built with the NDK (the GSI's other tools' way):
 *   $NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/clang --target=aarch64-linux-android30 -O2 -static \
 *       -I arch/um/gpud/kbase arch/um/gpud/kbase/kbase_probe.c -o kbase-probe
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "mali_kbase_uapi.h"

/* --- the dma-buf sources' interfaces (upstream Linux's uapi) ------------------------------------------------------ */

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
#define ION_FLAG_CACHED         1

/* dma-buf heaps, Linux 5.6 on (include/uapi/linux/dma-heap.h) */
struct dma_heap_allocation_data {
	uint64_t len;
	uint32_t fd, fd_flags;
	uint64_t heap_flags;
};
#define DMA_HEAP_IOCTL_ALLOC    _IOWR('H', 0, struct dma_heap_allocation_data)

/* udmabuf, Linux 4.20 on (include/uapi/linux/udmabuf.h) */
struct udmabuf_create {
	uint32_t memfd, flags;
	uint64_t offset, size;
};
#define UDMABUF_CREATE          _IOW('u', 0x42, struct udmabuf_create)
#define UDMABUF_FLAGS_CLOEXEC   1

/* a dma-buf's CPU access (include/uapi/linux/dma-buf.h) */
struct dma_buf_sync {
	uint64_t flags;
};
#define DMA_BUF_IOCTL_SYNC      _IOW('b', 0, struct dma_buf_sync)
#define DMA_BUF_SYNC_READ       1
#define DMA_BUF_SYNC_WRITE      2
#define DMA_BUF_SYNC_START      0
#define DMA_BUF_SYNC_END        4

#ifndef F_ADD_SEALS
#define F_ADD_SEALS             1033
#define F_SEAL_SHRINK           2
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING       2
#endif

#define PAGE                    4096ULL

static double
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* --- kbase ------------------------------------------------------------------------------------------------------- */

static int kfd = -1;
static bool midgard;            /* whose write-value job writes only zeros */
static uint64_t props[KBASE_GPUPROP_COUNT];
static uint32_t *job;           /* a page of kbase's own memory, uncached on the CPU: the job descriptors */
static uint64_t job_va;
static uint8_t next_atom = 1;

static int
kbase_open(bool say)
{
	kfd = open("/dev/mali0", O_RDWR | O_CLOEXEC);
	if (kfd < 0) {
		printf("/dev/mali0: %s\n", strerror(errno));
		return -1;
	}
	struct kbase_ioctl_version_check vc = { .major = KBASE_UK_MAJOR, .minor = KBASE_UK_MINOR };
	struct kbase_ioctl_set_flags sf = { 0 };
	if (ioctl(kfd, KBASE_IOCTL_VERSION_CHECK, &vc) < 0 || vc.major != KBASE_UK_MAJOR) {
		printf("kbase's interface %u.%u: not a job manager's 11.x\n", vc.major, vc.minor);
		return -1;
	}
	if (ioctl(kfd, KBASE_IOCTL_SET_FLAGS, &sf) < 0 ||
	    mmap(NULL, PAGE, PROT_NONE, MAP_SHARED, kfd, (off_t)BASE_MEM_MAP_TRACKING_HANDLE) == MAP_FAILED) {
		printf("kbase's context: %s\n", strerror(errno));
		return -1;
	}
	struct kbase_ioctl_get_gpuprops gp = { 0 };
	const int size = ioctl(kfd, KBASE_IOCTL_GET_GPUPROPS, &gp);
	uint8_t *b = size > 0 ? calloc(1, (size_t)size) : NULL;
	gp.buffer = (uint64_t)(uintptr_t)b;
	gp.size = (uint32_t)size;
	if (b != NULL && ioctl(kfd, KBASE_IOCTL_GET_GPUPROPS, &gp) >= 0) {
		for (int at = 0; at + 4 <= size;) {
			uint32_t key;
			memcpy(&key, b + at, 4);
			at += 4;
			const int len = 1 << (key & 3);
			uint64_t v = 0;
			if (at + len > size) {
				break;
			}
			memcpy(&v, b + at, (size_t)len);
			at += len;
			if ((key >> 2) < KBASE_GPUPROP_COUNT) {
				props[key >> 2] = v;
			}
		}
	}
	free(b);
	const uint64_t id = props[KBASE_GPUPROP_RAW_GPU_ID];
	midgard = (id >> 16 & 0xffff) == 0x6956 || (id >> 28 & 0xf) < 6;
	if (say) {
		printf("kbase %u.%u, GPU_ID 0x%" PRIx64 " (%s), coherency mode %" PRIu64 "\n", vc.major, vc.minor, id,
		    midgard ? "Midgard" : "Bifrost or later", props[KBASE_GPUPROP_RAW_COHERENCY_MODE]);
	}

	union kbase_ioctl_mem_alloc ma = { 0 };
	ma.in.va_pages = ma.in.commit_pages = 1;
	ma.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR |
	    BASE_MEM_SAME_VA | BASE_MEM_COHERENT_LOCAL;
	if (ioctl(kfd, KBASE_IOCTL_MEM_ALLOC, &ma) < 0) {
		printf("MEM_ALLOC of the jobs' page: %s\n", strerror(errno));
		return -1;
	}
	job = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, kfd, (off_t)ma.out.gpu_va);
	if (job == MAP_FAILED) {
		printf("mmap of the jobs' page: %s\n", strerror(errno));
		return -1;
	}
	job_va = (uint64_t)(uintptr_t)job;
	return 0;
}

/* the context's end: kbase frees what it holds */
static void
kbase_close(void)
{
	if (job != NULL && job != MAP_FAILED) {
		munmap(job, PAGE);
	}
	job = NULL;
	close(kfd);
	kfd = -1;
}

static const char *
event_name(uint32_t e)
{
	switch (e) {
	case 0x01: return "DONE";
	case 0x04: return "TERMINATED (the address space faulted)";
	case 0x40: return "JOB_CONFIG_FAULT";
	case 0x41: return "JOB_POWER_FAULT";
	case 0x42: return "JOB_READ_FAULT";
	case 0x43: return "JOB_WRITE_FAULT";
	case 0x48: return "JOB_BUS_FAULT";
	case 0x58: return "DATA_INVALID_FAULT";
	case 0x59: return "TILE_RANGE_FAULT";
	case 0x60: return "OUT_OF_MEMORY";
	}
	return (e & 0xc0) == 0xc0 ? "a translation or permission fault" : "?";
}

/* submits atom a; its event's code (0: none within 2 s) */
static uint32_t
run(struct base_jd_atom_v2 *a)
{
	a->atom_number = next_atom;
	next_atom = next_atom == 255 ? 1 : next_atom + 1;
	struct kbase_ioctl_job_submit js = { .addr = (uint64_t)(uintptr_t)a, .nr_atoms = 1, .stride = sizeof(*a) };
	if (ioctl(kfd, KBASE_IOCTL_JOB_SUBMIT, &js) < 0) {
		printf("    JOB_SUBMIT: %s\n", strerror(errno));
		return 0;
	}
	for (;;) {
		struct pollfd p = { .fd = kfd, .events = POLLIN };
		if (poll(&p, 1, 2000) <= 0) {
			return 0;
		}
		struct base_jd_event_v2 ev;
		if (read(kfd, &ev, sizeof(ev)) != (ssize_t)sizeof(ev)) {
			return 0;
		}
		if (ev.atom_number == a->atom_number) {
			return ev.event_code;
		}
	}
}

/* the GPU writes w at va (a Midgard: 8 zero bytes): a write-value job; its event */
static uint32_t
gpu_write(uint64_t va, uint32_t w)
{
	memset(job, 0, 128);
	job[4] = 1u | 2u << 1 | 1u << 16;       /* 64-bit descriptor, type 2 (write value), index 1 */
	job[8] = (uint32_t)va;
	job[9] = (uint32_t)(va >> 32);
	job[10] = midgard ? 3 : 6;              /* zero, immediate 32 */
	job[12] = w;
	__sync_synchronize();
	struct base_jd_atom_v2 a = { .jc = job_va, .core_req = BASE_JD_REQ_CS | BASE_JD_REQ_COHERENT_GROUP };
	const uint32_t e = run(&a);
	if (e != 1) {
		printf("    the job ended %s (0x%x), its status 0x%x\n", e ? event_name(e) : "not at all in 2 s", e, job[0]);
	}
	return e;
}

/* --- the sources -------------------------------------------------------------------------------------------------- */

struct source {
	int fd;                 /* the dma-buf (-1: the process's own memory) */
	uint8_t *own;           /* the source's own mapping of it */
	uint64_t size;
	bool user, nosoft, nosticky, early;
};

static int
memfd_sealed(uint64_t size)
{
	const int fd = (int)syscall(SYS_memfd_create, "kbase-probe", MFD_ALLOW_SEALING);
	if (fd < 0 || ftruncate(fd, (off_t)size) < 0 || fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) < 0) {
		return -1;
	}
	return fd;
}

/* the source made: its dma-buf (or memory), mapped by itself */
static bool
make(struct source *s, const char *what, uint64_t size)
{
	memset(s, 0, sizeof(*s));
	s->size = size;
	s->fd = -1;
	const double t = now_ms();
	char name[64];
	if (strncmp(what, "user", 4) == 0) {
		s->user = true;
		s->nosoft = strstr(what, ":nosoft") != NULL;
		/* (:memfd a shared mapping of a memfd's pages, as a guest's RAM is in darwin-gpud) */
		const int m = strstr(what, ":memfd") != NULL ? memfd_sealed(size) : -1;
		s->own = strstr(what, ":memfd") != NULL ?
		    (m < 0 ? MAP_FAILED : mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, m, 0)) :
		    mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
		if (m >= 0) {
			close(m);
		}
		if (s->own == MAP_FAILED) {
			printf("  %s: mmap: %s\n", what, strerror(errno));
			return false;
		}
	} else if (strncmp(what, "udmabuf", 7) == 0) {
		const int u = open("/dev/udmabuf", O_RDWR | O_CLOEXEC), m = memfd_sealed(size);
		struct udmabuf_create c = { .memfd = (uint32_t)m, .flags = UDMABUF_FLAGS_CLOEXEC, .size = size };
		s->fd = u >= 0 && m >= 0 ? ioctl(u, UDMABUF_CREATE, &c) : -1;
		if (s->fd < 0) {
			printf("  %s: %s\n", what, u < 0 ? "no /dev/udmabuf" : strerror(errno));
		}
		close(u);
		close(m);
	} else if (sscanf(what, "heap:%63s", name) == 1) {
		char path[128];
		snprintf(path, sizeof(path), "/dev/dma_heap/%s", name);
		const int h = open(path, O_RDONLY | O_CLOEXEC);
		struct dma_heap_allocation_data d = { .len = size, .fd_flags = O_RDWR | O_CLOEXEC };
		s->fd = h >= 0 && ioctl(h, DMA_HEAP_IOCTL_ALLOC, &d) == 0 ? (int)d.fd : -1;
		if (s->fd < 0) {
			printf("  %s: %s\n", what, strerror(errno));
		}
		close(h);
	} else if (strncmp(what, "ion:", 4) == 0) {
		char heap[33] = { 0 };
		const bool cached = strstr(what, ":cached") != NULL;
		sscanf(what + 4, "%32[^:]", heap);
		const int ion = open("/dev/ion", O_RDONLY | O_CLOEXEC);
		struct ion_heap_data hd[32];
		struct ion_heap_query q = { .cnt = 32, .heaps = (uint64_t)(uintptr_t)hd };
		int id = -1;
		if (ion >= 0 && ioctl(ion, ION_IOC_HEAP_QUERY, &q) == 0) {
			for (uint32_t i = 0; i < q.cnt; i++) {
				if (strncmp(hd[i].name, heap, sizeof(hd[i].name)) == 0) {
					id = (int)hd[i].heap_id;
				}
			}
		}
		struct ion_allocation_data a = { .len = size, .heap_id_mask = 1u << (id & 31),
		    .flags = cached ? ION_FLAG_CACHED : 0 };
		s->fd = id >= 0 && ioctl(ion, ION_IOC_ALLOC, &a) == 0 ? (int)a.fd : -1;
		if (s->fd < 0) {
			printf("  %s: %s\n", what, id < 0 ? "no such heap" : strerror(errno));
		}
		close(ion);
	} else {
		printf("  %s: not a source\n", what);
		return false;
	}
	if (!s->user) {
		if (s->fd < 0) {
			return false;
		}
		s->own = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, s->fd, 0);
		if (s->own == MAP_FAILED) {
			printf("  %s: its own mmap: %s\n", what, strerror(errno));
			close(s->fd);
			return false;
		}
	}
	s->nosticky = strstr(what, ":nosticky") != NULL;
	s->early = strstr(what, ":early") != NULL;
	memset(s->own, 0x5a, size);
	printf("  %s: %" PRIu64 " KB made in %.2f ms\n", what, size >> 10, now_ms() - t);
	return true;
}

static void
dmabuf_sync(const struct source *s, uint64_t flags)
{
	struct dma_buf_sync d = { .flags = flags };
	if (s->fd >= 0 && ioctl(s->fd, DMA_BUF_IOCTL_SYNC, &d) < 0) {
		printf("    DMA_BUF_IOCTL_SYNC 0x%" PRIx64 ": %s\n", flags, strerror(errno));
	}
}

/* the GPU's three places in size bytes */
static uint64_t
place(uint64_t size, int i)
{
	return i == 0 ? 0 : i == 1 ? size / 2 : size - 8;
}

/* the word the GPU writes at place i */
static uint32_t
word(int i)
{
	return midgard ? 0 : 0xc0ffee00u + (uint32_t)i;
}

/* the words at the three places through p: which were the GPU's */
static void
seen(const char *through, const volatile uint32_t *p, uint64_t size)
{
	int n = 0;
	printf("    %s:", through);
	for (int i = 0; i < 3; i++) {
		const uint32_t v = p[place(size, i) / 4];
		n += v == word(i);
		printf(" %08x", v);
	}
	printf(" -- %s\n", n == 3 ? "all the GPU's" : n == 0 ? "none of the GPU's" : "some of the GPU's");
}

static void
probe(const char *what, uint64_t size)
{
	struct source s;
	if (kbase_open(false) != 0) {
		return;
	}
	if (!make(&s, what, size)) {
		kbase_close();
		return;
	}
	union kbase_ioctl_mem_import mi = { 0 };
	struct base_mem_import_user_buffer ub = { .ptr = (uint64_t)(uintptr_t)s.own, .length = size };
	int fd = s.fd;
	mi.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR |
	    BASE_MEM_COHERENT_LOCAL | (s.user ? BASE_MEM_CACHED_CPU : 0);
	mi.in.phandle = s.user ? (uint64_t)(uintptr_t)&ub : (uint64_t)(uintptr_t)&fd;
	mi.in.type = s.user ? BASE_MEM_IMPORT_TYPE_USER_BUFFER : BASE_MEM_IMPORT_TYPE_UMM;
	double t = now_ms();
	if (ioctl(kfd, KBASE_IOCTL_MEM_IMPORT, &mi) < 0) {
		printf("    MEM_IMPORT: %s\n", strerror(errno));
		goto out;
	}
	printf("    MEM_IMPORT in %.2f ms: flags 0x%" PRIx64 " (%s), %" PRIu64 " pages\n", now_ms() - t, mi.out.flags,
	    (mi.out.flags & BASE_MEM_NEED_MMAP) ? "a cookie" : "an address", mi.out.va_pages);
	const uint64_t len = mi.out.va_pages * PAGE;
	uint64_t va = mi.out.gpu_va;
	uint8_t *k = NULL;
	if (mi.out.flags & BASE_MEM_NEED_MMAP) {
		t = now_ms();
		k = mmap(NULL, len, s.user ? PROT_NONE : PROT_READ | PROT_WRITE, MAP_SHARED, kfd, (off_t)mi.out.gpu_va);
		if (k == MAP_FAILED) {
			struct kbase_ioctl_mem_free mf = { .gpu_addr = mi.out.gpu_va };
			printf("    mmap of the cookie: %s\n", strerror(errno));
			ioctl(kfd, KBASE_IOCTL_MEM_FREE, &mf);
			goto out;
		}
		va = (uint64_t)(uintptr_t)k;
		printf("    mapped at 0x%" PRIx64 " in %.2f ms\n", va, now_ms() - t);
	}
	struct base_external_resource_list list = { .count = 1, .ext_res = { { .ext_resource = va } } };
	if (s.user && !s.nosoft) {
		/* (a job of kbase's that names it: its pages pinned in this process, then kept: sticky) */
		struct base_jd_atom_v2 a = { .jc = (uint64_t)(uintptr_t)&list,
		    .extres_list = (uint64_t)(uintptr_t)&list.ext_res[0], .nr_extres = 1,
		    .core_req = BASE_JD_REQ_SOFT_EXT_RES_MAP | BASE_JD_REQ_EXTERNAL_RESOURCES };
		t = now_ms();
		const uint32_t e = run(&a);
		printf("    kbase's job mapping it to stay: %s (0x%x) in %.2f ms\n", e ? event_name(e) : "no end", e,
		    now_ms() - t);
	}
	struct kbase_ioctl_sticky_resource_map sm = { .count = 1, .address = (uint64_t)(uintptr_t)&va };
	bool sticky = false;
	if (!s.nosticky) {
		t = now_ms();
		sticky = ioctl(kfd, KBASE_IOCTL_STICKY_RESOURCE_MAP, &sm) == 0;
		printf("    STICKY_RESOURCE_MAP: %s in %.2f ms\n", sticky ? "kept" : strerror(errno), now_ms() - t);
		if (sticky && s.early) {
			const int r = ioctl(kfd, KBASE_IOCTL_STICKY_RESOURCE_UNMAP, &sm);
			printf("    STICKY_RESOURCE_UNMAP before the writes: %s\n", r == 0 ? "done" : strerror(errno));
			sticky = false;
		}
	}
	t = now_ms();
	bool wrote = true;
	for (int i = 0; i < 3 && wrote; i++) {
		wrote = gpu_write(va + place(size, i), word(i)) == 1;
	}
	printf("    the GPU's three writes: %s in %.2f ms\n", wrote ? "done" : "failed", now_ms() - t);
	if (wrote) {
		if (k != NULL && !s.user) {
			seen("kbase's mapping", (const volatile uint32_t *)k, size);
		} else {
			seen("its own mapping", (const volatile uint32_t *)s.own, size);
		}
		struct kbase_ioctl_mem_sync ms = { .handle = va, .user_addr = s.user ? (uint64_t)(uintptr_t)s.own : va,
		    .size = size, .type = BASE_SYNCSET_OP_CSYNC };
		t = now_ms();
		const int r = ioctl(kfd, KBASE_IOCTL_MEM_SYNC, &ms);
		printf("    MEM_SYNC (invalidate): %s in %.2f ms\n", r == 0 ? "done" : strerror(errno), now_ms() - t);
		if (k != NULL && !s.user) {
			seen("kbase's mapping, after it", (const volatile uint32_t *)k, size);
		}
		seen("its own mapping, after it", (const volatile uint32_t *)s.own, size);
		if (s.fd >= 0) {
			t = now_ms();
			dmabuf_sync(&s, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
			printf("    DMA_BUF_IOCTL_SYNC (start of a read) in %.2f ms\n", now_ms() - t);
			seen("its own mapping, after that", (const volatile uint32_t *)s.own, size);
			dmabuf_sync(&s, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
		}
	}
	if (sticky) {
		ioctl(kfd, KBASE_IOCTL_STICKY_RESOURCE_UNMAP, &sm);
	}
	if (s.user && !s.nosoft) {
		struct base_jd_atom_v2 a = { .jc = (uint64_t)(uintptr_t)&list, .core_req = BASE_JD_REQ_SOFT_EXT_RES_UNMAP };
		(void)run(&a);
	}
	if (k != NULL) {
		munmap(k, len);
	} else {
		struct kbase_ioctl_mem_free mf = { .gpu_addr = va };
		ioctl(kfd, KBASE_IOCTL_MEM_FREE, &mf);
	}
out:
	munmap(s.own, size);
	if (s.fd >= 0) {
		close(s.fd);
	}
	kbase_close();
}

/* every source the phone has: ION's heaps (each uncached and cached), the dma-buf heaps, udmabuf, the process's */
static int
sources(char list[][64], int most)
{
	int n = 0;
	const int ion = open("/dev/ion", O_RDONLY | O_CLOEXEC);
	struct ion_heap_data hd[32];
	struct ion_heap_query q = { .cnt = 32, .heaps = (uint64_t)(uintptr_t)hd };
	if (ion >= 0 && ioctl(ion, ION_IOC_HEAP_QUERY, &q) == 0) {
		for (uint32_t i = 0; i < q.cnt && n + 2 <= most; i++) {
			printf("ION heap %u: %.32s, type %u\n", hd[i].heap_id, hd[i].name, hd[i].type);
			snprintf(list[n++], 64, "ion:%.32s", hd[i].name);
			snprintf(list[n++], 64, "ion:%.32s:cached", hd[i].name);
		}
	}
	if (ion >= 0) {
		close(ion);
	}
	DIR *d = opendir("/dev/dma_heap");
	for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL && n < most;) {
		if (e->d_name[0] != '.') {
			snprintf(list[n++], 64, "heap:%.58s", e->d_name);
		}
	}
	if (d != NULL) {
		closedir(d);
	}
	if (access("/dev/udmabuf", F_OK) == 0 && n < most) {
		snprintf(list[n++], 64, "udmabuf");
	}
	if (n + 4 <= most) {
		snprintf(list[n++], 64, "user");
		snprintf(list[n++], 64, "user:memfd");
		snprintf(list[n++], 64, "user:nosoft");
		snprintf(list[n++], 64, "user:early");
	}
	return n;
}

int
main(int argc, char **argv)
{
	uint64_t mb = 8;
	int first = 1;
	if (argc > 2 && strcmp(argv[1], "-m") == 0) {
		mb = strtoull(argv[2], NULL, 0);
		first = 3;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (kbase_open(true) != 0) {
		return 1;
	}
	kbase_close();
	char list[80][64];
	int n = 0;
	for (int i = first; i < argc && n < 80; i++) {
		snprintf(list[n++], 64, "%s", argv[i]);
	}
	if (n == 0) {
		n = sources(list, 80);
	}
	for (int i = 0; i < n; i++) {
		probe(list[i], mb << 20);
	}
	return 0;
}

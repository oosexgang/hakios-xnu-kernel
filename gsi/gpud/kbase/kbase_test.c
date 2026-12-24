/*
 * Darwin arch/um: kbase_drm.c's tests on the host (test.sh), over a kbase of their own: /dev/mali0 opened here is a
 * pipe whose ioctls this file answers as kbase's uapi says (mali_kbase_uapi.h), and whose events are written into it
 * as kbase writes a job's end. The shim's __real_ calls are this file's, so it is called as the driver calls it, through
 * its __wrap_ functions, with no linker between.
 *
 * kbase's own behaviour it stands in for, read from Arm's sources (r36p0, as Google publishes them for its phones):
 *   - MEM_ALLOC with SAME_VA, and MEM_IMPORT of a dma-buf (UMM) in a 64-bit process, answer a cookie: mapping its
 *     offset puts the memory there, at the same address for the GPU, and unmapping it frees it
 *     (kbase_mem_from_umm: SAME_VA ignored, NEED_MMAP and CACHED_CPU set);
 *   - an import's CPU mapping is the dma-buf's pages (dma_buf_mmap; here the memfd standing in for one, mapped);
 *   - STICKY_RESOURCE_MAP takes the import's GPU mapping until STICKY_RESOURCE_UNMAP; freeing it meanwhile is the
 *     shim's error, counted here. STICKY_RESOURCE_UNMAP is a forced release: one ends every reference
 *     (kbase_api_sticky_resource_unmap calls kbase_sticky_resource_release_force);
 *   - a user buffer's import (USER_BUFFER) is a cookie too, its pages pinned only by a job that names it among its
 *     external resources, from the process (kbase_jd_pre_external_resources), and let go when no mapping uses them;
 *     a sticky map of it finds its pages or fails (kbase_map_external_resource with no mm: nents 0 fails), and so
 *     does SOFT_EXT_RES_MAP's, which runs as it is submitted, after its own external resources are pinned; its
 *     event comes only where it failed under EVENT_ONLY_ON_FAILURE;
 *   - JOB_SUBMIT's atom ends with an event read from the file (held here until released, to free objects late).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "drm-uapi/drm.h"
#include "drm-uapi/panfrost_drm.h"
#include "darwin_panfrost.h"
#include "mali_kbase_uapi.h"
#include <xf86drm.h>

/* the shim's */
int __wrap_open(const char *path, int flags, ...);
int __wrap_close(int fd);
int __wrap_ioctl(int fd, int req, ...);
void *__wrap_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off);
int __wrap_munmap(void *addr, size_t len);

static int failures;
#define CHECK(c, ...)                                                                   \
	do {                                                                            \
		if (!(c)) {                                                             \
			failures++;                                                     \
			fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #c);   \
			fprintf(stderr, __VA_ARGS__);                                   \
			fputc('\n', stderr);                                            \
		}                                                                       \
	} while (0)

/* --- the stand-in kbase ----------------------------------------------------------------------------------------- */

#define FAKE_FDS 4096
#define REGIONS 256

struct region {
	bool used, import, mapped;
	bool user, pinned;      /* a user buffer's import; its pages pinned */
	int uses;               /* a user buffer's: the GPU mappings of it (sticky stays and jobs' own) */
	int stay;               /* a user buffer's sticky references (0: none) */
	uint64_t cookie;        /* the mmap offset that maps it (0: mapped already, at gpu_va) */
	uint64_t gpu_va;        /* once mapped: its address */
	uint64_t size;
	int dmabuf;             /* an import's: a copy of the fd it was given */
	int sticky;
};

static struct {
	bool fake[FAKE_FDS];    /* an fd of /dev/mali0 */
	int events;             /* the pipe's write end */
	struct region r[REGIONS];
	uint64_t cookies;       /* the cookie numbers in use */
	uint64_t next_exec;
	/* what the tests look at, and what they make fail */
	int imports, sticky_maps, sticky_unmaps, freed_while_sticky, syncs, mem_frees;
	uint64_t last_sync_handle, last_import_flags;
	int user_imports, stays_failed;
	bool refuse_import, refuse_sticky, refuse_stay, hold_events;
	struct base_jd_event_v2 held[64];
	int nheld;
} k;

static struct region *
region_at(uint64_t va)
{
	for (int i = 0; i < REGIONS; i++) {
		if (k.r[i].used && k.r[i].mapped && k.r[i].gpu_va == va) {
			return &k.r[i];
		}
	}
	return NULL;
}

static struct region *
region_new(uint64_t size)
{
	for (int i = 0; i < REGIONS; i++) {
		if (!k.r[i].used) {
			k.r[i] = (struct region){ .used = true, .size = size, .dmabuf = -1 };
			return &k.r[i];
		}
	}
	return NULL;
}

static uint64_t
cookie_new(void)
{
	for (int i = 0; i < 64; i++) {
		if (!(k.cookies & (1ULL << i))) {
			k.cookies |= 1ULL << i;
			return BASE_MEM_COOKIE_BASE + (uint64_t)i * 4096;
		}
	}
	return 0;
}

static void
region_free(struct region *r)
{
	if ((r->import && r->sticky > 0) || (r->user && r->stay > 0)) {
		k.freed_while_sticky++;
	}
	if (r->dmabuf >= 0) {
		close(r->dmabuf);
	}
	r->used = false;
}

/* a user buffer's sticky reference: one more where it has one, else a mapping of its pages, which must be pinned
 * (kbase_sticky_resource_acquire, kbase_map_external_resource with no mm) */
static bool
stay_acquire(struct region *r)
{
	if (r->stay > 0) {
		r->stay++;
		return true;
	}
	if (!r->pinned) {
		return false;
	}
	r->stay = 1;
	r->uses++;
	return true;
}

/* a user buffer's stay ended, every reference at once (kbase_sticky_resource_release_force) */
static bool
stay_release(struct region *r)
{
	if (r->stay == 0) {
		return false;
	}
	r->stay = 0;
	if (--r->uses == 0) {
		r->pinned = false;
	}
	return true;
}

static void
event(uint8_t atom, uint32_t code)
{
	struct base_jd_event_v2 ev = { .event_code = code, .atom_number = atom };
	if (k.hold_events && k.nheld < 64) {
		k.held[k.nheld++] = ev;
		return;
	}
	(void)!write(k.events, &ev, sizeof(ev));
}

static void
release_events(void)
{
	k.hold_events = false;
	for (int i = 0; i < k.nheld; i++) {
		(void)!write(k.events, &k.held[i], sizeof(k.held[i]));
	}
	k.nheld = 0;
}

/* the first event held, given; the rest still held */
static void
release_one_event(void)
{
	if (k.nheld == 0) {
		return;
	}
	(void)!write(k.events, &k.held[0], sizeof(k.held[0]));
	memmove(k.held, k.held + 1, (size_t)(k.nheld - 1) * sizeof(k.held[0]));
	k.nheld--;
}

static void
prop(uint8_t **p, uint32_t id, uint64_t v)
{
	const uint32_t key = id << 2 | 3;       /* (8 bytes) */
	memcpy(*p, &key, 4);
	memcpy(*p + 4, &v, 8);
	*p += 12;
}

static int
fake_ioctl(unsigned req, void *arg)
{
	switch (req) {
	case KBASE_IOCTL_VERSION_CHECK: {
		struct kbase_ioctl_version_check *v = arg;
		v->major = 11;
		v->minor = 35;
		return 0;
	}
	case KBASE_IOCTL_SET_FLAGS:
	case KBASE_IOCTL_MEM_EXEC_INIT:
		return 0;
	case KBASE_IOCTL_GET_GPUPROPS: {
		struct kbase_ioctl_get_gpuprops *g = arg;
		const int size = 3 * 12;
		if (g->size == 0) {
			return size;
		}
		uint8_t *p = (uint8_t *)(uintptr_t)g->buffer;
		prop(&p, KBASE_GPUPROP_PRODUCT_ID, 0x6221);
		prop(&p, KBASE_GPUPROP_RAW_GPU_ID, 0x62210000);
		prop(&p, KBASE_GPUPROP_RAW_SHADER_PRESENT, 0x7);
		return size;
	}
	case KBASE_IOCTL_MEM_ALLOC: {
		union kbase_ioctl_mem_alloc *a = arg;
		struct region *r = region_new(a->in.va_pages * 4096);
		const bool same_va = a->in.flags & BASE_MEM_SAME_VA;
		a->out.flags = a->in.flags;
		if (same_va) {
			r->cookie = cookie_new();
			a->out.gpu_va = r->cookie;
		} else {
			/* (the exec zone's: an address of its own, mapped at it) */
			r->gpu_va = k.next_exec += 1ULL << 32;
			r->cookie = r->gpu_va;
			a->out.gpu_va = r->gpu_va;
		}
		return 0;
	}
	case KBASE_IOCTL_MEM_IMPORT: {
		union kbase_ioctl_mem_import *m = arg;
		if (!k.refuse_import && m->in.type == BASE_MEM_IMPORT_TYPE_USER_BUFFER) {
			const struct base_mem_import_user_buffer *ub = (const void *)(uintptr_t)m->in.phandle;
			if (ub->length == 0 || (m->in.flags & BASE_MEM_PROT_GPU_EX)) {
				errno = EINVAL;
				return -1;
			}
			k.user_imports++;
			k.last_import_flags = m->in.flags;
			struct region *r = region_new((ub->length + 4095) & ~4095ULL);
			r->user = true;
			r->cookie = cookie_new();
			m->out.flags = (m->in.flags & ~BASE_MEM_SAME_VA) | BASE_MEM_NEED_MMAP;
			m->out.gpu_va = r->cookie;
			m->out.va_pages = r->size / 4096;
			return 0;
		}
		if (k.refuse_import || m->in.type != BASE_MEM_IMPORT_TYPE_UMM) {
			errno = EINVAL;
			return -1;
		}
		const int fd = *(const int *)(uintptr_t)m->in.phandle;
		const off_t end = lseek(fd, 0, SEEK_END);
		if (end <= 0) {
			errno = EINVAL;
			return -1;
		}
		k.imports++;
		k.last_import_flags = m->in.flags;
		struct region *r = region_new(((uint64_t)end + 4095) & ~4095ULL);
		r->import = true;
		r->dmabuf = dup(fd);
		r->cookie = cookie_new();
		const uint64_t flags = (m->in.flags & ~BASE_MEM_SAME_VA) | BASE_MEM_NEED_MMAP | BASE_MEM_CACHED_CPU;
		m->out.flags = flags;
		m->out.gpu_va = r->cookie;
		m->out.va_pages = r->size / 4096;
		return 0;
	}
	case KBASE_IOCTL_STICKY_RESOURCE_MAP:
	case KBASE_IOCTL_STICKY_RESOURCE_UNMAP: {
		const struct kbase_ioctl_sticky_resource_map *s = arg;
		const uint64_t *va = (const uint64_t *)(uintptr_t)s->address;
		const bool map = req == KBASE_IOCTL_STICKY_RESOURCE_MAP;
		if (map && k.refuse_sticky) {
			errno = EINVAL;
			return -1;
		}
		for (uint64_t i = 0; i < s->count; i++) {
			struct region *r = region_at(va[i]);
			if (r != NULL && r->user) {
				if (map ? !stay_acquire(r) : !stay_release(r)) {
					errno = EINVAL;
					return -1;
				}
				(*(map ? &k.sticky_maps : &k.sticky_unmaps))++;
				continue;
			}
			if (r == NULL || !r->import || (!map && r->sticky == 0)) {
				errno = EINVAL;
				return -1;
			}
			r->sticky = map ? r->sticky + 1 : 0;
			(*(map ? &k.sticky_maps : &k.sticky_unmaps))++;
		}
		return 0;
	}
	case KBASE_IOCTL_MEM_FREE: {
		const struct kbase_ioctl_mem_free *f = arg;
		k.mem_frees++;
		for (int i = 0; i < REGIONS; i++) {
			struct region *r = &k.r[i];
			if (r->used && ((r->mapped && r->gpu_va == f->gpu_addr) || (!r->mapped && r->cookie == f->gpu_addr))) {
				if (!r->mapped && r->cookie >= BASE_MEM_COOKIE_BASE && r->cookie < BASE_MEM_COOKIE_BASE + 64 * 4096) {
					k.cookies &= ~(1ULL << ((r->cookie - BASE_MEM_COOKIE_BASE) / 4096));
				}
				region_free(r);
				return 0;
			}
		}
		errno = EINVAL;
		return -1;
	}
	case KBASE_IOCTL_MEM_SYNC: {
		const struct kbase_ioctl_mem_sync *s = arg;
		k.syncs++;
		k.last_sync_handle = s->handle;
		if (region_at(s->handle) == NULL) {
			errno = EINVAL;
			return -1;
		}
		return 0;
	}
	case KBASE_IOCTL_JOB_SUBMIT: {
		const struct kbase_ioctl_job_submit *j = arg;
		const struct base_jd_atom_v2 *a = (const void *)(uintptr_t)j->addr;
		const uint32_t soft = a->core_req & ~(BASE_JD_REQ_EXTERNAL_RESOURCES | BASE_JD_REQ_EVENT_ONLY_ON_FAILURE);
		if (soft != BASE_JD_REQ_SOFT_EXT_RES_MAP && soft != BASE_JD_REQ_SOFT_EXT_RES_UNMAP) {
			event(a->atom_number, BASE_JD_EVENT_DONE);
			return 0;
		}
		/* kbase's own job, run as it is submitted: its external resources pinned and mapped for it first, from
		 * this process; the list at jc mapped to stay, or let go; then its own mappings ended */
		const struct base_external_resource *own = (const void *)(uintptr_t)a->extres_list;
		const int nown = (a->core_req & BASE_JD_REQ_EXTERNAL_RESOURCES) ? a->nr_extres : 0;
		for (int i = 0; i < nown; i++) {
			struct region *r = region_at(own[i].ext_resource & ~1ULL);
			if (r != NULL && r->user) {
				r->pinned = true;
				r->uses++;
			}
		}
		const struct base_external_resource_list *list = (const void *)(uintptr_t)a->jc;
		bool ok = !k.refuse_stay;
		for (uint64_t i = 0; ok && i < list->count; i++) {
			struct region *r = region_at(list->ext_res[i].ext_resource & ~1ULL);
			ok = r != NULL && r->user &&
			    (soft == BASE_JD_REQ_SOFT_EXT_RES_MAP ? stay_acquire(r) : stay_release(r));
		}
		for (int i = 0; i < nown; i++) {
			struct region *r = region_at(own[i].ext_resource & ~1ULL);
			if (r != NULL && r->user && --r->uses == 0) {
				r->pinned = false;
			}
		}
		if (!ok) {
			k.stays_failed++;
			event(a->atom_number, BASE_JD_EVENT_JOB_INVALID);
		} else if (!(a->core_req & BASE_JD_REQ_EVENT_ONLY_ON_FAILURE)) {
			event(a->atom_number, BASE_JD_EVENT_DONE);
		}
		return 0;
	}
	}
	errno = ENOTTY;
	return -1;
}

static bool
is_fake(int fd)
{
	return fd >= 0 && fd < FAKE_FDS && k.fake[fd];
}

/* --- the C library's calls, as the shim makes them -------------------------------------------------------------- */

int
__real_open(const char *path, int flags, ...)
{
	mode_t mode = 0;
	if (flags & (O_CREAT | O_TMPFILE)) {
		va_list ap;
		va_start(ap, flags);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
	}
	if (strcmp(path, "/dev/mali0") != 0) {
		return open(path, flags, mode);
	}
	int p[2];
	if (pipe2(p, O_CLOEXEC) < 0) {
		return -1;
	}
	k.fake[p[0]] = true;
	k.events = p[1];
	return p[0];
}

int
__real_openat(int dir, const char *path, int flags, ...)
{
	return openat(dir, path, flags, 0);
}

int
__real___open_2(const char *path, int flags)
{
	return __real_open(path, flags);
}

int
__real_close(int fd)
{
	if (is_fake(fd)) {
		k.fake[fd] = false;
	}
	return close(fd);
}

int
__real_dup(int fd)
{
	const int n = dup(fd);
	if (n >= 0 && is_fake(fd)) {
		k.fake[n] = true;
	}
	return n;
}

int
__real_dup3(int fd, int to, int flags)
{
	const int n = dup3(fd, to, flags);
	if (n >= 0 && is_fake(fd)) {
		k.fake[n] = true;
	}
	return n;
}

int
__real_fcntl(int fd, int cmd, ...)
{
	va_list ap;
	va_start(ap, cmd);
	const long arg = va_arg(ap, long);
	va_end(ap);
	const int r = fcntl(fd, cmd, arg);
	if (r >= 0 && (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC) && is_fake(fd)) {
		k.fake[r] = true;
	}
	return r;
}

int
__real_ioctl(int fd, int req, ...)
{
	va_list ap;
	va_start(ap, req);
	void *arg = va_arg(ap, void *);
	va_end(ap);
	return is_fake(fd) ? fake_ioctl((unsigned)req, arg) : ioctl(fd, (unsigned long)req, arg);
}

void *
__real_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	if (!is_fake(fd)) {
		return mmap(addr, len, prot, flags, fd, off);
	}
	if ((uint64_t)off == BASE_MEM_MAP_TRACKING_HANDLE) {
		return mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	}
	for (int i = 0; i < REGIONS; i++) {
		struct region *r = &k.r[i];
		if (!r->used || r->mapped || r->cookie != (uint64_t)off) {
			continue;
		}
		if (len != r->size) {
			/* (kbase maps a cookie's region whole) */
			errno = ENOMEM;
			return MAP_FAILED;
		}
		void *at = r->user ? mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) :
		    r->import ? mmap(NULL, len, prot, MAP_SHARED, r->dmabuf, 0) :
		    mmap(r->gpu_va != 0 ? (void *)(uintptr_t)r->gpu_va : NULL, len, prot,
		    MAP_SHARED | MAP_ANONYMOUS | (r->gpu_va != 0 ? MAP_FIXED_NOREPLACE : 0), -1, 0);
		if (at == MAP_FAILED) {
			return at;
		}
		if (r->cookie >= BASE_MEM_COOKIE_BASE && r->cookie < BASE_MEM_COOKIE_BASE + 64 * 4096) {
			k.cookies &= ~(1ULL << ((r->cookie - BASE_MEM_COOKIE_BASE) / 4096));
		}
		r->mapped = true;
		r->gpu_va = (uint64_t)(uintptr_t)at;
		return at;
	}
	errno = EINVAL;
	return MAP_FAILED;
}

void *
__real_mmap64(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	return __real_mmap(addr, len, prot, flags, fd, off);
}

int
__real_munmap(void *addr, size_t len)
{
	struct region *r = region_at((uint64_t)(uintptr_t)addr);
	if (r != NULL && r->cookie >= BASE_MEM_COOKIE_BASE && r->cookie < BASE_MEM_COOKIE_BASE + 64 * 4096) {
		/* (a SAME_VA region: freed with its mapping) */
		region_free(r);
	}
	return munmap(addr, len);
}

int
__real_drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max)
{
	(void)flags, (void)devices, (void)max;
	return 0;
}

void
__real_drmFreeDevices(drmDevicePtr devices[], int count)
{
	(void)devices, (void)count;
}

void
__real_drmFreeDevice(drmDevicePtr *device)
{
	(void)device;
}

int
__real_drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device)
{
	(void)fd, (void)flags, (void)device;
	return -ENODEV;
}

/* --- the tests --------------------------------------------------------------------------------------------------- */

/* a stand-in for a dma-buf: a memfd of n bytes, its first word w */
static int
dmabuf(size_t n, uint32_t w)
{
	const int fd = memfd_create("dmabuf", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, (off_t)n) < 0) {
		return -1;
	}
	(void)!pwrite(fd, &w, sizeof(w), 0);
	return fd;
}

static uint32_t
import(int dev, int fd)
{
	struct drm_prime_handle p = { .fd = fd };
	return __wrap_ioctl(dev, (int)DRM_IOCTL_PRIME_FD_TO_HANDLE, &p) == 0 ? p.handle : 0;
}

static void
gem_close(int dev, uint32_t h)
{
	struct drm_gem_close g = { .handle = h };
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_GEM_CLOSE, &g) == 0, "GEM_CLOSE %u: %s", h, strerror(errno));
}

static void *
map_bo(int dev, uint32_t h, size_t len)
{
	struct drm_panfrost_mmap_bo m = { .handle = h };
	if (__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_MMAP_BO, &m) != 0) {
		return MAP_FAILED;
	}
	return __wrap_mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, dev, (off_t)m.offset);
}

static uint64_t
bo_offset(int dev, uint32_t h)
{
	struct drm_panfrost_get_bo_offset o = { .handle = h };
	return __wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_GET_BO_OFFSET, &o) == 0 ? o.offset : 0;
}

static int
live_fd(int fd)
{
	return fcntl(fd, F_GETFD) >= 0;
}

/* a dma-buf imported: on the GPU (sticky), mapped at its GPU address, the same pages as the buffer's own */
static void
an_import_is_the_dma_bufs_pages_at_one_address(int dev)
{
	const int fd = dmabuf(64 * 1024 + 100, 0x12345678);
	const int was = k.imports;
	const uint32_t h = import(dev, fd);
	CHECK(h != 0, "PRIME_FD_TO_HANDLE: %s", strerror(errno));
	CHECK(k.imports == was + 1, "%d imports", k.imports - was);
	CHECK(k.last_import_flags & BASE_MEM_PROT_GPU_WR, "flags 0x%llx", (unsigned long long)k.last_import_flags);
	CHECK(k.last_import_flags & BASE_MEM_COHERENT_LOCAL, "flags 0x%llx", (unsigned long long)k.last_import_flags);
	CHECK(!(k.last_import_flags & BASE_MEM_PROT_GPU_EX), "flags 0x%llx", (unsigned long long)k.last_import_flags);
	const uint64_t va = bo_offset(dev, h);
	struct region *r = region_at(va);
	CHECK(r != NULL && r->import && r->sticky == 1, "the import at 0x%llx: %s", (unsigned long long)va,
	    r == NULL ? "none" : "not sticky");
	uint32_t *cpu = map_bo(dev, h, 64 * 1024 + 100);
	CHECK(cpu != MAP_FAILED && (uint64_t)(uintptr_t)cpu == va, "mapped at %p, the GPU's 0x%llx", (void *)cpu,
	    (unsigned long long)va);
	if (cpu != MAP_FAILED) {
		CHECK(cpu[0] == 0x12345678, "the first word 0x%x", cpu[0]);
		cpu[1] = 0xabcdef01;
		uint32_t w = 0;
		(void)!pread(fd, &w, sizeof(w), 4);
		CHECK(w == 0xabcdef01, "written through the mapping, read through the buffer: 0x%x", w);
	}
	struct drm_panfrost_query_bo_info q = { .handle = h };
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_QUERY_BO_INFO, &q) == 0 &&
	    (q.extra_flags & DRM_PANFROST_BO_IS_IMPORTED), "QUERY_BO_INFO: extra 0x%x", q.extra_flags);
	struct drm_get_cap cap = { .capability = DRM_CAP_PRIME };
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_GET_CAP, &cap) == 0 && (cap.value & DRM_PRIME_CAP_IMPORT),
	    "DRM_CAP_PRIME %llu", (unsigned long long)cap.value);

	/* closed: off the GPU before it is freed, and its copy of the fd closed */
	const int unmaps = k.sticky_unmaps, freed_early = k.freed_while_sticky;
	gem_close(dev, h);
	CHECK(k.sticky_unmaps == unmaps + 1, "%d sticky unmaps", k.sticky_unmaps - unmaps);
	CHECK(k.freed_while_sticky == freed_early, "freed while on the GPU");
	CHECK(region_at(va) == NULL, "the region still there");
	close(fd);
}

/* the same dma-buf, by its fd or a copy of it, is the same object, as a GEM handle is; another is another */
static void
the_same_dma_buf_is_the_same_object(int dev)
{
	const int fd = dmabuf(8192, 1), other = dmabuf(8192, 2);
	const int was = k.imports;
	const uint32_t h = import(dev, fd);
	const int copy = dup(fd);
	CHECK(import(dev, fd) == h, "the same fd again");
	CHECK(import(dev, copy) == h, "a copy of the fd");
	const uint32_t h2 = import(dev, other);
	CHECK(h2 != 0 && h2 != h, "another dma-buf: %u", h2);
	CHECK(k.imports == was + 2, "%d imports for two dma-bufs", k.imports - was);
	gem_close(dev, h);
	/* (closed: imported anew) */
	const uint32_t again = import(dev, copy);
	CHECK(again != 0 && k.imports == was + 3, "imported again after its close: %d imports", k.imports - was);
	gem_close(dev, again);
	gem_close(dev, h2);
	close(fd);
	close(copy);
	close(other);
}

/* an import's export is its dma-buf; kbase's own memory has none */
static void
an_import_exports_its_dma_buf(int dev)
{
	const int fd = dmabuf(4096, 3);
	const uint32_t h = import(dev, fd);
	struct drm_prime_handle p = { .handle = h, .flags = DRM_CLOEXEC | DRM_RDWR, .fd = -1 };
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PRIME_HANDLE_TO_FD, &p) == 0, "export: %s", strerror(errno));
	struct stat a, b;
	CHECK(fstat(fd, &a) == 0 && fstat(p.fd, &b) == 0 && a.st_ino == b.st_ino && a.st_dev == b.st_dev,
	    "the export is another file");
	CHECK((fcntl(p.fd, F_GETFD) & FD_CLOEXEC) != 0, "DRM_CLOEXEC not kept");
	CHECK(import(dev, p.fd) == h, "the export imported is the same object");

	struct drm_panfrost_create_bo cb = { .size = 4096, .flags = PANFROST_BO_NOEXEC };
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_CREATE_BO, &cb) == 0, "CREATE_BO: %s", strerror(errno));
	struct drm_prime_handle own = { .handle = cb.handle, .fd = -1 };
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PRIME_HANDLE_TO_FD, &own) != 0 && errno == EOPNOTSUPP,
	    "kbase's own memory exported: %s", strerror(errno));
	struct drm_panfrost_query_bo_info q = { .handle = cb.handle };
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_QUERY_BO_INFO, &q) == 0 && q.extra_flags == 0,
	    "kbase's own memory said imported");
	gem_close(dev, cb.handle);
	gem_close(dev, h);
	close(p.fd);
	close(fd);
}

/* an import a job names is freed once the job ended, not at its close */
static void
an_import_outlives_its_close_while_a_job_names_it(int dev)
{
	const int fd = dmabuf(4096, 4);
	const uint32_t h = import(dev, fd);
	const uint64_t va = bo_offset(dev, h);
	struct drm_panfrost_create_bo cb = { .size = 4096, .flags = PANFROST_BO_NOEXEC };
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_CREATE_BO, &cb) == 0, "CREATE_BO: %s", strerror(errno));
	uint32_t handles[] = { h };
	struct drm_panfrost_submit s = { .jc = bo_offset(dev, cb.handle), .bo_handles = (uint64_t)(uintptr_t)handles,
	    .bo_handle_count = 1 };
	k.hold_events = true;
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_SUBMIT, &s) == 0, "SUBMIT: %s", strerror(errno));
	gem_close(dev, h);
	CHECK(region_at(va) != NULL && region_at(va)->sticky == 1, "freed while its job runs");
	/* (closed: a new import of it, a new object) */
	const uint32_t h2 = import(dev, fd);
	CHECK(h2 != 0 && h2 != h, "the closed import found again (%u)", h2);
	release_events();
	struct drm_panfrost_wait_bo w = { .handle = cb.handle, .timeout_ns = 2000000000 };
	(void)__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_WAIT_BO, &w);
	for (int i = 0; i < 200 && region_at(va) != NULL; i++) {
		nanosleep(&(struct timespec){ .tv_nsec = 5000000 }, NULL);
	}
	CHECK(region_at(va) == NULL, "not freed after its job ended");
	CHECK(k.freed_while_sticky == 0, "freed while on the GPU");
	gem_close(dev, h2);
	gem_close(dev, cb.handle);
	close(fd);
}

/*
 * objects closed while jobs name them go as those jobs end, each at its own job's end and none before it, whatever
 * the order of their closes; one idle at its close goes at once; one still open stays after its job ended
 */
static void
closed_objects_go_as_their_jobs_end(int dev)
{
	enum { N = 5 };
	int fd[N];
	uint32_t h[N];
	uint64_t va[N];
	for (int i = 0; i < N; i++) {
		fd[i] = dmabuf(4096, 40 + i);
		h[i] = import(dev, fd[i]);
		va[i] = bo_offset(dev, h[i]);
	}
	struct drm_panfrost_create_bo cb = { .size = 4096, .flags = PANFROST_BO_NOEXEC };
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_CREATE_BO, &cb) == 0, "CREATE_BO: %s", strerror(errno));
	const uint64_t jc = bo_offset(dev, cb.handle);
	/* the first job names objects 0, 1 and 4; the second, 2 and 4: 3 is named by none */
	uint32_t first[] = { h[0], h[1], h[4] }, second[] = { h[2], h[4] };
	struct drm_panfrost_submit s1 = { .jc = jc, .bo_handles = (uint64_t)(uintptr_t)first, .bo_handle_count = 3 };
	struct drm_panfrost_submit s2 = { .jc = jc, .bo_handles = (uint64_t)(uintptr_t)second, .bo_handle_count = 2 };
	k.hold_events = true;
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_SUBMIT, &s1) == 0, "SUBMIT: %s", strerror(errno));
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_SUBMIT, &s2) == 0, "SUBMIT: %s", strerror(errno));
	gem_close(dev, h[2]);
	gem_close(dev, h[0]);
	gem_close(dev, h[3]);
	gem_close(dev, h[1]);
	CHECK(region_at(va[3]) == NULL, "an object no job names not freed at its close");
	for (int i = 0; i < 3; i++) {
		CHECK(region_at(va[i]) != NULL, "object %d freed while its job runs", i);
	}
	/* the first job's end: 0 and 1 go, 2 (the second job's) stays */
	release_one_event();
	for (int t = 0; t < 200 && (region_at(va[0]) != NULL || region_at(va[1]) != NULL); t++) {
		nanosleep(&(struct timespec){ .tv_nsec = 5000000 }, NULL);
	}
	CHECK(region_at(va[0]) == NULL && region_at(va[1]) == NULL, "not freed after the first job ended");
	CHECK(region_at(va[2]) != NULL, "object 2 freed before the second job ended");
	release_events();
	struct drm_panfrost_wait_bo w = { .handle = cb.handle, .timeout_ns = 2000000000 };
	(void)__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_WAIT_BO, &w);
	for (int t = 0; t < 200 && region_at(va[2]) != NULL; t++) {
		nanosleep(&(struct timespec){ .tv_nsec = 5000000 }, NULL);
	}
	CHECK(region_at(va[2]) == NULL, "object 2 not freed after the second job ended");
	CHECK(region_at(va[4]) != NULL, "an open object freed as its jobs ended");
	CHECK(k.freed_while_sticky == 0, "freed while on the GPU");
	gem_close(dev, h[4]);
	CHECK(region_at(va[4]) == NULL, "the last object not freed at its close");
	gem_close(dev, cb.handle);
	for (int i = 0; i < N; i++) {
		close(fd[i]);
	}
}

/* SYNC_BO of an import: kbase's MEM_SYNC by its address (kbase syncs the whole dma-buf through its exporter) */
static void
an_imports_sync_goes_to_kbase(int dev)
{
	const int fd = dmabuf(8192, 5);
	const uint32_t h = import(dev, fd);
	const uint64_t va = bo_offset(dev, h);
	struct drm_panfrost_bo_sync_op op = { .handle = h, .type = PANFROST_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE,
	    .offset = 4096, .size = 4096 };
	struct drm_panfrost_sync_bo sb = { .ops = (uint64_t)(uintptr_t)&op, .op_count = 1 };
	const int was = k.syncs;
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_SYNC_BO, &sb) == 0, "SYNC_BO: %s", strerror(errno));
	CHECK(k.syncs == was + 2 && k.last_sync_handle == va, "%d syncs, of 0x%llx", k.syncs - was,
	    (unsigned long long)k.last_sync_handle);
	gem_close(dev, h);
	close(fd);
}

/* refused by kbase: no object, nothing left behind -- no region, no copy of the fd */
static void
a_refused_import_leaves_nothing(int dev)
{
	const int fd = dmabuf(4096, 6);
	k.refuse_import = true;
	struct drm_prime_handle p = { .fd = fd };
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PRIME_FD_TO_HANDLE, &p) != 0 && errno == EINVAL, "refused import: %s",
	    strerror(errno));
	k.refuse_import = false;

	k.refuse_sticky = true;
	const int next = dup(fd);       /* (the lowest free fd: the one a copy kept would have taken) */
	close(next);
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PRIME_FD_TO_HANDLE, &p) != 0, "an import kbase would not keep on the GPU");
	k.refuse_sticky = false;
	CHECK(!live_fd(next), "a copy of the fd left open (%d)", next);
	int left = 0;
	for (int i = 0; i < REGIONS; i++) {
		left += k.r[i].used && k.r[i].import;
	}
	CHECK(left == 0, "%d imports left in kbase", left);
	close(fd);
}

/* a context's end frees its imports, off the GPU first */
/* the process's memory: n bytes, page-aligned, its first word w */
static uint8_t *
user_memory(size_t n, uint32_t w)
{
	uint8_t *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) {
		return NULL;
	}
	memcpy(p, &w, sizeof(w));
	return p;
}

static int
userptr(int dev, void *p, uint64_t size, struct drm_panfrost_darwin_userptr *u)
{
	*u = (struct drm_panfrost_darwin_userptr){ .ptr = (uint64_t)(uintptr_t)p, .size = size };
	return __wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_DARWIN_USERPTR, u);
}

/* the process's memory imported: offered by GET_PARAM; kbase's import of a user buffer, at an address of kbase's for
 * the GPU, its pages pinned and mapped on the GPU (a stay) while the object lives, though no job names it; the
 * object's CPU address the memory's own; at its close, the stay ended and then the import freed */
static void
the_process_memory_stays_on_the_gpu_until_its_close(int dev)
{
	struct drm_panfrost_get_param gp = { .param = DRM_PANFROST_PARAM_DARWIN_USERPTR };
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_GET_PARAM, &gp) == 0 && gp.value == 1, "DARWIN_USERPTR %llu",
	    (unsigned long long)gp.value);
	const size_t n = 64 * 1024;
	uint8_t *p = user_memory(n, 0xfeedf00d);
	const int was = k.user_imports;
	struct drm_panfrost_darwin_userptr u;
	CHECK(userptr(dev, p, n, &u) == 0, "DARWIN_USERPTR: %s", strerror(errno));
	CHECK(k.user_imports == was + 1, "%d imports", k.user_imports - was);
	CHECK(k.last_import_flags & BASE_MEM_CACHED_CPU, "flags 0x%llx", (unsigned long long)k.last_import_flags);
	CHECK(!(k.last_import_flags & BASE_MEM_PROT_GPU_EX), "flags 0x%llx", (unsigned long long)k.last_import_flags);
	struct region *r = region_at(u.offset);
	CHECK(r != NULL && r->user, "the GPU's address 0x%llx is the import's", (unsigned long long)u.offset);
	CHECK(u.offset != (uint64_t)(uintptr_t)p, "the GPU's address is kbase's, not the memory's own");
	CHECK(bo_offset(dev, u.handle) == u.offset, "GET_BO_OFFSET 0x%llx", (unsigned long long)bo_offset(dev, u.handle));
	CHECK(r != NULL && r->stay > 0 && r->uses > 0 && r->pinned, "kept on the GPU: stay %d, uses %d, pinned %d",
	    r ? r->stay : -1, r ? r->uses : -1, r ? r->pinned : -1);
	struct drm_panfrost_query_bo_info q = { .handle = u.handle };
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_QUERY_BO_INFO, &q) == 0 &&
	    (q.extra_flags & DRM_PANFROST_BO_IS_IMPORTED), "QUERY_BO_INFO 0x%llx", (unsigned long long)q.extra_flags);
	struct drm_prime_handle e = { .handle = u.handle, .flags = DRM_CLOEXEC };
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PRIME_HANDLE_TO_FD, &e) < 0 && errno == EOPNOTSUPP,
	    "no dma-buf to export: %s", strerror(errno));
	const int frees = k.freed_while_sticky;
	gem_close(dev, u.handle);
	CHECK(region_at(u.offset) == NULL, "the import not freed at the close");
	CHECK(k.freed_while_sticky == frees, "freed while it stayed on the GPU");
	uint32_t w;
	memcpy(&w, p, sizeof(w));
	CHECK(w == 0xfeedf00d, "the memory the process's after the close: 0x%x", w);
	munmap(p, n);
	/* (the process's munmap of its memory is its own, as the driver's of an object's mapping is not) */
	p = user_memory(n, 1);
	CHECK(userptr(dev, p, n, &u) == 0, "DARWIN_USERPTR: %s", strerror(errno));
	CHECK(__wrap_munmap(p, n) == 0 && msync(p, n, MS_ASYNC) < 0 && errno == ENOMEM, "the process's munmap kept");
	gem_close(dev, u.handle);
}

/* the process's memory's SYNC_BO: its lines cleaned here, not by kbase, whose MEM_SYNC takes no user buffer */
static void
the_process_memory_s_sync_is_the_shim_s(int dev)
{
	const size_t n = 16 * 1024;
	uint8_t *p = user_memory(n, 3);
	struct drm_panfrost_darwin_userptr u;
	CHECK(userptr(dev, p, n, &u) == 0, "DARWIN_USERPTR: %s", strerror(errno));
	const int syncs = k.syncs;
	struct drm_panfrost_bo_sync_op op[2] = {
		{ .handle = u.handle, .type = PANFROST_BO_SYNC_CPU_CACHE_FLUSH, .offset = 4096, .size = 8192 },
		{ .handle = u.handle, .type = PANFROST_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE, .offset = 0, .size = n },
	};
	struct drm_panfrost_sync_bo sb = { .ops = (uint64_t)(uintptr_t)op, .op_count = 2 };
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_SYNC_BO, &sb) == 0, "SYNC_BO: %s", strerror(errno));
	CHECK(k.syncs == syncs, "%d MEM_SYNCs of a user buffer", k.syncs - syncs);
	op[0].size = n;
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_SYNC_BO, &sb) < 0 && errno == EINVAL, "a range past the end");
	gem_close(dev, u.handle);
	munmap(p, n);
}

/* the process's memory refused: not whole pages (nothing asked of kbase), or the stay's job failed (the import freed,
 * no object made) */
static void
a_refused_stay_leaves_nothing(int dev)
{
	const size_t n = 8192;
	uint8_t *p = user_memory(n, 5);
	struct drm_panfrost_darwin_userptr u;
	const int was = k.user_imports;
	CHECK(userptr(dev, p + 16, 4096, &u) < 0 && errno == EINVAL, "an address off a page");
	CHECK(userptr(dev, p, 100, &u) < 0 && errno == EINVAL, "a length off a page");
	CHECK(k.user_imports == was, "%d imports asked", k.user_imports - was);
	int used = 0;
	for (int i = 0; i < REGIONS; i++) {
		used += k.r[i].used;
	}
	const int failed = k.stays_failed;
	k.refuse_stay = true;
	CHECK(userptr(dev, p, n, &u) < 0, "an import whose stay failed");
	k.refuse_stay = false;
	CHECK(k.stays_failed == failed + 1, "%d stays failed", k.stays_failed - failed);
	int after = 0;
	for (int i = 0; i < REGIONS; i++) {
		after += k.r[i].used;
	}
	CHECK(after == used, "%d regions left", after - used);
	struct drm_panfrost_get_bo_offset o = { .handle = 1 };
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_GET_BO_OFFSET, &o) < 0, "an object left");
	munmap(p, n);
}

/* DARWIN_KBASE_NOUSERPTR: the import of the process's memory not offered, in a context opened under it */
static void
no_userptr_withholds_the_offer(void)
{
	setenv("DARWIN_KBASE_NOUSERPTR", "1", 1);
	const int dev = __wrap_open("/dev/mali0", O_RDWR | O_CLOEXEC);
	unsetenv("DARWIN_KBASE_NOUSERPTR");
	struct drm_panfrost_get_param gp = { .param = DRM_PANFROST_PARAM_DARWIN_USERPTR, .value = 7 };
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_GET_PARAM, &gp) == 0 && gp.value == 0, "DARWIN_USERPTR %llu",
	    (unsigned long long)gp.value);
	__wrap_close(dev);
}

static void
a_contexts_end_frees_its_imports(void)
{
	const int dev = __wrap_open("/dev/mali0", O_RDWR | O_CLOEXEC);
	const int fd = dmabuf(4096, 7);
	const uint32_t h = import(dev, fd);
	const uint64_t va = bo_offset(dev, h);
	CHECK(h != 0 && region_at(va) != NULL, "imported");
	uint8_t *p = user_memory(4096, 9);
	struct drm_panfrost_darwin_userptr u;
	CHECK(userptr(dev, p, 4096, &u) == 0 && region_at(u.offset) != NULL, "the process's memory imported");
	__wrap_close(dev);
	CHECK(region_at(va) == NULL, "not freed with its context");
	CHECK(region_at(u.offset) == NULL, "the process's memory not freed with its context");
	CHECK(k.freed_while_sticky == 0, "freed while on the GPU");
	close(fd);
	munmap(p, 4096);
}

int
main(void)
{
	const int dev = __wrap_open("/dev/mali0", O_RDWR | O_CLOEXEC);
	if (dev < 0) {
		fprintf(stderr, "FAIL: /dev/mali0 not opened as panfrost's: %s\n", strerror(errno));
		return 1;
	}
	struct drm_panfrost_get_param gp = { .param = DRM_PANFROST_PARAM_GPU_PROD_ID };
	CHECK(__wrap_ioctl(dev, (int)DRM_IOCTL_PANFROST_GET_PARAM, &gp) == 0 && gp.value == 0x6221, "GPU_PROD_ID 0x%llx",
	    (unsigned long long)gp.value);

	struct {
		const char *name;
		void (*run)(int);
	} tests[] = {
		{ "an_import_is_the_dma_bufs_pages_at_one_address", an_import_is_the_dma_bufs_pages_at_one_address },
		{ "the_same_dma_buf_is_the_same_object", the_same_dma_buf_is_the_same_object },
		{ "an_import_exports_its_dma_buf", an_import_exports_its_dma_buf },
		{ "an_import_outlives_its_close_while_a_job_names_it", an_import_outlives_its_close_while_a_job_names_it },
		{ "closed_objects_go_as_their_jobs_end", closed_objects_go_as_their_jobs_end },
		{ "an_imports_sync_goes_to_kbase", an_imports_sync_goes_to_kbase },
		{ "a_refused_import_leaves_nothing", a_refused_import_leaves_nothing },
		{ "the_process_memory_stays_on_the_gpu_until_its_close",
		    the_process_memory_stays_on_the_gpu_until_its_close },
		{ "the_process_memory_s_sync_is_the_shim_s", the_process_memory_s_sync_is_the_shim_s },
		{ "a_refused_stay_leaves_nothing", a_refused_stay_leaves_nothing },
	};
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		const int was = failures;
		tests[i].run(dev);
		printf("%s %s\n", failures == was ? "ok  " : "FAIL", tests[i].name);
	}
	__wrap_close(dev);
	const int was = failures;
	a_contexts_end_frees_its_imports();
	printf("%s %s\n", failures == was ? "ok  " : "FAIL", "a_contexts_end_frees_its_imports");
	const int before = failures;
	no_userptr_withholds_the_offer();
	printf("%s %s\n", failures == before ? "ok  " : "FAIL", "no_userptr_withholds_the_offer");
	printf("%d failed checks\n", failures);
	return failures != 0;
}

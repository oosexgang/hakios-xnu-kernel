/*
 * Darwin GSI: panfrost's DRM interface (1.6) over Arm's kbase driver, for Mesa's PanVK on a phone whose Mali has
 * kbase and no panfrost (Samsung's Exynos phones; Documentation/gsi-internals.md, "Samsung's GPUs").
 *
 * Linked into libvulkan_panfrost.so with the linker's --wrap of open, close, dup, fcntl, ioctl, mmap, munmap and of
 * libdrm's device listing (panvk.sh): a file of /dev/mali0 that the driver opens is a DRM device of panfrost's here --
 * its ioctls answered over kbase's, its buffer objects' mmap() the mapping each already has -- and everything else
 * goes on to the C library.
 *
 *   - The GPU's properties: kbase's raw registers, as panfrost's GET_PARAM.
 *   - A buffer object: kbase memory shared with the CPU at the same address (SAME_VA), mapped once when it is made;
 *     executable ones in kbase's EXEC_VA zone, one 4 GB window (a Bifrost blend shader's address is the low 32 bits
 *     of its fragment shader's), mapped where mmap() puts them; the tiler's heap grows on the GPU's faults
 *     (GROW_ON_GPF). All of it shareable among the GPU's units (COHERENT_LOCAL), as panfrost maps its memory.
 *     Freed once the last job that named it ended. One made WB_MMAP is cached on the CPU (CACHED_CPU), the GPU not
 *     coherent with that cache (SELECTED_COHERENCY: none, whatever the GPU could): the driver cleans and invalidates
 *     the lines itself, or by SYNC_BO, kbase's MEM_SYNC.
 *   - A dma-buf (PRIME_FD_TO_HANDLE): kbase's import of it (UMM), at one address for the CPU and the GPU, as kbase
 *     maps a 64-bit process's imports (a cookie, mapped), and mapped on the GPU until it is freed (a sticky resource:
 *     where kbase maps a dma-buf only for the jobs that name it, CONFIG_MALI_DMA_BUF_MAP_ON_DEMAND, panfrost's jobs
 *     name none). The same dma-buf again is the same object, as a GEM handle is; its PRIME_HANDLE_TO_FD gives the
 *     dma-buf back. An object of kbase's own memory has no dma-buf to give: its export is refused. kbase maps an
 *     import cached on the CPU, and SYNC_BO cleans or invalidates the whole dma-buf through its exporter.
 *   - The process's own memory (DARWIN_USERPTR, Darwin's own ioctl, for VK_EXT_external_memory_host): kbase's
 *     import of a user buffer, its pages pinned and mapped on the GPU from the import to the object's free
 *     (bo_userptr()). The CPU reaches it at its own address, cached; the GPU at another, kbase's. SYNC_BO cleans or
 *     invalidates its lines here (kbase's MEM_SYNC takes no user buffer).
 *   - A job chain: an atom (fragment: slot 0; the rest: slot 1), each after the one before (an order dependency), so
 *     that jobs end in the order they were given: a fence is the job's number, and done when the last done is as far.
 *     A thread reads kbase's events.
 *   - Sync objects (binary, no timelines): a fence or none; a sync file an eventfd that is written when its job ends.
 *
 * A job that faults is told in the log (tag darwin-kbase) with its chain: each job's status and the address it faulted
 * at. DARWIN_KBASE_TRACE=1 tells every job and its end, and each SYNC_BO; DARWIN_KBASE_TIMES=1 the jobs' times every 10
 * s, fragment and the others apart; DARWIN_KBASE_UNCACHED=1 maps the CPU-cached objects uncached all the same (a test
 * of the driver's cleaning and invalidating); DARWIN_KBASE_NOUSERPTR=1 offers no import of the process's memory
 * (GET_PARAM's DARWIN_USERPTR 0: the driver copies, a measure's other side); DARWIN_KBASE_OFF=1 leaves /dev/mali0 out
 * of the devices.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE     /* (Mesa's build defines it already) */
#endif
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#include "drm-uapi/drm.h"
#include "drm-uapi/panfrost_drm.h"
#include "drm-uapi/sync_file.h"
#include "darwin_panfrost.h"
#include "mali_kbase_uapi.h"
#include <xf86drm.h>

#ifdef __ANDROID__
#include <android/log.h>
#define say(...)        __android_log_print(ANDROID_LOG_WARN, "darwin-kbase", __VA_ARGS__)
#else
#define say(f, ...)     fprintf(stderr, "darwin-kbase: " f "\n", ##__VA_ARGS__)
#endif

#define KB_PATH         "/dev/mali0"
#define KB_FDS          4096
#define KB_PAGE         4096ULL
#define KB_OFFSET_BASE  (1ULL << 40)    /* MMAP_BO's offsets: this plus the handle's page */
#define KB_STAY_ATOM    0               /* the atom number of bo_userptr()'s job, which no job chain's takes */
#define KB_EXEC_PAGES   (1ULL << 20)    /* the EXEC_VA zone: 4 GB */
#define KB_MINOR        6               /* panfrost 1.6: CPU-cached objects, SYNC_BO and QUERY_BO_INFO */

int __real_open(const char *path, int flags, ...);
int __real_openat(int dir, const char *path, int flags, ...);
int __real___open_2(const char *path, int flags);
int __real_close(int fd);
int __real_dup(int fd);
int __real_dup3(int fd, int to, int flags);
int __real_fcntl(int fd, int cmd, ...);
int __real_ioctl(int fd, int req, ...);
void *__real_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off);
void *__real_mmap64(void *addr, size_t len, int prot, int flags, int fd, off64_t off);
int __real_munmap(void *addr, size_t len);
int __real_drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max);
void __real_drmFreeDevices(drmDevicePtr devices[], int count);
void __real_drmFreeDevice(drmDevicePtr *device);
int __real_drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device);
int __wrap_open(const char *path, int flags, ...);
int __wrap_openat(int dir, const char *path, int flags, ...);
int __wrap___open_2(const char *path, int flags);
int __wrap_close(int fd);
int __wrap_dup(int fd);
int __wrap_dup3(int fd, int to, int flags);
int __wrap_fcntl(int fd, int cmd, ...);
int __wrap_ioctl(int fd, int req, ...);
void *__wrap_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off);
void *__wrap_mmap64(void *addr, size_t len, int prot, int flags, int fd, off64_t off);
int __wrap_munmap(void *addr, size_t len);
int __wrap_drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max);
void __wrap_drmFreeDevices(drmDevicePtr devices[], int count);
void __wrap_drmFreeDevice(drmDevicePtr *device);
int __wrap_drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device);

struct kb_bo {
	uint64_t gpu_va;        /* the GPU's address, GET_BO_OFFSET's */
	uint8_t *cpu;           /* the CPU's mapping (NULL: the heap, which has none) */
	uint64_t size;          /* in whole pages */
	uint32_t flags;         /* panfrost's */
	uint64_t last;          /* the last job that named it */
	bool closed;            /* GEM_CLOSE came: freed once `last` is done */
	bool same_va;           /* (freed by munmap() alone; the exec zone's by MEM_FREE) */
	int dmabuf;             /* an import's: its dma-buf, a copy of the fd of it (-1: kbase's own memory) */
	dev_t dmabuf_dev;       /* (which dma-buf: the same file again is the same object) */
	ino_t dmabuf_ino;
	void *reserve;          /* the process's memory's (bo_userptr()): kbase's mapping, the GPU's address, no access */
};

struct kb_sync {
	bool used, fenced;
	uint64_t seq;           /* the fence: done once ctx->done >= seq (0: done) */
};

struct kb_syncfile {
	int fd;                 /* an eventfd, written once seq is done */
	uint64_t seq;
	bool told;
};

struct kb_ctx {
	int kfd;                /* kbase's file: a copy of its own of the fd opened, so the caller's close in any order */
	int refs;               /* the caller's fds of it */
	pthread_mutex_t lock;
	pthread_mutex_t stay;   /* bo_userptr()'s job, one at a time: its atom number is one */
	pthread_cond_t cv;      /* done moved */
	uint64_t props[KBASE_GPUPROP_COUNT];
	uint64_t sent, done;    /* jobs given, and the last ended */
	uint64_t seq_of_atom[BASE_JD_ATOM_COUNT];
	uint64_t jc_of_atom[BASE_JD_ATOM_COUNT];
	bool exec_zone;
	struct kb_bo **bo;      /* by handle (0: none) */
	uint32_t nbo;
	/*
	 * the handles of the objects closed while a job that uses them had not ended, freed as it ends: each job's end looks
	 * at these alone, not every object live (a process of thousands, a scan of each a job, was 8 % of darwin-gpud's
	 * time on the Galaxy M21)
	 */
	uint32_t *closing;
	uint32_t nclosing, closing_cap;
	struct kb_sync *sync;   /* by handle */
	uint32_t nsync;
	struct kb_syncfile *sf;
	uint32_t nsf;
	pthread_t reader;
	int stop;               /* an eventfd: the reader's end */
	uint32_t faults;
	bool trace;             /* DARWIN_KBASE_TRACE: each job and its end, to the log */
	bool uncached;          /* DARWIN_KBASE_UNCACHED: WB_MMAP objects mapped uncached all the same */
	bool nouserptr;         /* DARWIN_KBASE_NOUSERPTR: the process's memory's import not offered */
	/*
	 * DARWIN_KBASE_TIMES: the jobs' times, every 10 s to the log -- of the fragment jobs and of the others, how many
	 * and how long each ran: from its end back to the later of its submission and the end of the job before it, the
	 * jobs running one after another (submit()), so the GPU's own time with what kbase takes between two.
	 */
	bool times;
	uint64_t sent_at[BASE_JD_ATOM_COUNT];
	bool fs_of_atom[BASE_JD_ATOM_COUNT];
	uint64_t last_end, times_since, idle;
	uint64_t jobs[2], ran[2], longest[2];
};

static uint64_t
times_now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* (lock held, times) job ATOM ended at T */
static void
times_end(struct kb_ctx *c, uint8_t atom, uint64_t t)
{
	const int fs = c->fs_of_atom[atom];
	uint64_t from = c->last_end;

	if (c->sent_at[atom] > from) {
		c->idle += from != 0 ? c->sent_at[atom] - from : 0;
		from = c->sent_at[atom];
	}
	const uint64_t ran = t > from ? t - from : 0;
	c->jobs[fs]++;
	c->ran[fs] += ran;
	c->longest[fs] = ran > c->longest[fs] ? ran : c->longest[fs];
	c->last_end = t;
	if (c->times_since == 0) {
		c->times_since = t;
	}
	const uint64_t span = t - c->times_since;
	if (span < 10000000000ull) {
		return;
	}
	say("jobs in %llu ms: %llu fragment, %llu us each (longest %llu); %llu vertex/compute, %llu us each (longest %llu); "
	    "the GPU idle %llu ms of it", (unsigned long long)(span / 1000000), (unsigned long long)c->jobs[1],
	    (unsigned long long)(c->jobs[1] ? c->ran[1] / c->jobs[1] / 1000 : 0), (unsigned long long)(c->longest[1] / 1000),
	    (unsigned long long)c->jobs[0], (unsigned long long)(c->jobs[0] ? c->ran[0] / c->jobs[0] / 1000 : 0),
	    (unsigned long long)(c->longest[0] / 1000), (unsigned long long)(c->idle / 1000000));
	c->times_since = t;
	c->idle = 0;
	memset(c->jobs, 0, sizeof(c->jobs));
	memset(c->ran, 0, sizeof(c->ran));
	memset(c->longest, 0, sizeof(c->longest));
}

static pthread_mutex_t kb_lock = PTHREAD_MUTEX_INITIALIZER;
static struct kb_ctx *kb_fd[KB_FDS];            /* a file of /dev/mali0 opened as panfrost's */
#define KB_CTXS 8
static struct kb_ctx *kb_ctxs[KB_CTXS];         /* the contexts, for munmap() */
static struct kb_ctx *kb_syncfd[KB_FDS];        /* an eventfd that is a sync file of a context's */

static struct kb_ctx *
ctx_of(int fd)
{
	return fd >= 0 && fd < KB_FDS ? __atomic_load_n(&kb_fd[fd], __ATOMIC_ACQUIRE) : NULL;
}

/* --- the GPU's properties ----------------------------------------------------------------------------------- */

static int
read_props(struct kb_ctx *c)
{
	struct kbase_ioctl_get_gpuprops gp = { 0 };
	int size = __real_ioctl(c->kfd, (int)KBASE_IOCTL_GET_GPUPROPS, &gp);

	if (size <= 0) {
		return -1;
	}
	uint8_t *b = calloc(1, (size_t)size);
	gp.buffer = (uint64_t)(uintptr_t)b;
	gp.size = (uint32_t)size;
	if (b == NULL || __real_ioctl(c->kfd, (int)KBASE_IOCTL_GET_GPUPROPS, &gp) < 0) {
		free(b);
		return -1;
	}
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
			c->props[key >> 2] = v;
		}
	}
	free(b);
	return 0;
}

#ifdef __aarch64__
static uint64_t
counter_freq(void)
{
	uint64_t f;
	__asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(f));
	return f;
}

static uint64_t
counter(void)
{
	uint64_t t;
	__asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r"(t) :: "memory");
	return t;
}
#else
/* (the host's tests: kbase_test.c) the monotonic clock in ns */
static uint64_t
counter_freq(void)
{
	return 1000000000u;
}

static uint64_t
counter(void)
{
	return times_now();
}
#endif

static int
get_param(struct kb_ctx *c, struct drm_panfrost_get_param *p)
{
	const uint64_t *r = c->props;
	uint64_t v;

	switch (p->param) {
	case DRM_PANFROST_PARAM_GPU_PROD_ID: v = r[KBASE_GPUPROP_RAW_GPU_ID] >> 16; break;
	case DRM_PANFROST_PARAM_GPU_REVISION: v = r[KBASE_GPUPROP_RAW_GPU_ID] & 0xffff; break;
	case DRM_PANFROST_PARAM_SHADER_PRESENT: v = r[KBASE_GPUPROP_RAW_SHADER_PRESENT]; break;
	case DRM_PANFROST_PARAM_TILER_PRESENT: v = r[KBASE_GPUPROP_RAW_TILER_PRESENT]; break;
	case DRM_PANFROST_PARAM_L2_PRESENT: v = r[KBASE_GPUPROP_RAW_L2_PRESENT]; break;
	case DRM_PANFROST_PARAM_STACK_PRESENT: v = r[KBASE_GPUPROP_RAW_STACK_PRESENT]; break;
	case DRM_PANFROST_PARAM_AS_PRESENT: v = r[KBASE_GPUPROP_RAW_AS_PRESENT]; break;
	case DRM_PANFROST_PARAM_JS_PRESENT: v = r[KBASE_GPUPROP_RAW_JS_PRESENT]; break;
	case DRM_PANFROST_PARAM_L2_FEATURES: v = r[KBASE_GPUPROP_RAW_L2_FEATURES]; break;
	case DRM_PANFROST_PARAM_CORE_FEATURES: v = r[KBASE_GPUPROP_RAW_CORE_FEATURES]; break;
	case DRM_PANFROST_PARAM_TILER_FEATURES: v = r[KBASE_GPUPROP_RAW_TILER_FEATURES]; break;
	case DRM_PANFROST_PARAM_MEM_FEATURES: v = r[KBASE_GPUPROP_RAW_MEM_FEATURES]; break;
	case DRM_PANFROST_PARAM_MMU_FEATURES: v = r[KBASE_GPUPROP_RAW_MMU_FEATURES]; break;
	case DRM_PANFROST_PARAM_THREAD_FEATURES: v = r[KBASE_GPUPROP_RAW_THREAD_FEATURES]; break;
	case DRM_PANFROST_PARAM_MAX_THREADS: v = r[KBASE_GPUPROP_RAW_THREAD_MAX_THREADS]; break;
	case DRM_PANFROST_PARAM_THREAD_MAX_WORKGROUP_SZ: v = r[KBASE_GPUPROP_RAW_THREAD_MAX_WORKGROUP_SIZE]; break;
	case DRM_PANFROST_PARAM_THREAD_MAX_BARRIER_SZ: v = r[KBASE_GPUPROP_RAW_THREAD_MAX_BARRIER_SIZE]; break;
	case DRM_PANFROST_PARAM_COHERENCY_FEATURES: v = r[KBASE_GPUPROP_RAW_COHERENCY_MODE]; break;
	case DRM_PANFROST_PARAM_TEXTURE_FEATURES0:
	case DRM_PANFROST_PARAM_TEXTURE_FEATURES1:
	case DRM_PANFROST_PARAM_TEXTURE_FEATURES2:
		v = r[KBASE_GPUPROP_RAW_TEXTURE_FEATURES_0 + (p->param - DRM_PANFROST_PARAM_TEXTURE_FEATURES0)];
		break;
	case DRM_PANFROST_PARAM_TEXTURE_FEATURES3: v = r[KBASE_GPUPROP_RAW_TEXTURE_FEATURES_3]; break;
	case DRM_PANFROST_PARAM_NR_CORE_GROUPS: v = r[KBASE_GPUPROP_COHERENCY_NUM_CORE_GROUPS]; break;
	case DRM_PANFROST_PARAM_THREAD_TLS_ALLOC: v = r[KBASE_GPUPROP_RAW_THREAD_TLS_ALLOC]; break;
	case DRM_PANFROST_PARAM_AFBC_FEATURES: v = 0; break;
	case DRM_PANFROST_PARAM_SYSTEM_TIMESTAMP: v = counter(); break;
	case DRM_PANFROST_PARAM_SYSTEM_TIMESTAMP_FREQUENCY: v = counter_freq(); break;
	case DRM_PANFROST_PARAM_ALLOWED_JM_CTX_PRIORITIES: v = 1u << PANFROST_JM_CTX_PRIORITY_MEDIUM; break;
	/* (no memory here is made COHERENT_SYSTEM, so the GPU does not see the CPU's caches even where it could) */
	case DRM_PANFROST_PARAM_SELECTED_COHERENCY: v = DRM_PANFROST_GPU_COHERENCY_NONE; break;
	case DRM_PANFROST_PARAM_DARWIN_USERPTR: v = !c->nouserptr; break;
	default:
		if (p->param >= DRM_PANFROST_PARAM_JS_FEATURES0 && p->param <= DRM_PANFROST_PARAM_JS_FEATURES15) {
			v = r[KBASE_GPUPROP_RAW_JS_FEATURES_0 + (p->param - DRM_PANFROST_PARAM_JS_FEATURES0)];
			break;
		}
		errno = EINVAL;
		return -1;
	}
	p->value = v;
	return 0;
}

/* --- jobs and their ends ------------------------------------------------------------------------------------- */

/* (lock held) the sync files whose jobs ended, written; the buffer objects closed and now idle, freed */
static void bo_free(struct kb_ctx *c, struct kb_bo *b);
static void tell_chain(struct kb_ctx *c, uint64_t jc);
static const uint32_t *cpu_of(struct kb_ctx *c, uint64_t va, uint64_t len);

static void
tell_done_locked(struct kb_ctx *c)
{
	for (uint32_t i = 0; i < c->nsf; i++) {
		struct kb_syncfile *s = &c->sf[i];
		if (s->fd >= 0 && !s->told && s->seq <= c->done) {
			const uint64_t one = 1;
			s->told = true;
			(void)!write(s->fd, &one, sizeof(one));
		}
	}
	uint32_t kept = 0;
	for (uint32_t i = 0; i < c->nclosing; i++) {
		const uint32_t h = c->closing[i];
		struct kb_bo *b = c->bo[h];
		if (b->last <= c->done) {
			c->bo[h] = NULL;
			bo_free(c, b);
		} else {
			c->closing[kept++] = h;
		}
	}
	c->nclosing = kept;
	pthread_cond_broadcast(&c->cv);
}

static void *
reader(void *arg)
{
	struct kb_ctx *c = arg;
	struct base_jd_event_v2 ev[16];

	for (;;) {
		struct pollfd p[2] = { { .fd = c->kfd, .events = POLLIN }, { .fd = c->stop, .events = POLLIN } };
		if (poll(p, 2, -1) < 0) {
			if (errno == EINTR) {
				continue;
			}
			say("poll of the GPU's events: %s", strerror(errno));
			return NULL;
		}
		if (p[1].revents) {
			return NULL;
		}
		const ssize_t n = read(c->kfd, ev, sizeof(ev));
		if (n < (ssize_t)sizeof(ev[0])) {
			continue;
		}
		pthread_mutex_lock(&c->lock);
		for (ssize_t i = 0; i < n / (ssize_t)sizeof(ev[0]); i++) {
			if (ev[i].atom_number == KB_STAY_ATOM) {
				/* (bo_userptr()'s job, whose event comes only where it failed: that call tells) */
				say("the job that keeps the process's memory mapped ended with event 0x%x", ev[i].event_code);
				continue;
			}
			const uint64_t seq = c->seq_of_atom[ev[i].atom_number];
			if (ev[i].event_code != BASE_JD_EVENT_DONE && c->faults++ < 16) {
				say("job %llu (atom %u) ended with event 0x%x", (unsigned long long)seq, ev[i].atom_number,
				    ev[i].event_code);
				tell_chain(c, c->jc_of_atom[ev[i].atom_number]);
			}
			if (c->trace) {
				say("end of job %llu: 0x%x", (unsigned long long)seq, ev[i].event_code);
			}
			if (c->times) {
				times_end(c, ev[i].atom_number, times_now());
			}
			if (seq > c->done) {
				c->done = seq;
			}
		}
		tell_done_locked(c);
		pthread_mutex_unlock(&c->lock);
	}
}

/* (lock held) until job seq ended, or the absolute monotonic deadline (ns; INT64_MAX: none) passed: 0 or ETIME */
static int
wait_seq_locked(struct kb_ctx *c, uint64_t seq, int64_t deadline)
{
	while (c->done < seq) {
		if (deadline == INT64_MAX) {
			pthread_cond_wait(&c->cv, &c->lock);
			continue;
		}
		struct timespec ts = { .tv_sec = deadline / 1000000000, .tv_nsec = deadline % 1000000000 };
		if (deadline <= 0 || pthread_cond_timedwait(&c->cv, &c->lock, &ts) == ETIMEDOUT) {
			if (c->done < seq) {
				return ETIME;
			}
		}
	}
	return 0;
}

static struct kb_sync *
sync_of(struct kb_ctx *c, uint32_t h)
{
	return h != 0 && h < c->nsync && c->sync[h].used ? &c->sync[h] : NULL;
}

static int
submit(struct kb_ctx *c, struct drm_panfrost_submit *s)
{
	const uint32_t *in = (const uint32_t *)(uintptr_t)s->in_syncs;
	const uint32_t *bos = (const uint32_t *)(uintptr_t)s->bo_handles;

	pthread_mutex_lock(&c->lock);
	/* (the jobs before it end before it starts; a fence of another device's is not to be had here) */
	for (uint32_t i = 0; i < s->in_sync_count; i++) {
		if (sync_of(c, in[i]) == NULL) {
			pthread_mutex_unlock(&c->lock);
			errno = ENOENT;
			return -1;
		}
	}
	const uint64_t seq = ++c->sent;
	/* the atom's number is free again once the job 255 before it ended (its event read) */
	(void)wait_seq_locked(c, seq > 255 ? seq - 255 : 0, INT64_MAX);
	const uint8_t atom = (uint8_t)((seq - 1) % 255 + 1);
	struct base_jd_atom_v2 a = { 0 };
	a.jc = s->jc;
	a.atom_number = atom;
	a.udata.blob[0] = seq;
	a.core_req = (s->requirements & PANFROST_JD_REQ_FS) ? BASE_JD_REQ_FS :
	    BASE_JD_REQ_CS | BASE_JD_REQ_T | BASE_JD_REQ_COHERENT_GROUP;
	/* (a job's timestamp and cycle count: 0 without it) */
	if (s->requirements & PANFROST_JD_REQ_CYCLE_COUNT) {
		a.core_req |= BASE_JD_REQ_PERMON;
	}
	if (seq - 1 > c->done) {
		a.pre_dep[0].atom_id = (uint8_t)((seq - 2) % 255 + 1);
		a.pre_dep[0].dependency_type = BASE_JD_DEP_TYPE_ORDER;
	}
	c->seq_of_atom[atom] = seq;
	c->jc_of_atom[atom] = s->jc;
	if (c->times) {
		c->sent_at[atom] = times_now();
		c->fs_of_atom[atom] = (s->requirements & PANFROST_JD_REQ_FS) != 0;
	}
	if (c->trace) {
		say("job %llu: jc 0x%llx, %s, %u objects, %u in-syncs, out-sync %u, after atom %u", (unsigned long long)seq,
		    (unsigned long long)s->jc, (s->requirements & PANFROST_JD_REQ_FS) ? "fragment" : "vertex/compute",
		    s->bo_handle_count, s->in_sync_count, s->out_sync, a.pre_dep[0].atom_id);
	}
	for (uint32_t i = 0; i < s->bo_handle_count; i++) {
		if (bos[i] < c->nbo && c->bo[bos[i]] != NULL) {
			c->bo[bos[i]]->last = seq;
		}
	}
	struct kbase_ioctl_job_submit js = { .addr = (uint64_t)(uintptr_t)&a, .nr_atoms = 1, .stride = sizeof(a) };
	if (__real_ioctl(c->kfd, (int)KBASE_IOCTL_JOB_SUBMIT, &js) < 0) {
		const int e = errno;
		say("JOB_SUBMIT of job %llu: %s", (unsigned long long)seq, strerror(e));
		/* (none sent: the number is the one before's, done as soon as that is) */
		c->seq_of_atom[atom] = 0;
		if (c->done == seq - 1) {
			c->done = seq;
		}
		pthread_mutex_unlock(&c->lock);
		errno = e;
		return -1;
	}
	struct kb_sync *out = sync_of(c, s->out_sync);
	if (out != NULL) {
		out->fenced = true;
		out->seq = seq;
	}
	pthread_mutex_unlock(&c->lock);
	return 0;
}

/* --- buffer objects ------------------------------------------------------------------------------------------- */

static void
bo_free(struct kb_ctx *c, struct kb_bo *b)
{
	if (b->reserve != NULL) {
		/* (the process's memory: off the GPU and its pages let go, then kbase's mapping, which frees the import;
		 * the memory stays the process's) */
		uint64_t va = (uint64_t)(uintptr_t)b->reserve;
		struct kbase_ioctl_sticky_resource_map su = { .count = 1, .address = (uint64_t)(uintptr_t)&va };
		if (__real_ioctl(c->kfd, (int)KBASE_IOCTL_STICKY_RESOURCE_UNMAP, &su) < 0) {
			say("STICKY_RESOURCE_UNMAP of the process's memory at 0x%llx: %s", (unsigned long long)va,
			    strerror(errno));
		}
		(void)__real_munmap(b->reserve, b->size);
		free(b);
		return;
	}
	if (b->dmabuf >= 0) {
		/* (an import: off the GPU, then freed with its mapping) */
		struct kbase_ioctl_sticky_resource_map su = { .count = 1, .address = (uint64_t)(uintptr_t)&b->gpu_va };
		if (__real_ioctl(c->kfd, (int)KBASE_IOCTL_STICKY_RESOURCE_UNMAP, &su) < 0) {
			say("STICKY_RESOURCE_UNMAP of the import at 0x%llx: %s", (unsigned long long)b->gpu_va, strerror(errno));
		}
		__real_close(b->dmabuf);
	}
	if (!b->same_va) {
		struct kbase_ioctl_mem_free mf = { .gpu_addr = b->gpu_va };
		(void)__real_ioctl(c->kfd, (int)KBASE_IOCTL_MEM_FREE, &mf);
	}
	(void)__real_munmap(b->cpu != NULL ? b->cpu : (void *)(uintptr_t)b->gpu_va, b->size);
	free(b);
}

/* (lock held) the CPU's address of the GPU's va..va+len, or NULL */
static const uint32_t *
cpu_of(struct kb_ctx *c, uint64_t va, uint64_t len)
{
	for (uint32_t h = 1; h < c->nbo; h++) {
		const struct kb_bo *b = c->bo[h];
		if (b != NULL && b->cpu != NULL && va >= b->gpu_va && va + len <= b->gpu_va + b->size) {
			return (const uint32_t *)(b->cpu + (va - b->gpu_va));
		}
	}
	return NULL;
}

/* (lock held) a job chain that ended in a fault: each job's header (status, type, the address it faulted at) */
static void
tell_chain(struct kb_ctx *c, uint64_t jc)
{
	for (int n = 0; jc != 0 && n < 64; n++) {
		const uint32_t *j = cpu_of(c, jc, 32);
		if (j == NULL) {
			say("  job at 0x%llx: not in a mapped object", (unsigned long long)jc);
			return;
		}
		const uint64_t fault = j[2] | (uint64_t)j[3] << 32, next = j[6] | (uint64_t)j[7] << 32;
		if (j[0] != 1 || n == 0) {
			say("  job %d at 0x%llx: status 0x%x, type %u, index %u, deps 0x%x, fault at 0x%llx (%s)", n,
			    (unsigned long long)jc, j[0], (j[4] >> 1) & 0x7f, j[4] >> 16, j[5], (unsigned long long)fault,
			    fault == 0 ? "-" : cpu_of(c, fault, 4) != NULL ? "in an object" : "in no object mapped");
			if (j[0] != 1) {
				const uint32_t *f = fault != 0 ? cpu_of(c, fault & ~63ULL, 64) : NULL;
				for (int k = 0; f != NULL && k < 16; k += 8) {
					say("    0x%llx: %08x %08x %08x %08x %08x %08x %08x %08x",
					    (unsigned long long)((fault & ~63ULL) + k * 4), f[k], f[k + 1], f[k + 2],
					    f[k + 3], f[k + 4], f[k + 5], f[k + 6], f[k + 7]);
				}
				for (int k = 8; k < 32; k += 8) {
					say("    job+%d: %08x %08x %08x %08x %08x %08x %08x %08x", k * 4, j[k], j[k + 1],
					    j[k + 2], j[k + 3], j[k + 4], j[k + 5], j[k + 6], j[k + 7]);
				}
			}
		}
		jc = next;
	}
}

/* (lock held) a handle for b: the lowest free */
static uint32_t
bo_add_locked(struct kb_ctx *c, struct kb_bo *b)
{
	uint32_t h = 1;
	while (h < c->nbo && c->bo[h] != NULL) {
		h++;
	}
	if (h >= c->nbo) {
		const uint32_t n = c->nbo ? c->nbo * 2 : 256;
		c->bo = realloc(c->bo, n * sizeof(*c->bo));
		memset(c->bo + c->nbo, 0, (n - c->nbo) * sizeof(*c->bo));
		c->nbo = n;
	}
	c->bo[h] = b;
	return h;
}

static int
bo_create(struct kb_ctx *c, struct drm_panfrost_create_bo *cb)
{
	const uint64_t size = (cb->size + KB_PAGE - 1) & ~(KB_PAGE - 1);
	const bool heap = cb->flags & PANFROST_BO_HEAP, exec = !(cb->flags & PANFROST_BO_NOEXEC) && !heap;
	union kbase_ioctl_mem_alloc ma = { 0 };

	if (size == 0) {
		errno = EINVAL;
		return -1;
	}
	ma.in.va_pages = size / KB_PAGE;
	ma.in.commit_pages = size / KB_PAGE;
	/* (shareable within the GPU, as panfrost maps all its memory: else what a shader core wrote, the tiler, the
	 * texture unit's descriptor fetch and the next job of a chain may not see before the chain's end -- positions of
	 * an earlier draw binned, descriptors a copy job wrote read as nothing) */
	ma.in.flags = BASE_MEM_PROT_GPU_RD | BASE_MEM_COHERENT_LOCAL;
	if (heap) {
		/* (the tiler's heap: 2 MB, then 2 MB more at each fault of the GPU's past what is there) */
		ma.in.commit_pages = ma.in.va_pages < 512 ? ma.in.va_pages : 512;
		ma.in.extension = 512;
		ma.in.flags |= BASE_MEM_PROT_GPU_WR | BASE_MEM_GROW_ON_GPF | BASE_MEM_SAME_VA;
	} else if (exec) {
		/* (code: in the EXEC_VA zone, where the GPU may not write) */
		ma.in.flags |= BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_EX;
	} else {
		/* (a thread's local storage must not cross a 4 GB line, which panfrost's addresses, all under 4 GB, never
		 * do: which object is it is not said here, so none crosses one) */
		ma.in.flags |= BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA;
		if (size <= (1ULL << 32)) {
			ma.in.flags |= BASE_MEM_GPU_VA_SAME_4GB_PAGE;
		}
	}
	if ((cb->flags & PANFROST_BO_WB_MMAP) && !c->uncached) {
		ma.in.flags |= BASE_MEM_CACHED_CPU;
	}
	if (__real_ioctl(c->kfd, (int)KBASE_IOCTL_MEM_ALLOC, &ma) < 0) {
		const int e = errno;
		say("MEM_ALLOC of %llu KB (panfrost flags 0x%x): %s", (unsigned long long)(size >> 10), cb->flags,
		    strerror(e));
		errno = e == EINVAL ? ENOMEM : e;
		return -1;
	}
	/* SAME_VA: the GPU's address is where mmap() of the cookie puts it; the exec zone's, its own, mapped at it */
	void *cpu = __real_mmap(NULL, size, heap ? PROT_NONE : PROT_READ | PROT_WRITE, MAP_SHARED, c->kfd,
	    (off_t)ma.out.gpu_va);
	if (cpu == MAP_FAILED) {
		const int e = errno;
		struct kbase_ioctl_mem_free mf = { .gpu_addr = ma.out.gpu_va };
		say("mmap of %llu KB at 0x%llx: %s", (unsigned long long)(size >> 10), (unsigned long long)ma.out.gpu_va,
		    strerror(e));
		if (ma.out.gpu_va >= BASE_MEM_COOKIE_BASE * 2 || !(ma.in.flags & BASE_MEM_SAME_VA)) {
			(void)__real_ioctl(c->kfd, (int)KBASE_IOCTL_MEM_FREE, &mf);
		}
		errno = ENOMEM;
		return -1;
	}
	struct kb_bo *b = calloc(1, sizeof(*b));
	b->dmabuf = -1;
	b->size = size;
	b->flags = cb->flags;
	b->same_va = (ma.in.flags & BASE_MEM_SAME_VA) != 0;
	b->gpu_va = b->same_va ? (uint64_t)(uintptr_t)cpu : ma.out.gpu_va;
	b->cpu = heap ? NULL : cpu;

	pthread_mutex_lock(&c->lock);
	cb->handle = bo_add_locked(c, b);
	pthread_mutex_unlock(&c->lock);
	cb->offset = b->gpu_va;
	return 0;
}

static struct kb_bo *
bo_of(struct kb_ctx *c, uint32_t h)
{
	return h < c->nbo && c->bo[h] != NULL && !c->bo[h]->closed ? c->bo[h] : NULL;
}

/* (lock held) the open object of the dma-buf st names, or 0 */
static uint32_t
bo_of_dmabuf_locked(struct kb_ctx *c, const struct stat *st)
{
	for (uint32_t h = 1; h < c->nbo; h++) {
		const struct kb_bo *b = c->bo[h];
		if (b != NULL && !b->closed && b->dmabuf >= 0 && b->dmabuf_dev == st->st_dev && b->dmabuf_ino == st->st_ino) {
			return h;
		}
	}
	return 0;
}

/* PRIME_FD_TO_HANDLE: the dma-buf imported (UMM), mapped where kbase puts it, and kept on the GPU (sticky) */
static int
bo_import(struct kb_ctx *c, struct drm_prime_handle *p)
{
	struct stat st;
	if (fstat(p->fd, &st) < 0) {
		return -1;
	}
	pthread_mutex_lock(&c->lock);
	const uint32_t was = bo_of_dmabuf_locked(c, &st);
	pthread_mutex_unlock(&c->lock);
	if (was != 0) {
		p->handle = was;
		return 0;
	}
	int fd = p->fd;
	union kbase_ioctl_mem_import mi = { 0 };
	mi.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR |
	    BASE_MEM_COHERENT_LOCAL;
	mi.in.phandle = (uint64_t)(uintptr_t)&fd;
	mi.in.type = BASE_MEM_IMPORT_TYPE_UMM;
	if (__real_ioctl(c->kfd, (int)KBASE_IOCTL_MEM_IMPORT, &mi) < 0) {
		const int e = errno;
		say("MEM_IMPORT of a dma-buf (fd %d): %s", p->fd, strerror(e));
		errno = e;
		return -1;
	}
	const uint64_t size = mi.out.va_pages * KB_PAGE;
	if (!(mi.out.flags & BASE_MEM_NEED_MMAP)) {
		/* (a 32-bit process's: in kbase's custom zone, which nothing here maps) */
		struct kbase_ioctl_mem_free mf = { .gpu_addr = mi.out.gpu_va };
		say("MEM_IMPORT of a dma-buf: not a cookie (flags 0x%llx)", (unsigned long long)mi.out.flags);
		(void)__real_ioctl(c->kfd, (int)KBASE_IOCTL_MEM_FREE, &mf);
		errno = EINVAL;
		return -1;
	}
	void *cpu = __real_mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, c->kfd, (off_t)mi.out.gpu_va);
	if (cpu == MAP_FAILED) {
		const int e = errno;
		struct kbase_ioctl_mem_free mf = { .gpu_addr = mi.out.gpu_va };
		say("mmap of an import of %llu KB: %s", (unsigned long long)(size >> 10), strerror(e));
		(void)__real_ioctl(c->kfd, (int)KBASE_IOCTL_MEM_FREE, &mf);
		errno = e;
		return -1;
	}
	uint64_t gpu_va = (uint64_t)(uintptr_t)cpu;
	struct kbase_ioctl_sticky_resource_map sm = { .count = 1, .address = (uint64_t)(uintptr_t)&gpu_va };
	if (__real_ioctl(c->kfd, (int)KBASE_IOCTL_STICKY_RESOURCE_MAP, &sm) < 0) {
		const int e = errno;
		say("STICKY_RESOURCE_MAP of an import at 0x%llx: %s", (unsigned long long)gpu_va, strerror(e));
		(void)__real_munmap(cpu, size);
		errno = e;
		return -1;
	}
	const int keep = __real_fcntl(p->fd, F_DUPFD_CLOEXEC, 0);
	if (keep < 0) {
		const int e = errno;
		(void)__real_ioctl(c->kfd, (int)KBASE_IOCTL_STICKY_RESOURCE_UNMAP, &sm);
		(void)__real_munmap(cpu, size);
		errno = e;
		return -1;
	}
	struct kb_bo *b = calloc(1, sizeof(*b));
	b->gpu_va = gpu_va;
	b->cpu = cpu;
	b->size = size;
	b->flags = PANFROST_BO_NOEXEC | PANFROST_BO_WB_MMAP;
	b->same_va = true;
	b->dmabuf = keep;
	b->dmabuf_dev = st.st_dev;
	b->dmabuf_ino = st.st_ino;

	pthread_mutex_lock(&c->lock);
	const uint32_t raced = bo_of_dmabuf_locked(c, &st);
	p->handle = raced != 0 ? raced : bo_add_locked(c, b);
	pthread_mutex_unlock(&c->lock);
	if (raced != 0) {
		/* (imported meanwhile by another thread: that one) */
		bo_free(c, b);
	}
	if (c->trace) {
		say("import %u: %llu KB at 0x%llx", p->handle, (unsigned long long)(size >> 10), (unsigned long long)gpu_va);
	}
	return 0;
}

/*
 * DARWIN_USERPTR: an object of the process's own memory, whole pages, which the GPU reads and writes in place: kbase's
 * import of a user buffer (CPU-cached, as kbase takes one). In a 64-bit process the GPU's address is where mmap() of
 * the import's cookie puts it, a range of its own that the CPU does not reach (PROT_NONE); the CPU reaches the memory
 * at its own address.
 *
 * Kept mapped on the GPU from here to its free, so that no job has to name it. Without the system's coherency kbase
 * pins a user buffer's pages only for a job that names it, from the process that submits it: a sticky resource's map
 * alone finds none pinned (kbase_map_external_resource with no mm). So a job of kbase's own (SOFT_EXT_RES_MAP) names
 * it among its external resources, which pins the pages in this process, and maps it to stay; its event comes only if
 * it failed. STICKY_RESOURCE_MAP then takes one more reference of the stay, which also tells it is there (it fails
 * where none is), and is not let go: kbase's STICKY_RESOURCE_UNMAP is a forced release, which ends the stay with
 * every reference at once, so bo_free()'s one ends it.
 */
static int
bo_userptr(struct kb_ctx *c, struct drm_panfrost_darwin_userptr *u)
{
	if (u->size == 0 || ((u->ptr | u->size) & (KB_PAGE - 1)) != 0 || u->flags != 0) {
		errno = EINVAL;
		return -1;
	}
	struct base_mem_import_user_buffer ub = { .ptr = u->ptr, .length = u->size };
	union kbase_ioctl_mem_import mi = { 0 };
	mi.in.flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR | BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR |
	    BASE_MEM_COHERENT_LOCAL | BASE_MEM_CACHED_CPU;
	mi.in.phandle = (uint64_t)(uintptr_t)&ub;
	mi.in.type = BASE_MEM_IMPORT_TYPE_USER_BUFFER;
	if (__real_ioctl(c->kfd, (int)KBASE_IOCTL_MEM_IMPORT, &mi) < 0) {
		const int e = errno;
		say("MEM_IMPORT of %llu KB of the process's memory: %s", (unsigned long long)(u->size >> 10), strerror(e));
		errno = e;
		return -1;
	}
	const uint64_t size = mi.out.va_pages * KB_PAGE;
	if (!(mi.out.flags & BASE_MEM_NEED_MMAP)) {
		/* (a 32-bit process's: in kbase's custom zone, which nothing here maps) */
		struct kbase_ioctl_mem_free mf = { .gpu_addr = mi.out.gpu_va };
		say("MEM_IMPORT of the process's memory: not a cookie (flags 0x%llx)", (unsigned long long)mi.out.flags);
		(void)__real_ioctl(c->kfd, (int)KBASE_IOCTL_MEM_FREE, &mf);
		errno = EINVAL;
		return -1;
	}
	void *reserve = __real_mmap(NULL, size, PROT_NONE, MAP_SHARED, c->kfd, (off_t)mi.out.gpu_va);
	if (reserve == MAP_FAILED) {
		const int e = errno;
		struct kbase_ioctl_mem_free mf = { .gpu_addr = mi.out.gpu_va };
		say("mmap of an import of %llu KB of the process's memory: %s", (unsigned long long)(size >> 10), strerror(e));
		(void)__real_ioctl(c->kfd, (int)KBASE_IOCTL_MEM_FREE, &mf);
		errno = e;
		return -1;
	}
	uint64_t va = (uint64_t)(uintptr_t)reserve;
	struct base_external_resource_list stay = { .count = 1, .ext_res = { { .ext_resource = va } } };
	struct base_jd_atom_v2 a = { 0 };
	a.jc = (uint64_t)(uintptr_t)&stay;
	a.extres_list = (uint64_t)(uintptr_t)&stay.ext_res[0];
	a.nr_extres = 1;
	a.core_req = BASE_JD_REQ_SOFT_EXT_RES_MAP | BASE_JD_REQ_EXTERNAL_RESOURCES | BASE_JD_REQ_EVENT_ONLY_ON_FAILURE;
	a.atom_number = KB_STAY_ATOM;
	struct kbase_ioctl_job_submit js = { .addr = (uint64_t)(uintptr_t)&a, .nr_atoms = 1, .stride = sizeof(a) };
	struct kbase_ioctl_sticky_resource_map sm = { .count = 1, .address = (uint64_t)(uintptr_t)&va };
	pthread_mutex_lock(&c->stay);
	const bool kept = __real_ioctl(c->kfd, (int)KBASE_IOCTL_JOB_SUBMIT, &js) == 0 &&
	    __real_ioctl(c->kfd, (int)KBASE_IOCTL_STICKY_RESOURCE_MAP, &sm) == 0;
	const int e = errno;
	pthread_mutex_unlock(&c->stay);
	if (!kept) {
		say("keeping %llu KB of the process's memory on the GPU: %s", (unsigned long long)(size >> 10), strerror(e));
		(void)__real_ioctl(c->kfd, (int)KBASE_IOCTL_STICKY_RESOURCE_UNMAP, &sm);
		(void)__real_munmap(reserve, size);
		errno = e;
		return -1;
	}
	struct kb_bo *b = calloc(1, sizeof(*b));
	b->gpu_va = va;
	b->cpu = (uint8_t *)(uintptr_t)u->ptr;
	b->size = size;
	b->flags = PANFROST_BO_NOEXEC | PANFROST_BO_WB_MMAP;
	b->same_va = true;
	b->dmabuf = -1;
	b->reserve = reserve;
	pthread_mutex_lock(&c->lock);
	u->handle = bo_add_locked(c, b);
	pthread_mutex_unlock(&c->lock);
	u->offset = va;
	if (c->trace) {
		say("the process's memory %u: %llu KB at 0x%llx, the GPU's at 0x%llx", u->handle,
		    (unsigned long long)(size >> 10), (unsigned long long)u->ptr, (unsigned long long)va);
	}
	return 0;
}

/* the CPU's lines of p..p+len cleaned to memory, and for invalidate then dropped (the process's memory's SYNC_BO) */
static void
cpu_lines(const uint8_t *p, uint64_t len, bool invalidate)
{
#if defined(__aarch64__)
	uint64_t ctr;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	const uintptr_t line = 4u << ((ctr >> 16) & 0xf);
	const uintptr_t end = (uintptr_t)p + len;
	for (uintptr_t at = (uintptr_t)p & ~(line - 1); at < end; at += line) {
		if (invalidate) {
			__asm__ volatile("dc civac, %0" : : "r"(at) : "memory");
		} else {
			__asm__ volatile("dc cvac, %0" : : "r"(at) : "memory");
		}
	}
	__asm__ volatile("dsb sy" : : : "memory");
#else
	/* (a host's test: its caches are coherent with its devices) */
	(void)p, (void)len, (void)invalidate;
	__sync_synchronize();
#endif
}

/* PRIME_HANDLE_TO_FD: an import's dma-buf; kbase's own memory has none */
static int
bo_export(struct kb_ctx *c, struct drm_prime_handle *p)
{
	pthread_mutex_lock(&c->lock);
	const struct kb_bo *b = bo_of(c, p->handle);
	const int keep = b != NULL ? b->dmabuf : -1;
	const int fd = keep >= 0 ? __real_fcntl(keep, (p->flags & DRM_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD, 0) : -1;
	const int e = errno;
	pthread_mutex_unlock(&c->lock);
	if (b == NULL || keep < 0) {
		errno = b == NULL ? ENOENT : EOPNOTSUPP;
		return -1;
	}
	if (fd < 0) {
		errno = e;
		return -1;
	}
	p->fd = fd;
	return 0;
}

/* SYNC_BO: each range of a CPU-cached object cleaned to memory (MSYNC), and for an invalidation then dropped from the
 * CPU's caches (CSYNC); kbase does nothing for an object not cached on the CPU, and nothing is done for the heap, which
 * the CPU never maps */
static int
sync_bo(struct kb_ctx *c, const struct drm_panfrost_sync_bo *s)
{
	const struct drm_panfrost_bo_sync_op *op = (const void *)(uintptr_t)s->ops;
	for (uint32_t i = 0; i < s->op_count; i++) {
		pthread_mutex_lock(&c->lock);
		const struct kb_bo *b = bo_of(c, op[i].handle);
		const uint64_t gpu_va = b != NULL ? b->gpu_va : 0, size = b != NULL ? b->size : 0;
		uint8_t *const cpu = b != NULL ? b->cpu : NULL;
		const bool user = b != NULL && b->reserve != NULL;
		pthread_mutex_unlock(&c->lock);
		if (b == NULL) {
			errno = ENOENT;
			return -1;
		}
		if ((uint64_t)op[i].offset + op[i].size > size || op[i].type > PANFROST_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE) {
			errno = EINVAL;
			return -1;
		}
		if (c->trace) {
			say("sync_bo %u: %s of %u bytes at +%u", op[i].handle,
			    op[i].type == PANFROST_BO_SYNC_CPU_CACHE_FLUSH ? "clean" : "clean and invalidate", op[i].size,
			    op[i].offset);
		}
		if (op[i].size == 0 || cpu == NULL) {
			continue;
		}
		if (user) {
			cpu_lines(cpu + op[i].offset, op[i].size, op[i].type == PANFROST_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE);
			continue;
		}
		struct kbase_ioctl_mem_sync ms = {
			.handle = gpu_va, .user_addr = (uint64_t)(uintptr_t)(cpu + op[i].offset), .size = op[i].size,
			.type = BASE_SYNCSET_OP_MSYNC,
		};
		if (__real_ioctl(c->kfd, (int)KBASE_IOCTL_MEM_SYNC, &ms) < 0) {
			return -1;
		}
		if (op[i].type == PANFROST_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE) {
			ms.type = BASE_SYNCSET_OP_CSYNC;
			if (__real_ioctl(c->kfd, (int)KBASE_IOCTL_MEM_SYNC, &ms) < 0) {
				return -1;
			}
		}
	}
	return 0;
}

/* --- sync objects --------------------------------------------------------------------------------------------- */

static int
sync_create(struct kb_ctx *c, struct drm_syncobj_create *sc)
{
	pthread_mutex_lock(&c->lock);
	uint32_t h = 1;
	while (h < c->nsync && c->sync[h].used) {
		h++;
	}
	if (h >= c->nsync) {
		const uint32_t n = c->nsync ? c->nsync * 2 : 256;
		c->sync = realloc(c->sync, n * sizeof(*c->sync));
		memset(c->sync + c->nsync, 0, (n - c->nsync) * sizeof(*c->sync));
		c->nsync = n;
	}
	c->sync[h] = (struct kb_sync){ .used = true, .fenced = (sc->flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0, .seq = 0 };
	pthread_mutex_unlock(&c->lock);
	sc->handle = h;
	return 0;
}

static int64_t
now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static int
sync_wait(struct kb_ctx *c, struct drm_syncobj_wait *w)
{
	const uint32_t *h = (const uint32_t *)(uintptr_t)w->handles;
	const bool all = w->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
	const bool for_submit = w->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
	const bool available = w->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE;    /* (a fence, ended or not) */
	const int64_t deadline = w->timeout_nsec;
	int r = 0;

	pthread_mutex_lock(&c->lock);
	for (;;) {
		uint32_t ready = 0, first = UINT32_MAX;
		uint64_t need = 0;
		bool unfenced = false;
		for (uint32_t i = 0; i < w->count_handles; i++) {
			const struct kb_sync *s = sync_of(c, h[i]);
			if (s == NULL) {
				r = ENOENT;
				goto out;
			}
			if (!s->fenced) {
				if (!for_submit) {
					r = EINVAL;
					goto out;
				}
				unfenced = true;
				continue;
			}
			if (available || s->seq <= c->done) {
				ready++;
				if (first == UINT32_MAX) {
					first = i;
				}
			} else if (need == 0 || s->seq < need) {
				need = s->seq;
			}
		}
		if (all ? ready == w->count_handles : ready != 0) {
			w->first_signaled = first;
			goto out;
		}
		/* (a fence yet to come: woken when any job ends, or a submit fences it -- the broadcast of either) */
		if (deadline <= now_ns()) {
			r = ETIME;
			goto out;
		}
		if (need != 0 && !unfenced) {
			if (wait_seq_locked(c, all ? need : need, deadline) == ETIME) {
				r = ETIME;
				goto out;
			}
		} else {
			struct timespec ts = { .tv_sec = deadline / 1000000000, .tv_nsec = deadline % 1000000000 };
			if (deadline == INT64_MAX) {
				pthread_cond_wait(&c->cv, &c->lock);
			} else {
				(void)pthread_cond_timedwait(&c->cv, &c->lock, &ts);
			}
		}
	}
out:
	pthread_mutex_unlock(&c->lock);
	if (r != 0) {
		errno = r;
		return -1;
	}
	return 0;
}

static int
sync_array(struct kb_ctx *c, struct drm_syncobj_array *a, bool signal)
{
	const uint32_t *h = (const uint32_t *)(uintptr_t)a->handles;

	pthread_mutex_lock(&c->lock);
	for (uint32_t i = 0; i < a->count_handles; i++) {
		struct kb_sync *s = sync_of(c, h[i]);
		if (s == NULL) {
			pthread_mutex_unlock(&c->lock);
			errno = ENOENT;
			return -1;
		}
		s->fenced = signal;
		s->seq = 0;
	}
	pthread_cond_broadcast(&c->cv);
	pthread_mutex_unlock(&c->lock);
	return 0;
}

/* (lock held) fd, an eventfd, a sync file of job seq: written once the job ended (told: it has been) */
static void
syncfile_add_locked(struct kb_ctx *c, int fd, uint64_t seq, bool told)
{
	uint32_t i = 0;
	while (i < c->nsf && c->sf[i].fd >= 0) {
		i++;
	}
	if (i >= c->nsf) {
		const uint32_t n = c->nsf ? c->nsf * 2 : 64;
		c->sf = realloc(c->sf, n * sizeof(*c->sf));
		for (uint32_t k = c->nsf; k < n; k++) {
			c->sf[k].fd = -1;
		}
		c->nsf = n;
	}
	c->sf[i] = (struct kb_syncfile){ .fd = fd, .seq = seq, .told = told };
	__atomic_store_n(&kb_syncfd[fd], c, __ATOMIC_RELEASE);
	tell_done_locked(c);
}

/* (lock held) a new sync file of job seq: an eventfd, written at once if the job already ended */
static int
syncfile_new_locked(struct kb_ctx *c, uint64_t seq)
{
	const int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (fd < 0) {
		return -1;
	}
	if (fd >= KB_FDS) {
		__real_close(fd);
		errno = EMFILE;
		return -1;
	}
	syncfile_add_locked(c, fd, seq, false);
	return fd;
}

static struct kb_syncfile *
syncfile_of_locked(struct kb_ctx *c, int fd)
{
	for (uint32_t i = 0; i < c->nsf; i++) {
		if (c->sf[i].fd == fd) {
			return &c->sf[i];
		}
	}
	return NULL;
}

static int
sync_to_fd(struct kb_ctx *c, struct drm_syncobj_handle *a)
{
	if (!(a->flags & DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE)) {
		/* (an fd of the sync object itself: for another process; none here) */
		errno = EOPNOTSUPP;
		return -1;
	}
	pthread_mutex_lock(&c->lock);
	const struct kb_sync *s = sync_of(c, a->handle);
	if (s == NULL || !s->fenced) {
		pthread_mutex_unlock(&c->lock);
		errno = s == NULL ? ENOENT : EINVAL;
		return -1;
	}
	const int fd = syncfile_new_locked(c, s->seq);
	pthread_mutex_unlock(&c->lock);
	if (fd < 0) {
		return -1;
	}
	a->fd = fd;
	return 0;
}

static int
fd_to_sync(struct kb_ctx *c, struct drm_syncobj_handle *a)
{
	if (!(a->flags & DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE)) {
		errno = EOPNOTSUPP;
		return -1;
	}
	pthread_mutex_lock(&c->lock);
	struct kb_sync *s = sync_of(c, a->handle);
	const struct kb_syncfile *f = a->fd >= 0 && a->fd < KB_FDS && kb_syncfd[a->fd] == c ?
	    syncfile_of_locked(c, a->fd) : NULL;
	if (s == NULL || (f == NULL && a->fd != -1)) {
		pthread_mutex_unlock(&c->lock);
		if (s != NULL) {
			say("a sync file not of this GPU's (fd %d) imported", a->fd);
		}
		errno = s == NULL ? ENOENT : EINVAL;
		return -1;
	}
	s->fenced = true;
	s->seq = f != NULL ? f->seq : 0;        /* (fd -1: a signaled one) */
	pthread_cond_broadcast(&c->cv);
	pthread_mutex_unlock(&c->lock);
	return 0;
}

/* a sync file's own ioctls: merge (the later job's: they end in order) and its state */
static int
syncfile_ioctl(struct kb_ctx *c, int fd, unsigned req, void *arg)
{
	pthread_mutex_lock(&c->lock);
	const struct kb_syncfile *f = syncfile_of_locked(c, fd);
	if (f == NULL) {
		pthread_mutex_unlock(&c->lock);
		errno = EINVAL;
		return -1;
	}
	if (req == SYNC_IOC_MERGE) {
		struct sync_merge_data *m = arg;
		const struct kb_syncfile *g = m->fd2 >= 0 && m->fd2 < KB_FDS && kb_syncfd[m->fd2] == c ?
		    syncfile_of_locked(c, m->fd2) : NULL;
		if (g == NULL) {
			pthread_mutex_unlock(&c->lock);
			errno = EINVAL;
			return -1;
		}
		const uint64_t seq = f->seq > g->seq ? f->seq : g->seq;
		const int n = syncfile_new_locked(c, seq);
		pthread_mutex_unlock(&c->lock);
		if (n < 0) {
			return -1;
		}
		m->fence = n;
		return 0;
	}
	if (req == SYNC_IOC_FILE_INFO) {
		struct sync_file_info *i = arg;
		snprintf(i->name, sizeof(i->name), "darwin-kbase %llu", (unsigned long long)f->seq);
		i->status = f->seq <= c->done ? 1 : 0;
		i->num_fences = 0;
		pthread_mutex_unlock(&c->lock);
		return 0;
	}
	pthread_mutex_unlock(&c->lock);
	errno = ENOTTY;
	return -1;
}

/* --- the device ------------------------------------------------------------------------------------------------ */

static struct kb_ctx *
ctx_new(int fd)
{
	const int kfd = __real_fcntl(fd, F_DUPFD_CLOEXEC, 0);
	if (kfd < 0) {
		return NULL;
	}
	struct kbase_ioctl_version_check vc = { .major = KBASE_UK_MAJOR, .minor = KBASE_UK_MINOR };
	struct kbase_ioctl_set_flags sf = { .create_flags = 0 };

	if (__real_ioctl(kfd, (int)KBASE_IOCTL_VERSION_CHECK, &vc) < 0 || vc.major != KBASE_UK_MAJOR) {
		say("kbase's interface is %u.%u, not %u.x", vc.major, vc.minor, KBASE_UK_MAJOR);
		__real_close(kfd);
		return NULL;
	}
	if (__real_ioctl(kfd, (int)KBASE_IOCTL_SET_FLAGS, &sf) < 0) {
		say("SET_FLAGS: %s", strerror(errno));
		__real_close(kfd);
		return NULL;
	}
	/* (the tracking page: its mapping makes the context this process's -- no allocation before) */
	if (__real_mmap(NULL, KB_PAGE, PROT_NONE, MAP_SHARED, kfd, (off_t)BASE_MEM_MAP_TRACKING_HANDLE) == MAP_FAILED) {
		say("the tracking page: %s", strerror(errno));
		__real_close(kfd);
		return NULL;
	}
	struct kb_ctx *c = calloc(1, sizeof(*c));
	c->kfd = kfd;
	c->refs = 1;
	c->trace = getenv("DARWIN_KBASE_TRACE") != NULL;
	c->uncached = getenv("DARWIN_KBASE_UNCACHED") != NULL;
	c->nouserptr = getenv("DARWIN_KBASE_NOUSERPTR") != NULL;
	c->times = getenv("DARWIN_KBASE_TIMES") != NULL;
	pthread_mutex_init(&c->lock, NULL);
	pthread_mutex_init(&c->stay, NULL);
	pthread_condattr_t ca;
	pthread_condattr_init(&ca);
	pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
	pthread_cond_init(&c->cv, &ca);
	if (read_props(c) != 0) {
		say("GET_GPUPROPS: %s", strerror(errno));
		__real_close(kfd);
		free(c);
		return NULL;
	}
	struct kbase_ioctl_mem_exec_init ei = { .va_pages = KB_EXEC_PAGES };
	c->exec_zone = __real_ioctl(kfd, (int)KBASE_IOCTL_MEM_EXEC_INIT, &ei) == 0;
	if (!c->exec_zone) {
		say("EXEC_VA's zone: %s (code where SAME_VA puts it)", strerror(errno));
	}
	c->stop = eventfd(0, EFD_CLOEXEC);
	pthread_create(&c->reader, NULL, reader, c);
	pthread_mutex_lock(&kb_lock);
	for (int i = 0; i < KB_CTXS; i++) {
		if (kb_ctxs[i] == NULL) {
			kb_ctxs[i] = c;
			break;
		}
	}
	pthread_mutex_unlock(&kb_lock);
	say("Mali 0x%llx (GPU_ID 0x%llx, cores 0x%llx) through kbase %u.%u as panfrost 1.%d",
	    (unsigned long long)c->props[KBASE_GPUPROP_PRODUCT_ID], (unsigned long long)c->props[KBASE_GPUPROP_RAW_GPU_ID],
	    (unsigned long long)c->props[KBASE_GPUPROP_RAW_SHADER_PRESENT], vc.major, vc.minor, KB_MINOR);
	return c;
}

/* (kb_lock held) the last fd of it closed: the jobs waited for, the reader ended, all freed */
static void
ctx_drop_locked(struct kb_ctx *c)
{
	if (--c->refs > 0) {
		return;
	}
	for (int i = 0; i < KB_CTXS; i++) {
		if (kb_ctxs[i] == c) {
			kb_ctxs[i] = NULL;
		}
	}
	pthread_mutex_lock(&c->lock);
	(void)wait_seq_locked(c, c->sent, now_ns() + 2000000000LL);
	pthread_mutex_unlock(&c->lock);
	const uint64_t one = 1;
	(void)!write(c->stop, &one, sizeof(one));
	pthread_join(c->reader, NULL);
	for (uint32_t h = 1; h < c->nbo; h++) {
		if (c->bo[h] != NULL) {
			bo_free(c, c->bo[h]);
		}
	}
	for (uint32_t i = 0; i < c->nsf; i++) {
		if (c->sf[i].fd >= 0) {
			kb_syncfd[c->sf[i].fd] = NULL;  /* (the fd stays the caller's to close) */
		}
	}
	__real_close(c->stop);
	__real_close(c->kfd);
	free(c->bo);
	free(c->closing);
	free(c->sync);
	free(c->sf);
	free(c);
}

static int
version(struct drm_version *v)
{
	static const char name[] = "panfrost", date[] = "20180908", desc[] = "panfrost over kbase (Darwin)";
	v->version_major = 1;
	v->version_minor = KB_MINOR;
	v->version_patchlevel = 0;
#define PUT(f, s)                                                                       \
	do {                                                                            \
		if (v->f != NULL && v->f##_len > 0) {                                   \
			memcpy(v->f, s, v->f##_len < sizeof(s) ? v->f##_len : sizeof(s)); \
		}                                                                       \
		v->f##_len = sizeof(s) - 1;                                             \
	} while (0)
	PUT(name, name);
	PUT(date, date);
	PUT(desc, desc);
#undef PUT
	return 0;
}

static int
drm_ioctl(struct kb_ctx *c, unsigned req, void *arg)
{
	/* by the number alone: libdrm's structures may be longer than these headers' (drm_syncobj_handle's point), and
	 * only the part both have is read or written */
	if (_IOC_TYPE(req) != DRM_IOCTL_BASE) {
		errno = ENOTTY;
		return -1;
	}
	switch (_IOC_NR(req)) {
	case _IOC_NR(DRM_IOCTL_VERSION):
		return version(arg);
	case _IOC_NR(DRM_IOCTL_GET_CAP): {
		struct drm_get_cap *g = arg;
		g->value = g->capability == DRM_CAP_SYNCOBJ ? 1 : g->capability == DRM_CAP_PRIME ? DRM_PRIME_CAP_IMPORT : 0;
		return 0;
	}
	case _IOC_NR(DRM_IOCTL_PRIME_FD_TO_HANDLE):
		return bo_import(c, arg);
	case _IOC_NR(DRM_IOCTL_PRIME_HANDLE_TO_FD):
		return bo_export(c, arg);
	case _IOC_NR(DRM_IOCTL_PANFROST_DARWIN_USERPTR):
		return bo_userptr(c, arg);
	case _IOC_NR(DRM_IOCTL_PANFROST_GET_PARAM):
		return get_param(c, arg);
	case _IOC_NR(DRM_IOCTL_PANFROST_CREATE_BO):
		return bo_create(c, arg);
	case _IOC_NR(DRM_IOCTL_PANFROST_GET_BO_OFFSET):
	case _IOC_NR(DRM_IOCTL_PANFROST_MMAP_BO): {
		struct drm_panfrost_get_bo_offset *o = arg;     /* (the same layout as mmap_bo's) */
		pthread_mutex_lock(&c->lock);
		const struct kb_bo *b = bo_of(c, o->handle);
		if (b != NULL) {
			o->offset = _IOC_NR(req) == _IOC_NR(DRM_IOCTL_PANFROST_GET_BO_OFFSET) ? b->gpu_va : KB_OFFSET_BASE + o->handle * KB_PAGE;
		}
		pthread_mutex_unlock(&c->lock);
		if (b == NULL || (_IOC_NR(req) == _IOC_NR(DRM_IOCTL_PANFROST_MMAP_BO) && b->cpu == NULL)) {
			errno = b == NULL ? ENOENT : EINVAL;
			return -1;
		}
		return 0;
	}
	case _IOC_NR(DRM_IOCTL_PANFROST_WAIT_BO): {
		struct drm_panfrost_wait_bo *w = arg;
		pthread_mutex_lock(&c->lock);
		const struct kb_bo *b = bo_of(c, w->handle);
		int r = b == NULL ? ENOENT : 0;
		if (b != NULL && b->last > c->done) {
			r = w->timeout_ns <= 0 ? EBUSY : wait_seq_locked(c, b->last, w->timeout_ns) == ETIME ? ETIMEDOUT : 0;
		}
		pthread_mutex_unlock(&c->lock);
		if (r != 0) {
			errno = r;
			return -1;
		}
		return 0;
	}
	case _IOC_NR(DRM_IOCTL_PANFROST_MADVISE): {
		struct drm_panfrost_madvise *m = arg;
		m->retained = 1;
		return 0;
	}
	case _IOC_NR(DRM_IOCTL_PANFROST_SET_LABEL_BO):
		return 0;
	case _IOC_NR(DRM_IOCTL_PANFROST_QUERY_BO_INFO): {
		struct drm_panfrost_query_bo_info *q = arg;
		pthread_mutex_lock(&c->lock);
		const struct kb_bo *b = bo_of(c, q->handle);
		if (b != NULL) {
			q->create_flags = b->flags;
			q->extra_flags = b->dmabuf >= 0 || b->reserve != NULL ? DRM_PANFROST_BO_IS_IMPORTED : 0;
			q->pad = 0;
		}
		pthread_mutex_unlock(&c->lock);
		if (b == NULL) {
			errno = ENOENT;
			return -1;
		}
		return 0;
	}
	case _IOC_NR(DRM_IOCTL_PANFROST_SYNC_BO):
		return sync_bo(c, arg);
	case _IOC_NR(DRM_IOCTL_PANFROST_SUBMIT):
		return submit(c, arg);
	case _IOC_NR(DRM_IOCTL_GEM_CLOSE): {
		const struct drm_gem_close *g = arg;
		pthread_mutex_lock(&c->lock);
		struct kb_bo *b = bo_of(c, g->handle);
		int e = b == NULL ? ENOENT : 0;
		if (b != NULL && c->nclosing == c->closing_cap) {
			const uint32_t n = c->closing_cap ? c->closing_cap * 2 : 64;
			uint32_t *grown = realloc(c->closing, n * sizeof(*grown));
			if (grown == NULL) {
				e = ENOMEM;
			} else {
				c->closing = grown;
				c->closing_cap = n;
			}
		}
		if (e == 0) {
			b->closed = true;
			c->closing[c->nclosing++] = g->handle;
			tell_done_locked(c);            /* (freed now if idle) */
		}
		pthread_mutex_unlock(&c->lock);
		if (e != 0) {
			errno = e;
			return -1;
		}
		return 0;
	}
	case _IOC_NR(DRM_IOCTL_SYNCOBJ_CREATE):
		return sync_create(c, arg);
	case _IOC_NR(DRM_IOCTL_SYNCOBJ_DESTROY): {
		const struct drm_syncobj_destroy *d = arg;
		pthread_mutex_lock(&c->lock);
		struct kb_sync *s = sync_of(c, d->handle);
		if (s != NULL) {
			s->used = false;
		}
		pthread_mutex_unlock(&c->lock);
		if (s == NULL) {
			errno = ENOENT;
			return -1;
		}
		return 0;
	}
	case _IOC_NR(DRM_IOCTL_SYNCOBJ_WAIT):
		return sync_wait(c, arg);
	case _IOC_NR(DRM_IOCTL_SYNCOBJ_RESET):
		return sync_array(c, arg, false);
	case _IOC_NR(DRM_IOCTL_SYNCOBJ_SIGNAL):
		return sync_array(c, arg, true);
	case _IOC_NR(DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD):
		return sync_to_fd(c, arg);
	case _IOC_NR(DRM_IOCTL_SYNCOBJ_TRANSFER): {
		const struct drm_syncobj_transfer *t = arg;
		if (t->src_point != 0 || t->dst_point != 0) {
			errno = EINVAL;         /* (no timelines) */
			return -1;
		}
		pthread_mutex_lock(&c->lock);
		const struct kb_sync *from = sync_of(c, t->src_handle);
		struct kb_sync *to = sync_of(c, t->dst_handle);
		if (from != NULL && to != NULL) {
			to->fenced = from->fenced;
			to->seq = from->seq;
			pthread_cond_broadcast(&c->cv);
		}
		pthread_mutex_unlock(&c->lock);
		if (from == NULL || to == NULL) {
			errno = ENOENT;
			return -1;
		}
		return 0;
	}
	case _IOC_NR(DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE):
		return fd_to_sync(c, arg);
	default: {
		static unsigned told[32];
		static int ntold;
		bool seen = false;
		for (int i = 0; i < ntold; i++) {
			seen |= told[i] == req;
		}
		if (!seen && ntold < 32) {
			told[ntold++] = req;
			say("DRM ioctl 0x%x (nr 0x%x) is not done here", req, req & 0xff);
		}
		errno = EINVAL;
		return -1;
	}
	}
}

/* --- the C library's calls, wrapped ---------------------------------------------------------------------------- */

static bool
is_kbase_path(const char *path)
{
	return path != NULL && strcmp(path, KB_PATH) == 0;
}

/* (a file of /dev/mali0 just opened) a context of its own */
static int
adopt(int fd)
{
	if (fd < 0) {
		return fd;
	}
	if (fd >= KB_FDS) {
		__real_close(fd);
		errno = EMFILE;
		return -1;
	}
	struct kb_ctx *c = ctx_new(fd);
	if (c == NULL) {
		__real_close(fd);
		errno = ENODEV;
		return -1;
	}
	__atomic_store_n(&kb_fd[fd], c, __ATOMIC_RELEASE);
	return fd;
}

int
__wrap_open(const char *path, int flags, ...)
{
	mode_t mode = 0;
	if (flags & (O_CREAT | O_TMPFILE)) {
		va_list ap;
		va_start(ap, flags);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
	}
	const int fd = __real_open(path, flags, mode);
	return is_kbase_path(path) ? adopt(fd) : fd;
}

int
__wrap___open_2(const char *path, int flags)
{
	const int fd = __real___open_2(path, flags);
	return is_kbase_path(path) ? adopt(fd) : fd;
}

int
__wrap_openat(int dir, const char *path, int flags, ...)
{
	mode_t mode = 0;
	if (flags & (O_CREAT | O_TMPFILE)) {
		va_list ap;
		va_start(ap, flags);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
	}
	const int fd = __real_openat(dir, path, flags, mode);
	return is_kbase_path(path) ? adopt(fd) : fd;
}

/* (a new fd of the same file) the same context */
static int
share(int from, int fd)
{
	struct kb_ctx *c = ctx_of(from);
	if (fd >= 0 && fd < KB_FDS) {
		pthread_mutex_lock(&kb_lock);
		if (c != NULL) {
			c->refs++;
			kb_fd[fd] = c;
		} else if (from >= 0 && from < KB_FDS && kb_syncfd[from] != NULL) {
			/* (a sync file's copy: the same eventfd, of the same job) */
			struct kb_ctx *sc = kb_syncfd[from];
			pthread_mutex_lock(&sc->lock);
			const struct kb_syncfile *f = syncfile_of_locked(sc, from);
			if (f != NULL) {
				syncfile_add_locked(sc, fd, f->seq, f->told);
			}
			pthread_mutex_unlock(&sc->lock);
		}
		pthread_mutex_unlock(&kb_lock);
	}
	return fd;
}

int
__wrap_dup(int fd)
{
	return share(fd, __real_dup(fd));
}

int
__wrap_dup3(int fd, int to, int flags)
{
	return share(fd, __real_dup3(fd, to, flags));
}

int
__wrap_fcntl(int fd, int cmd, ...)
{
	va_list ap;
	va_start(ap, cmd);
	const long arg = va_arg(ap, long);
	va_end(ap);
	const int r = __real_fcntl(fd, cmd, arg);
	return cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC ? share(fd, r) : r;
}

int
__wrap_close(int fd)
{
	if (fd >= 0 && fd < KB_FDS) {
		struct kb_ctx *c = ctx_of(fd);
		if (c != NULL) {
			pthread_mutex_lock(&kb_lock);
			kb_fd[fd] = NULL;
			ctx_drop_locked(c);
			pthread_mutex_unlock(&kb_lock);
			return __real_close(fd);
		}
		struct kb_ctx *sc = __atomic_load_n(&kb_syncfd[fd], __ATOMIC_ACQUIRE);
		if (sc != NULL) {
			pthread_mutex_lock(&sc->lock);
			struct kb_syncfile *f = syncfile_of_locked(sc, fd);
			if (f != NULL) {
				f->fd = -1;
			}
			kb_syncfd[fd] = NULL;
			pthread_mutex_unlock(&sc->lock);
		}
	}
	return __real_close(fd);
}

int
__wrap_ioctl(int fd, int req, ...)
{
	va_list ap;
	va_start(ap, req);
	void *arg = va_arg(ap, void *);
	va_end(ap);
	struct kb_ctx *c = ctx_of(fd);
	if (c != NULL) {
		return drm_ioctl(c, (unsigned)req, arg);
	}
	if (fd >= 0 && fd < KB_FDS && (c = __atomic_load_n(&kb_syncfd[fd], __ATOMIC_ACQUIRE)) != NULL) {
		return syncfile_ioctl(c, fd, (unsigned)req, arg);
	}
	return __real_ioctl(fd, req, arg);
}

static void *
bo_mmap(struct kb_ctx *c, void *addr, size_t len, int flags, uint64_t off)
{
	/* a buffer object's: the mapping it has had since it was made */
	const uint32_t h = (uint32_t)((off - KB_OFFSET_BASE) / KB_PAGE);
	pthread_mutex_lock(&c->lock);
	const struct kb_bo *b = bo_of(c, h);
	void *at = b != NULL && b->cpu != NULL && len <= b->size ? b->cpu : NULL;
	pthread_mutex_unlock(&c->lock);
	if (at == NULL || (addr != NULL && (flags & MAP_FIXED) && addr != at)) {
		say("mmap of handle %u (%zu bytes at %p, flags 0x%x): not as it is mapped", h, len, addr, flags);
		errno = EINVAL;
		return MAP_FAILED;
	}
	return at;
}

void *
__wrap_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	struct kb_ctx *c = ctx_of(fd);
	if (c == NULL || (uint64_t)off < KB_OFFSET_BASE) {
		return __real_mmap(addr, len, prot, flags, fd, off);
	}
	return bo_mmap(c, addr, len, flags, (uint64_t)off);
}

void *
__wrap_mmap64(void *addr, size_t len, int prot, int flags, int fd, off64_t off)
{
	struct kb_ctx *c = ctx_of(fd);
	if (c == NULL || (uint64_t)off < KB_OFFSET_BASE) {
		return __real_mmap64(addr, len, prot, flags, fd, off);
	}
	return bo_mmap(c, addr, len, flags, (uint64_t)off);
}

int
__wrap_munmap(void *addr, size_t len)
{
	/* (a buffer object's mapping stays until it is freed; the process's own memory is its own to unmap) */
	bool ours = false;
	pthread_mutex_lock(&kb_lock);
	for (int i = 0; i < KB_CTXS && !ours; i++) {
		struct kb_ctx *c = kb_ctxs[i];
		if (c == NULL) {
			continue;
		}
		pthread_mutex_lock(&c->lock);
		for (uint32_t h = 1; h < c->nbo && !ours; h++) {
			ours = c->bo[h] != NULL && c->bo[h]->reserve == NULL && c->bo[h]->cpu == addr;
		}
		pthread_mutex_unlock(&c->lock);
	}
	pthread_mutex_unlock(&kb_lock);
	return ours ? 0 : __real_munmap(addr, len);
}

/* --- libdrm's listing of devices: /dev/mali0's, a platform device of panfrost's ---------------------------------- */

struct kb_device {
	drmDevice dev;
	drmPlatformBusInfo bus;
	drmPlatformDeviceInfo info;
	char *nodes[DRM_NODE_MAX];
	char *compatible[2];
	char render[sizeof(KB_PATH)];
	char compat[32];
};

static drmDevicePtr
kb_device(void)
{
	struct kb_device *d = calloc(1, sizeof(*d));
	strcpy(d->render, KB_PATH);
	strcpy(d->compat, "arm,mali-bifrost");
	d->nodes[DRM_NODE_RENDER] = d->render;
	d->compatible[0] = d->compat;
	d->info.compatible = d->compatible;
	strcpy(d->bus.fullname, "mali0");
	d->dev.nodes = d->nodes;
	d->dev.available_nodes = 1 << DRM_NODE_RENDER;
	d->dev.bustype = DRM_BUS_PLATFORM;
	d->dev.businfo.platform = &d->bus;
	d->dev.deviceinfo.platform = &d->info;
	return &d->dev;
}

static bool
kb_present(void)
{
	return access(KB_PATH, R_OK | W_OK) == 0 && getenv("DARWIN_KBASE_OFF") == NULL;
}

int
__wrap_drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max)
{
	int n = __real_drmGetDevices2(flags, devices, max);
	if (!kb_present()) {
		return n;
	}
	if (n < 0) {
		n = 0;  /* (no /dev/dri: Android's) */
	}
	if (devices == NULL) {
		return n + 1;
	}
	if (n < max) {
		devices[n] = kb_device();
		return n + 1;
	}
	return n;
}

static bool
is_kb_device(drmDevicePtr d)
{
	return d != NULL && d->bustype == DRM_BUS_PLATFORM && d->nodes != NULL &&
	    (d->available_nodes & (1 << DRM_NODE_RENDER)) && d->nodes[DRM_NODE_RENDER] != NULL &&
	    strcmp(d->nodes[DRM_NODE_RENDER], KB_PATH) == 0;
}

void
__wrap_drmFreeDevice(drmDevicePtr *d)
{
	if (d != NULL && is_kb_device(*d)) {
		free(*d);
		*d = NULL;
		return;
	}
	__real_drmFreeDevice(d);
}

void
__wrap_drmFreeDevices(drmDevicePtr devices[], int count)
{
	for (int i = 0; devices != NULL && i < count; i++) {
		if (is_kb_device(devices[i])) {
			free(devices[i]);
			devices[i] = NULL;
		}
	}
	__real_drmFreeDevices(devices, count);
}

int
__wrap_drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device)
{
	if (ctx_of(fd) != NULL) {
		*device = kb_device();
		return 0;
	}
	return __real_drmGetDevice2(fd, flags, device);
}

/* PanVK takes a Bifrost (v6, v7) only when told to; a kbase Mali of a phone's is what this library is for */
__attribute__((constructor)) static void
kb_init(void)
{
	if (kb_present()) {
		setenv("PAN_I_WANT_A_BROKEN_VULKAN_DRIVER", "1", 0);
	}
}

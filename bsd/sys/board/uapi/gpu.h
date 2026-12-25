/*
 * DarwinGPU's interface (iokit/Kernel/BoardGPU.cpp): Linux's msm DRM requests, as Mesa's freedreno and Turnip make
 * them, and the few that are Darwin's own. A program opens the service "DarwinGPU" and makes each request a call of its
 * user client: the selector is the request's number, its structure goes in and comes back as it is. A buffer's memory
 * is the client memory of the type that is its handle (what Linux does with mmap() on the device).
 *
 * The programs that speak it: Arcturus Engine (userland/arcturus/core/gpu.hpp) and the stand-in for
 * libdrm inside Mesa (userland/arcturus/compiler/mesa/darwin-drm). Both keep their own copies of what they use; the sizes
 * asserted at the end are the ones they assert too.
 */
#ifndef _UAPI_BOARD_GPU_H_
#define _UAPI_BOARD_GPU_H_

#include <stdint.h>

#define DARWIN_GPU_SERVICE      "DarwinGPU"

/* Linux's include/uapi/drm/msm_drm.h and drm.h: the requests' numbers and structures; 0x7a and up are ours. */
enum {
	kDrmGemClose            = 0x09,
	kMsmGetParam            = 0x40,
	kMsmSetParam            = 0x41,
	kMsmGemNew              = 0x42,
	kMsmGemInfo             = 0x43,
	kMsmGemCpuPrep          = 0x44,
	kMsmGemCpuFini          = 0x45,
	kMsmGemSubmit           = 0x46,
	kMsmWaitFence           = 0x47,
	kMsmGemMadvise          = 0x48,
	kMsmSubmitQueueNew      = 0x4a,
	kMsmSubmitQueueClose    = 0x4b,
	kMsmSubmitQueueQuery    = 0x4c,
	kDarwinPromise         = 0x79,         /* ours: a surface's drawing is on its way: the display waits for it */
	kDarwinBootProgress    = 0x7a,         /* ours: how far the window server's shaders are, for the boot screen's bar */
	kDarwinUserMemory      = 0x7b,         /* ours: pages of the caller's own as a buffer (Linux's userptr: darwin-metal, Turnip) */
	kDarwinHost            = 0x7c,         /* ours: pages of the caller's own memory as a buffer (Metal's no-copy buffers) */
	kDarwinGPUWorked       = 0x7d,         /* ours: how long the 3D core itself has worked, and on how many */
	kDarwinSurface         = 0x7e,         /* ours: an IOSurface's memory as a buffer */
	kDarwinShow            = 0x7f,         /* ours: pixels of the caller's onto the panel, to see a test's result */
};

struct msm_timespec {
	int64_t seconds, nanoseconds;           /* of the clock that goes on while the machine sleeps */
};
struct msm_param {
	uint32_t pipe, param;
	uint64_t value;
	uint32_t len, pad;
};
struct msm_gem_new {
	uint64_t size;
	uint32_t flags, handle;
};
struct msm_gem_info {
	uint32_t handle, info;
	uint64_t value;
	uint32_t len, pad;
};
struct msm_gem_cpu_prep {
	uint32_t handle, op;
	struct msm_timespec timeout;
};
struct msm_gem_submit_cmd {
	uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs;
	uint64_t relocs;
};
struct msm_gem_submit_bo {
	uint32_t flags, handle;
	uint64_t presumed;
};
struct msm_gem_submit {
	uint32_t flags, fence, nr_bos, nr_cmds;
	uint64_t bos, cmds;
	int32_t fence_fd;
	uint32_t queueid;
	uint64_t in_syncobjs, out_syncobjs;
	uint32_t nr_in_syncobjs, nr_out_syncobjs, syncobj_stride, pad;
};
struct msm_wait_fence {
	uint32_t fence, flags;
	struct msm_timespec timeout;
	uint32_t queueid;
};
struct msm_gem_madvise {
	uint32_t handle, madv, retained;
};
struct msm_submitqueue {
	uint32_t flags, prio, id;
};
struct msm_submitqueue_query {
	uint64_t data;
	uint32_t id, param, len, pad;
};
struct drm_gem_close {
	uint32_t handle, pad;
};
struct darwin_user_memory {
	uint64_t address, size;                 /* in the caller, in whole pages */
	uint32_t handle;                        /* back: the buffer */
	uint32_t flags;
};
/*
 * kDarwinHost: `bytes` of the caller's memory from `address` (both 4 KB aligned) as a buffer: the pages are wired and entered
 * into the GPU's address space for as long as the buffer is there, and pushed out of the cache before every submission that
 * names the buffer (the memory is the program's ordinary, cached memory). Back: the buffer.
 */
struct darwin_host {
	uint64_t address;
	uint64_t bytes;
	uint32_t handle;
	uint32_t flags;                         /* MSM_BO_GPU_READONLY, or 0 */
};
struct darwin_surface {
	uint32_t surface;                       /* the IOSurface's ID */
	uint32_t handle;                        /* kDarwinDescribe: no buffer is wanted; else, back: the buffer, */
	uint64_t size;                          /* how big it is, */
	uint32_t offset, rowBytes;              /* where the pixels start in it and how long a row of them is, */
	uint32_t width, height, pixelFormat, planes;    /* and what they are */
};
/*
 * kDarwinPromise: MADE 1: a submission of this client's that draws into the surface is still being recorded, and a swap that
 * comes before it is to wait for it. Taken for a surface that has been on the panel, and for GPU_PROMISES at a time: MADE
 * goes back 1, or 0 where it was not taken and the submission has to be given before the swap. MADE 0: given, or given up.
 * One that is never kept holds a swap up for SWAP_NEW_MS, and goes with its client.
 */
struct darwin_promise {
	uint32_t surface, made;
};
struct darwin_show {
	uint64_t pixels;
	uint32_t width, height, rowBytes, pad;
};
/* kDarwinBootProgress: DONE of EXPECTED of the window server's shaders, looked up or compiled before its first frame:
 * the bar under the boot logo (osfmk/console/video_console.c, darwin_boot_progress; nothing where there is none) */
struct darwin_boot_progress {
	uint32_t done, expected;
};
/*
 * kDarwinGPUWorked: the GPU's own side of a measurement a program makes with its own clock.
 *
 * A program timing this driver (userland/components/metal/src/metal_drv_test.m --time) can measure only wall
 * time: the whole of a draw, which is its own work, this ioctl, the submission, the core's
 * execution and the wait. Nothing it can reach says how much of that was the core -- and the
 * kernel has known all along, because bsd/dev/board/gpu/adreno_queue.c times every submission off
 * CP_ALWAYS_ON_COUNTER (19.2 ticks a microsecond) and until now only ever printed it. This
 * request hands the same three numbers to the program, so the subtraction happens where the
 * two halves are both in hand instead of in whoever reads the log afterwards.
 *
 * It RESETS what it reports, which is darwin_gpu_worked()'s own contract ("since this was
 * last asked") and is what makes it useful: a caller reads once to zero the counters, does the
 * work it wants to price, and reads again. Two consequences, and they are the whole of the
 * sharp edge: two programs asking at once each get a part of the truth, and the kernel's own
 * five-second report in submit() below shares the same counters -- so a boot that reads this
 * will see gaps in those lines, and that is expected rather than a fault.
 */
struct darwin_worked {
	uint64_t microseconds;                  /* the core's own time on the submissions counted here */
	uint32_t submissions;                   /* how many of them it timed; 0 means nothing finished since */
	uint32_t by[7];                         /* ... of which under 0.1, 0.25, 0.5, 1, 2, 4 ms, and longer */
};

#define kDarwinDescribe        0xffffffffu

#define MSM_INFO_GET_OFFSET     0
#define MSM_INFO_GET_IOVA       1
#define MSM_INFO_SET_NAME       2
#define MSM_INFO_SET_IOVA       4
#define MSM_INFO_GET_FLAGS      5
#define MSM_BO_GPU_READONLY     0x00000002
#define MSM_PREP_NOSYNC         0x04
#define MSM_SUBMIT_CMD_BUF      1
#define MSM_SUBMIT_FENCE_FD_OUT 0x20000000

#define MSM_SUBMIT_BO_READ      0x0001          /* a submission's buffer flags: read by it ... */
#define MSM_SUBMIT_BO_WRITE     0x0002          /* ... written by it */

#ifdef __cplusplus
#define DARWIN_GPU_ASSERT(e, why) static_assert(e, why)
#else
#define DARWIN_GPU_ASSERT(e, why) _Static_assert(e, why)
#endif
DARWIN_GPU_ASSERT(sizeof(struct msm_param) == 24 && sizeof(struct msm_gem_new) == 16 && sizeof(struct msm_gem_info) == 24,
    "msm_drm.h layout");
DARWIN_GPU_ASSERT(sizeof(struct msm_gem_submit_cmd) == 32 && sizeof(struct msm_gem_submit_bo) == 16 &&
    sizeof(struct msm_gem_submit) == 72, "msm_drm.h layout");
DARWIN_GPU_ASSERT(sizeof(struct msm_wait_fence) == 32, "msm_drm.h layout");
DARWIN_GPU_ASSERT(sizeof(struct darwin_surface) == 40, "darwin_surface layout");
#undef DARWIN_GPU_ASSERT

#endif /* _UAPI_BOARD_GPU_H_ */

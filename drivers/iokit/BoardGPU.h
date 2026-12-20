/*
 * What the files of DarwinGPU share (BoardGPU.cpp says what the driver does): a client's buffers, those given back
 * while the GPU still uses them and those kept for the next of their size, and the user client's class. The program's
 * half of the interface is include/uapi/board/gpu.h.
 */
#ifndef _IOKIT_BOARDGPU_H
#define _IOKIT_BOARDGPU_H

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/signal.h>
#include <sys/board/display.h>
#include <sys/board/cpu.h>
#include <sys/board/loader.h>
#include <sys/board/gpu.h>
#include <sys/board/uapi/gpu.h>

#include "MiniIOSurface.h"
#include <vm/vm_kern_xnu.h>             /* kmem_alloc for the allocation diagnostic (gemNew) */
extern "C" unsigned int vm_page_free_count, vm_page_wire_count;

struct gpu_buffer {
	IOMemoryDescriptor *            memory;         /* NULL: this handle is free */
	uint8_t *                       kernel;         /* where it is in the kernel */
	MiniIOSurface *                 surface;        /* whose memory it is, when not its own */
	bool                            client;         /* the client's own pages (no kernel view: out of the cache by their physical addresses) */
	uint64_t                        address;        /* the GPU's for it */
	uint64_t                        size;
	uint32_t                        flags;
	uint32_t                        seed;           /* the surface's when it was last pushed out of the cache, */
	uint64_t                        pushed;         /* ... and when that was */
	bool                            seen;           /* by the program: mapped, and from then on written by it */
	uint32_t                        fence;          /* the last submission that names it (0: none has) */
	uint64_t                        flushSize;      /* what of it is pushed out of the cache, when not all (0: all) */
	IOMemoryMap *                   map;            /* a kDarwinHost buffer's pages in the kernel (for the cache pushes) */
	uint32_t                        flushed;        /* the submission (fFlushes) that last looked at it for the cache: once a submission */
};

/*
 * A buffer given back while the GPU is still at it: its memory and its place in the GPU's
 * address space are kept until the submission is done, and nobody waits for that. (A window
 * server that makes a surface for every frame gives the last frame's back while the GPU draws
 * this one: waiting there, for all the GPU had been given, cost it some five milliseconds a
 * frame.)
 */
struct gpu_left {
	IOMemoryDescriptor *            memory;
	IOMemoryMap *                   map;            /* gpu_buffer's */
	MiniIOSurface *                 surface;
	bool                            client;
	uint64_t                        address, size;
	uint32_t                        fence, flags;
};
#define GPU_LEFT                64
/*
 * ...and as many as that again, and again, up to GPU_LEFT_MOST, rather than wait: with all GPU_LEFT taken the buffer given
 * back was waited for (up to a second, gGPULock let go), and the program's thread with it -- the window server's, which
 * gives back the textures of a frame as the frame completes: an application closing for the first time (its snapshot,
 * the blur's textures) filled the 64, and its completions stopped for 700-880 ms while the GPU went on drawing, each
 * frame after it reported in a burst (setc2, 26.11). Waited for only at GPU_LEFT_MOST.
 */
#define GPU_LEFT_MOST           4096

/*
 * A buffer of the program's own given back, and done with: kept, memory and place in the GPU's
 * address space, for the next one of the same size and kind. CoreAnimation makes a new texture to
 * draw a blur into for every frame of an animation with one (Search: 1082 x 1226, 6 MB with Mesa's
 * rounding), and gives them back only later, a score at a time; Mesa keeps what is given back for
 * a second and then lets it go. Each made afresh here took 2 to 3.5 ms of the window server's frame
 * (memory got, cleared, made write-combined, and entered page by page into the GPU's address
 * space). A buffer kept is given again as it is, not cleared: it was the same program's (Mesa's own
 * cache gives buffers back the same way). At most GPU_KEPT_BYTES are kept (the one kept longest
 * makes way), none for longer than GPU_KEPT_SECONDS. rc.jobs.fps, Search: 8 such textures made
 * slowly instead of 77, the window server's frames drawn in 6.8 ms instead of 9.3-10 (median).
 */
struct gpu_kept {
	IOMemoryDescriptor *            memory;         /* NULL: this place is free */
	uint8_t *                       kernel;
	uint64_t                        address, size, since;
	uint32_t                        flags;
};
#define GPU_KEPT                96
#define GPU_KEPT_BYTES          (192ull << 20)
#define GPU_KEPT_SECONDS        60              /* a buffer not asked for again in so long is let go */
#define GPU_KEEP_FROM           (16u << 10)     /* bytes: smaller ones are not worth it */

class DarwinGPUUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(DarwinGPUUserClient);

	task_t                  fTask;
	struct gpu_buffer *     fBuffers;               /* handle n is fBuffers[n - 1] */
	bool                    fClosed;                /* clientClose() gives everything back: nothing more is made (under gGPULock) */
	uint32_t                fNextQueue;
	uint32_t                fNextBuffer;            /* where the search for a free handle starts: one given back is not the next given */
	uint32_t                fBufferCount;
	uint64_t                fBufferBytes;
	uint32_t                fSubmits;
	uint32_t                fFlushes;               /* submissions that pushed buffers out of the cache (gpu_buffer.flushed; never 0) */
	uint32_t                fStrangers;             /* requests that named a buffer the client does not have */
	uint32_t                fLastFence;             /* this client's last submission */
	bool                    fYields;                /* ... which the next waits for (gpu_fair_ms): not the window server */
	char                    fName[32];              /* the program's, for what the log says of a submission that hangs */
	int                     fPid;
	struct gpu_left *       fLeft;                  /* fLeftRoom of them (GPU_LEFT, grown up to GPU_LEFT_MOST) */
	uint32_t                fLeftCount, fLeftRoom;
	struct gpu_kept         fKept[GPU_KEPT];
	uint64_t                fKeptBytes;

	struct gpu_buffer * buffer(uint32_t handle);
	struct gpu_buffer * newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t flags, uint32_t * handle,
	    uint64_t shift = 0, uint64_t length = 0);
	void freeBuffer(struct gpu_buffer * b);
	void giveBack(void);
	bool keep(IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size, uint32_t flags);
	IOReturn hostBuffer(struct darwin_host * request);
	IOReturn userBuffer(struct darwin_user_memory * request);
	void dropKept(struct gpu_kept * k);
	void reap(void);
	IOReturn gemNew(struct msm_gem_new * request);
	IOReturn surfaceBuffer(struct darwin_surface * request);
	IOReturn clientSurfaceBuffer(MiniIOSurface * s, struct darwin_surface * request, uint64_t began);
	IOReturn gemInfo(struct msm_gem_info * request);
	IOReturn submit(struct msm_gem_submit * request);
	IOReturn show(const struct darwin_show * request);

public:
	bool says(uint64_t address, const char * which);
	void memoryUse(uint64_t * own, uint64_t * surfaces, uint32_t * buffers, uint64_t * kept) const;
	const char * line(uint64_t own, uint64_t surfaces, uint32_t buffers, uint64_t kept)
	{
		static char text[96];   /* (with gGPULock held: one caller at a time) */

		snprintf(text, sizeof(text), "%6d %-20s %5u buffers, own %5llu MB, surfaces %4llu MB, kept %4llu MB", fPid, fName, buffers,
		    own >> 20, surfaces >> 20, kept >> 20);
		return text;
	}
	uint64_t trimKept(uint64_t now, uint64_t age);
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

#endif /* _IOKIT_BOARDGPU_H */

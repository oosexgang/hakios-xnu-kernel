/*
 * DarwinMali under the GSI: the phone's Mali for programs to draw with, through darwin-gpud and Arm's kbase
 * (osfmk/gsi/gsi_gpu.h, GSI_GPU_KIND_KBASE; the kernel's side of the GPU is bsd/dev/gsi/gsi_mali.c).
 *
 * A program that opens it speaks Linux's panfrost DRM interface (as DarwinGPU speaks msm's for the Adreno), with requests
 * of ours past it: each request a call of the user client whose selector is the request's number, its structure passed in
 * and back. What differs is where the memory is. kbase chooses every address of the GPU's itself, so a buffer
 * is not the kernel's memory entered page by page where the kernel likes:
 *
 *  - a buffer of data (CREATE_BO with NOEXEC) is a piece of the region gpud made at the start, which kbase took whole
 *    and nobody caches: its GPU address is known from where it is (region_gpu + offset), and making it or giving it
 *    back is no call of gpud's. MMAP_BO maps it into the program, write-combined, and says where (`offset` back is the
 *    program's address: not Linux's fake offset for mmap());
 *  - a buffer of code (CREATE_BO without NOEXEC, nor HEAP) is kbase's own, in its window for code, which the GPU may run
 *    and no program reaches: it is filled by kDarwinMaliUpload, the bytes copied in through gpud;
 *  - the tiler's heap (CREATE_BO with HEAP) is kbase's own as well, grown on the GPU's faults;
 *  - an IOSurface (kDarwinMaliSurface) or pages of the program's own (kDarwinMaliUserMemory) are the machine's memory,
 *    which the processors cache and kbase gives the Mali no view of: entered whole through gpud (gsi_mali_map_*), at
 *    the address kbase gives them, and cleaned out of the caches before a submission that names them; what the GPU
 *    wrote into a surface is dropped from them before the display's driver or a lock reads it (GsiMaliSurfaceDrawn).
 *
 * Submissions (SUBMIT, or kDarwinMaliSubmitChains for a pass's chains in one call) run in order, each after the one
 * before, whoever's; SUBMIT's `jc` comes back as its number, which kDarwinMaliWait waits for and the program's
 * read-only view of gpud's page (kDarwinMaliStatus: struct gsi_gpu_kbase_page, `retired`) answers without a call. A
 * buffer named is kept until the submission is done; one given back meanwhile goes then.
 *
 * Every program's buffers are in the one address space of gpud's kbase context: a job of one can reach another's.
 */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
#include <sys/systm.h>

#if DARWIN_GSI

#include "../../osfmk/gsi/gsi_gpu.h"
#include "MiniIOSurface.h"

extern "C" void proc_selfname(char * buf, int size);
extern "C" int proc_selfpid(void);
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);     /* osfmk/gsi/gsi_mmu.c */
extern "C" void darwin_gpu_to_memory(void * start, uint64_t size);          /* bsd/dev/board/adreno.c */

/* Linux's include/uapi/drm/panfrost_drm.h and drm.h: the requests' numbers and structures, as DarwinMali's */
enum {
	kDrmGemClose            = 0x09,
	kPanfrostSubmit         = 0x40,
	kPanfrostWaitBO         = 0x41,
	kPanfrostCreateBO       = 0x42,
	kPanfrostMmapBO         = 0x43,
	kPanfrostGetParam       = 0x44,
	kPanfrostGetBOOffset    = 0x45,
	kPanfrostMadvise        = 0x48,
	kDarwinMaliStatus       = 0x73,         /* ours: gpud's page, read-only, in the program (struct mali_status) */
	kDarwinMaliUpload       = 0x74,         /* ours: bytes into a buffer of code (struct mali_upload) */
	kDarwinMaliSubmitChains = 0x76,         /* ours: up to GSI_GPU_KBASE_CHAINS chains as one submission (struct mali_submit_chains) */
	kDarwinMaliSync         = 0x7a,         /* ours: a range of a cached buffer out of the caches (struct mali_sync) */
	kDarwinMaliUserMemory   = 0x7b,         /* ours: pages of the caller's own as a buffer (struct mali_user_memory) */
	kDarwinMaliWait         = 0x7d,         /* ours: wait for a submission by its number (struct mali_wait); kIOReturnIOError: a
	                                         * job chain of it faulted */
	kDarwinMaliSurface      = 0x7e,         /* ours: an IOSurface's memory as a buffer (struct mali_surface) */
};

struct drm_gem_close {
	uint32_t handle, pad;
};
struct drm_panfrost_submit {
	uint64_t jc;                            /* in: the chain; back: the submission's number */
	uint64_t in_syncs;
	uint32_t in_sync_count;
	uint32_t out_sync;
	uint64_t bo_handles;
	uint32_t bo_handle_count;
	uint32_t requirements;
};
#define PANFROST_JD_REQ_FS      (1u << 0)
struct drm_panfrost_wait_bo {
	uint32_t handle, pad;
	int64_t timeout_ns;
};
struct drm_panfrost_create_bo {
	uint32_t size, flags, handle, pad;
	uint64_t offset;                        /* back: its GPU address */
};
#define PANFROST_BO_NOEXEC      (1u << 0)
#define PANFROST_BO_HEAP        (1u << 1)
#define kMaliBoUnzeroed         (1u << 30)      /* ours: a buffer of data given as it is, not zeroed */
struct drm_panfrost_mmap_bo {
	uint32_t handle, flags;
	uint64_t offset;                        /* back: where it is in the program */
};
struct drm_panfrost_get_param {
	uint32_t param, pad;
	uint64_t value;
};
struct drm_panfrost_get_bo_offset {
	uint32_t handle, pad;
	uint64_t offset;
};
struct drm_panfrost_madvise {
	uint32_t handle, madv, retained;
};
struct mali_status {
	uint64_t address, size;                 /* back */
};
struct mali_upload {
	uint32_t handle, pad;
	uint64_t offset;                        /* in the buffer */
	uint64_t data, size;                    /* the program's bytes */
};
struct mali_chain {
	uint64_t jc;
	uint32_t requirements;                  /* PANFROST_JD_REQ_FS */
	uint32_t pad;
};
struct mali_submit_chains {
	uint64_t chains;                        /* the program's struct mali_chain[count] */
	uint64_t bo_handles;                    /* ... and uint32_t[bo_handle_count] */
	uint32_t count, bo_handle_count;
	uint64_t seq;                           /* back: the submission's number */
};
/* a handle with it names a buffer the chains only read: a surface's drawing is not waited for by the display for it */
#define kMaliSubmitSampled      (1u << 30)
#define kMaliSubmitWritten      (1u << 31)
#define kMaliSubmitFlags        (kMaliSubmitWritten | kMaliSubmitSampled)
struct mali_sync {
	uint32_t handle, flags;
	uint64_t offset, size;
};
struct mali_user_memory {
	uint64_t address, size;                 /* in the caller, whole pages */
	uint32_t handle;                        /* back */
	uint32_t flags;                         /* kMaliUserReadOnly */
};
#define kMaliUserReadOnly       1u
struct mali_wait {
	uint64_t seq;
	int64_t timeout_ns;
};
struct mali_surface {
	uint32_t surface;                       /* the IOSurface's ID */
	uint32_t handle;                        /* kMaliDescribe: no buffer wanted; else, back: the buffer */
	uint64_t size;                          /* back: its bytes */
	uint32_t offset, rowBytes;              /* back: where the pixels start in it, and a row's bytes */
	uint32_t width, height, pixelFormat, planes;
	uint64_t gpu;                           /* back: its GPU address */
};
#define kMaliDescribe           0xffffffffu

/* parameters of ours, past panfrost's (gsi_gpu.h's gsi_gpu_kbase_page param[]) */
enum {
	kMaliParamRegion        = 0x7a00,       /* the region's bytes for buffers of data (what CREATE_BO with NOEXEC can have) */
	kMaliParamFree          = 0x7a01,       /* ... of them not taken */
	kMaliParamCoherent      = 0x7a02,       /* 1: the GPU sees the processors' caches */
	kMaliParamWrittenHandles = 0x7900,      /* 1: SUBMIT takes kMaliSubmitWritten/Sampled on its handles */
};

#define MALI_BUFFERS            4096
#define MALI_BUFFER_MAX         (512ull << 20)
#define MALI_GRAIN              16384ull        /* the window given out in pages of the machine's */
#define MALI_EXTENTS            4096
#define MALI_LATER              8192
#define MALI_PUSH_AGAIN_MS      4               /* a surface named is out of the caches again after this, seed or no seed */
#define MALI_SHOWN_WAIT_MS      20

enum {
	BO_NONE = 0,
	BO_WINDOW,                              /* the region's: data */
	BO_CODE,                                /* kbase's: shaders */
	BO_HEAP,                                /* kbase's: the tiler's heap */
	BO_SURFACE,                             /* an IOSurface's pixels, through gpud's MAP */
	BO_USER,                                /* the program's pages, through gpud's MAP */
};

struct mali_buffer {
	uint8_t                 kind;
	uint64_t                gpu, size;
	uint64_t                offset;         /* BO_WINDOW: in the region */
	IOMemoryMap *           userMap;        /* BO_WINDOW: in the program */
	MiniIOSurface *         surface;        /* BO_SURFACE (held) */
	IOMemoryDescriptor *    memory;         /* BO_SURFACE, BO_USER: the pages (prepared) */
	uint64_t                memoryOffset;   /* ... from here */
	uint64_t                shift;          /* ... the buffer starting this many bytes before it */
	uint32_t                lastSeq;        /* the last submission that named it */
	uint32_t                seed;           /* BO_SURFACE: the processors' seed when it was last pushed out */
	uint64_t                pushed;         /* ... and when */
	uint32_t                flushed;        /* the submission's turn it was last pushed out in */
};

/* what goes once a submission is done: an extent of the window, a surface held, pages held */
struct mali_later {
	uint32_t                seq;
	uint64_t                offset, size;   /* (size 0: none) */
	MiniIOSurface *         surface;
	IOMemoryDescriptor *    memory;
};

static IOLock *         gMaliLock;              /* around all of it but waits */
static IODeviceMemory * gMaliRegion;
static bool             gMaliActive;
static uint64_t         gMaliWindowFree;
static struct { uint64_t offset, size; } gMaliExtents[MALI_EXTENTS];   /* the window's free pieces, by offset */
static uint32_t         gMaliExtentCount;
static struct mali_later gMaliLater[MALI_LATER];
static uint32_t         gMaliLaterCount;
static uint32_t         gMaliFlushTurn;
static struct {
	uint64_t clients, buffers, windowBytes, surfaces, submits, chains, waits, waitTimeouts, pushedBytes, droppedBytes;
	uint64_t shownWaits, refused;
	uint64_t submitTicks, submitWorst, lockTicks, lockWorst;      /* (a submission's time in all; for the lock) */
} gMaliStat;

/* * * * the window's pieces (with the lock) * * * */

static bool
windowTake(uint64_t size, uint64_t * offset)
{
	size = (size + MALI_GRAIN - 1) & ~(MALI_GRAIN - 1);
	for (uint32_t i = 0; i < gMaliExtentCount; i++) {
		if (gMaliExtents[i].size >= size) {
			*offset = gMaliExtents[i].offset;
			gMaliExtents[i].offset += size;
			gMaliExtents[i].size -= size;
			if (gMaliExtents[i].size == 0) {
				memmove(&gMaliExtents[i], &gMaliExtents[i + 1], (gMaliExtentCount - i - 1) * sizeof(gMaliExtents[0]));
				gMaliExtentCount--;
			}
			gMaliWindowFree -= size;
			return true;
		}
	}
	return false;
}

static void
windowGive(uint64_t offset, uint64_t size)
{
	uint32_t i = 0;

	size = (size + MALI_GRAIN - 1) & ~(MALI_GRAIN - 1);
	while (i < gMaliExtentCount && gMaliExtents[i].offset < offset) {
		i++;
	}
	/* (joined to the piece before, the one after, or both) */
	const bool before = i > 0 && gMaliExtents[i - 1].offset + gMaliExtents[i - 1].size == offset;
	const bool after = i < gMaliExtentCount && offset + size == gMaliExtents[i].offset;

	gMaliWindowFree += size;
	if (before && after) {
		gMaliExtents[i - 1].size += size + gMaliExtents[i].size;
		memmove(&gMaliExtents[i], &gMaliExtents[i + 1], (gMaliExtentCount - i - 1) * sizeof(gMaliExtents[0]));
		gMaliExtentCount--;
	} else if (before) {
		gMaliExtents[i - 1].size += size;
	} else if (after) {
		gMaliExtents[i].offset = offset;
		gMaliExtents[i].size += size;
	} else if (gMaliExtentCount < MALI_EXTENTS) {
		memmove(&gMaliExtents[i + 1], &gMaliExtents[i], (gMaliExtentCount - i) * sizeof(gMaliExtents[0]));
		gMaliExtents[i].offset = offset;
		gMaliExtents[i].size = size;
		gMaliExtentCount++;
	} else {
		gMaliWindowFree -= size;        /* (too many pieces: this one lost to the window until the next start) */
		IOLog("DarwinMali: the window in more than %u pieces: %llu KB at %#llx lost\n", MALI_EXTENTS, size >> 10, offset);
	}
}

/* (with the lock) what waited for its submission and can go now */
static void
reapLater(bool all)
{
	uint32_t kept = 0;

	for (uint32_t i = 0; i < gMaliLaterCount; i++) {
		struct mali_later * l = &gMaliLater[i];

		if (!all && !gsi_mali_done(l->seq)) {
			gMaliLater[kept++] = *l;
			continue;
		}
		if (l->size != 0) {
			windowGive(l->offset, l->size);
		}
		if (l->memory != NULL) {
			l->memory->complete();
			l->memory->release();
		}
		if (l->surface != NULL) {
			MiniIOSurfaceDrop(l->surface);
		}
	}
	gMaliLaterCount = kept;
}

/* (with the lock) after submission SEQ: a window's extent, a surface, pages; at once where it is done */
static void
later(uint32_t seq, uint64_t offset, uint64_t size, MiniIOSurface * surface, IOMemoryDescriptor * memory)
{
	if (gMaliLaterCount == MALI_LATER) {
		reapLater(false);
	}
	if (gMaliLaterCount == MALI_LATER) {
		/* (the GPU this far behind: waited for, the lock held -- it is that or the memory under a job) */
		(void)gsi_mali_wait(gsi_mali_last(), 2000);
		reapLater(false);
	}
	struct mali_later * l = &gMaliLater[gMaliLaterCount < MALI_LATER ? gMaliLaterCount++ : MALI_LATER - 1];
	l->seq = seq;
	l->offset = offset;
	l->size = size;
	l->surface = surface;
	l->memory = memory;
	if (seq == 0 || gsi_mali_done(seq)) {
		reapLater(false);
	}
}

/* * * * the service * * * */

class DarwinMali : public IOService
{
	OSDeclareDefaultStructors(DarwinMali);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(DarwinMali, IOService);

bool
DarwinMali::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "DarwinMaliUserClient");
	setName("DarwinMali");
	registerService();
	return true;
}

class DarwinMaliUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(DarwinMaliUserClient);

	task_t                  fTask;
	int                     fPid;
	char                    fName[32];
	bool                    fClosed;
	struct mali_buffer *    fBuffers;
	IOMemoryMap *           fStatusMap;

	struct mali_buffer * buffer(uint32_t handle);
	struct mali_buffer * newHandle(uint32_t * handle);
	void dropBuffer(struct mali_buffer * b);
	IOReturn createBuffer(struct drm_panfrost_create_bo * r);
	IOReturn mapBuffer(struct drm_panfrost_mmap_bo * r);
	IOReturn upload(struct mali_upload * r);
	IOReturn surfaceBuffer(struct mali_surface * r);
	IOReturn userMemory(struct mali_user_memory * r);
	IOReturn enter(IOMemoryDescriptor * memory, uint64_t from, uint64_t shift, uint64_t size, bool readOnly, uint64_t * gpu);
	IOReturn submit(const struct mali_chain * chains, uint32_t count, user_addr_t handles, uint32_t handleCount,
	    uint32_t * seq);
	IOReturn status(struct mali_status * r);
	void closeAll(void);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(DarwinMaliUserClient, IOUserClient);

bool
DarwinMaliUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!gMaliActive || !IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	task_reference(fTask);                  /* (the connection may outlive its program: a port is handed on) */
	fPid = proc_selfpid();
	proc_selfname(fName, sizeof(fName));
	fBuffers = IONewZero(struct mali_buffer, MALI_BUFFERS);
	if (fBuffers == NULL) {
		return false;
	}
	IOLockLock(gMaliLock);
	gMaliStat.clients++;
	IOLockUnlock(gMaliLock);
	return true;
}

struct mali_buffer *
DarwinMaliUserClient::buffer(uint32_t handle)
{
	handle &= ~kMaliSubmitFlags;
	return handle >= 1 && handle <= MALI_BUFFERS && fBuffers[handle - 1].kind != BO_NONE ? &fBuffers[handle - 1] : NULL;
}

struct mali_buffer *
DarwinMaliUserClient::newHandle(uint32_t * handle)
{
	for (uint32_t i = 0; i < MALI_BUFFERS; i++) {
		if (fBuffers[i].kind == BO_NONE) {
			bzero(&fBuffers[i], sizeof(fBuffers[i]));
			*handle = i + 1;
			return &fBuffers[i];
		}
	}
	return NULL;
}

/* (with the lock) a buffer given back: what the GPU may still use goes once its last submission is done */
void
DarwinMaliUserClient::dropBuffer(struct mali_buffer * b)
{
	OSSafeReleaseNULL(b->userMap);          /* (the program's mapping goes now: it gave the buffer back) */
	switch (b->kind) {
	case BO_WINDOW:
		later(b->lastSeq, b->offset, b->size, NULL, NULL);
		break;
	case BO_CODE:
	case BO_HEAP:
		(void)gsi_mali_free(b->gpu, b->lastSeq);
		break;
	case BO_SURFACE:
	case BO_USER:
		/* (gpud lets the mapping go after the submission; the pages are held until then) */
		(void)gsi_mali_free(b->gpu, b->lastSeq);
		later(b->lastSeq, 0, 0, b->surface, b->memory);
		if (b->kind == BO_SURFACE) {
			gMaliStat.surfaces--;
		}
		break;
	}
	gMaliStat.buffers--;
	bzero(b, sizeof(*b));
}

void
DarwinMaliUserClient::closeAll(void)
{
	IOLockLock(gMaliLock);
	if (!fClosed) {
		fClosed = true;
		for (uint32_t i = 0; fBuffers != NULL && i < MALI_BUFFERS; i++) {
			if (fBuffers[i].kind != BO_NONE) {
				dropBuffer(&fBuffers[i]);
			}
		}
		OSSafeReleaseNULL(fStatusMap);
		reapLater(false);
	}
	IOLockUnlock(gMaliLock);
}

IOReturn
DarwinMaliUserClient::clientClose(void)
{
	closeAll();
	terminate();
	return kIOReturnSuccess;
}

void
DarwinMaliUserClient::free(void)
{
	if (fBuffers != NULL) {
		closeAll();
		IODelete(fBuffers, struct mali_buffer, MALI_BUFFERS);
		fBuffers = NULL;
	}
	if (fTask != NULL) {
		task_deallocate(fTask);
		fTask = NULL;
	}
	IOUserClient::free();
}

/* (with the lock) */
IOReturn
DarwinMaliUserClient::createBuffer(struct drm_panfrost_create_bo * r)
{
	const uint64_t size = (r->size + MALI_GRAIN - 1) & ~(MALI_GRAIN - 1);
	struct mali_buffer * b;
	uint32_t handle;
	int e;

	if (r->size == 0 || size > MALI_BUFFER_MAX || (r->flags & ~(PANFROST_BO_NOEXEC | PANFROST_BO_HEAP | kMaliBoUnzeroed))) {
		return kIOReturnBadArgument;
	}
	if ((b = newHandle(&handle)) == NULL) {
		return kIOReturnNoResources;
	}
	if (r->flags & PANFROST_BO_HEAP) {
		/* (Mesa makes its heap 128 MB of addresses: 2 MB of it there at first, more at the GPU's faults) */
		e = gsi_mali_alloc(size, GSI_GPU_KBASE_MEM_HEAP, MIN(size, 2ull << 20), &b->gpu);
		b->kind = BO_HEAP;
	} else if (!(r->flags & PANFROST_BO_NOEXEC)) {
		e = gsi_mali_alloc(size, GSI_GPU_KBASE_MEM_CODE, 0, &b->gpu);
		b->kind = BO_CODE;
	} else {
		reapLater(false);
		if (!windowTake(size, &b->offset)) {
			gMaliStat.refused++;
			if (gMaliStat.refused <= 8) {
				IOLog("DarwinMali: %s[%d]: %llu KB of the window not had (%llu KB free)\n", fName, fPid, size >> 10,
				    gMaliWindowFree >> 10);
			}
			return kIOReturnNoMemory;
		}
		e = 0;
		b->kind = BO_WINDOW;
		b->gpu = gsi_mali_page()->region_gpu + b->offset;
		if (!(r->flags & kMaliBoUnzeroed)) {
			/* (written by the processor through a write-combined view: no cache holds it) */
			IOMemoryMap * k = gMaliRegion->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache,
			    b->offset, size);

			if (k == NULL) {
				windowGive(b->offset, size);
				bzero(b, sizeof(*b));
				return kIOReturnNoMemory;
			}
			bzero((void *) k->getVirtualAddress(), (size_t) size);
			__asm__ volatile ("dsb sy" ::: "memory");
			k->release();
		}
		gMaliStat.windowBytes += size;
	}
	if (e != 0) {
		bzero(b, sizeof(*b));
		return e == -12 ? kIOReturnNoMemory : kIOReturnError;   /* (Linux's ENOMEM) */
	}
	b->size = size;
	gMaliStat.buffers++;
	r->handle = handle;
	r->offset = b->gpu;
	return kIOReturnSuccess;
}

/* (with the lock) a buffer of data in the program: once, write-combined */
IOReturn
DarwinMaliUserClient::mapBuffer(struct drm_panfrost_mmap_bo * r)
{
	struct mali_buffer * b = buffer(r->handle);

	if (b == NULL || b->kind != BO_WINDOW) {
		return kIOReturnBadArgument;
	}
	if (b->userMap == NULL) {
		b->userMap = gMaliRegion->createMappingInTask(fTask, 0, kIOMapAnywhere | kIOMapWriteCombineCache, b->offset,
		    b->size);
		if (b->userMap == NULL) {
			return kIOReturnNoMemory;
		}
	}
	r->offset = b->userMap->getAddress();
	return kIOReturnSuccess;
}

/* bytes of the program's into a buffer of code, through gpud (the lock taken here: copyin may fault) */
IOReturn
DarwinMaliUserClient::upload(struct mali_upload * r)
{
	enum { CHUNK = 16384 };
	uint8_t * bytes = (uint8_t *) IOMallocData(CHUNK);
	IOReturn ret = kIOReturnSuccess;

	if (bytes == NULL) {
		return kIOReturnNoMemory;
	}
	for (uint64_t done = 0; done < r->size && ret == kIOReturnSuccess;) {
		const uint32_t n = (uint32_t) MIN((uint64_t) CHUNK, r->size - done);

		if (copyin((user_addr_t) (r->data + done), bytes, n) != 0) {
			ret = kIOReturnVMError;
			break;
		}
		IOLockLock(gMaliLock);
		struct mali_buffer * b = buffer(r->handle);
		if (b == NULL || b->kind != BO_CODE || r->offset > b->size || r->size > b->size - r->offset) {
			ret = kIOReturnBadArgument;
		} else if (gsi_mali_write(b->gpu, r->offset + done, bytes, n) != 0) {
			ret = kIOReturnError;
		}
		IOLockUnlock(gMaliLock);
		done += n;
	}
	IOFreeData(bytes, CHUNK);
	return ret;
}

/*
 * (with the lock) SIZE bytes as the GPU's, through gpud: from the start of the GPU's page (4 KB) that byte FROM of MEMORY
 * is in, SHIFT bytes before it -- their runs of pages
 */
IOReturn
DarwinMaliUserClient::enter(IOMemoryDescriptor * memory, uint64_t from, uint64_t shift, uint64_t size, bool readOnly,
    uint64_t * gpu)
{
	int e = gsi_mali_map_begin(size, readOnly);

	for (uint64_t at = 0; e == 0 && at < size;) {
		IOByteCount length = 0;
		addr64_t phys = memory->getPhysicalSegment(at == 0 ? from : from + at - shift, &length, kIOMemoryMapperNone);

		if (at == 0) {
			phys -= shift;
			length += shift;
		}
		if (phys == 0 || length == 0 || (phys & 4095) != 0) {
			e = -22;
			break;
		}
		length = (MIN((uint64_t) length, size - at) + 4095) & ~4095ull;
		e = gsi_mali_map_run(phys, length);
		at += length;
	}
	if (e == 0) {
		e = gsi_mali_map_end(gpu);
	} else {
		uint64_t ignored;

		(void) gsi_mali_map_end(&ignored);      /* (closes what was begun: refused, as it is not whole) */
	}
	return e == 0 ? kIOReturnSuccess : kIOReturnNoMemory;
}

/*
 * An IOSurface's pixels as a buffer, the surface held while it is one. A surface already a buffer of this client's is
 * that buffer again. Its pages are the machine's: the GPU gets them through gpud at kbase's address (`gpu` back).
 */
IOReturn
DarwinMaliUserClient::surfaceBuffer(struct mali_surface * r)
{
	MiniIOSurface * s = MiniIOSurfaceCopy(r->surface);
	IOMemoryDescriptor * memory;
	uint64_t from, shift, size;

	if (s == NULL) {
		return kIOReturnNotFound;
	}
	if (s->client != NULL) {
		/* (its maker's memory, which need not start on a page: the buffer starts on the GPU's page its first byte is in) */
		memory = s->client;
		from = 0;
		shift = s->clientAddress & 4095;
	} else {
		memory = s->memory;
		from = PAGE_SIZE;
		shift = 0;
	}
	size = (shift + s->info.allocSize + 4095) & ~4095ull;
	r->size = size;
	r->offset = (uint32_t) (s->info.offset + shift);
	r->rowBytes = s->info.bytesPerRow;
	if (s->info.planeCount > 1) {
		r->offset += s->planes[0].offset;
		r->rowBytes = s->planes[0].bytesPerRow;
	}
	r->width = s->info.width;
	r->height = s->info.height;
	r->pixelFormat = s->info.pixelFormat;
	r->planes = s->info.planeCount;
	if (r->handle == kMaliDescribe || size == 0 || size > MALI_BUFFER_MAX) {
		r->handle = 0;
		MiniIOSurfaceDrop(s);
		return size == 0 || size > MALI_BUFFER_MAX ? kIOReturnNoMemory : kIOReturnSuccess;
	}
	IOLockLock(gMaliLock);
	for (uint32_t i = 0; i < MALI_BUFFERS; i++) {
		if (fBuffers[i].kind == BO_SURFACE && fBuffers[i].surface == s) {
			r->handle = i + 1;
			r->gpu = fBuffers[i].gpu;
			IOLockUnlock(gMaliLock);
			MiniIOSurfaceDrop(s);
			return kIOReturnSuccess;
		}
	}
	uint32_t handle;
	struct mali_buffer * b = fClosed ? NULL : newHandle(&handle);
	IOReturn ret = b == NULL ? kIOReturnNoResources : memory->prepare();   /* (as it was made: its maker may only read it) */

	if (ret == kIOReturnSuccess) {
		ret = enter(memory, from, shift, size, s->clientReadOnly, &b->gpu);
		if (ret != kIOReturnSuccess) {
			memory->complete();
		}
	}
	if (ret != kIOReturnSuccess) {
		if (b != NULL) {
			bzero(b, sizeof(*b));
		}
		IOLockUnlock(gMaliLock);
		MiniIOSurfaceDrop(s);
		return ret;
	}
	memory->retain();
	b->kind = BO_SURFACE;
	b->size = size;
	b->surface = s;
	b->memory = memory;
	b->memoryOffset = from;
	b->shift = shift;
	b->seed = s->cpuSeed() - 1;             /* (pushed out of the caches at its first submission) */
	gMaliStat.buffers++;
	gMaliStat.surfaces++;
	r->handle = handle;
	r->gpu = b->gpu;
	IOLockUnlock(gMaliLock);
	return kIOReturnSuccess;
}

/* pages of the program's own as a buffer, held in place while it is one */
IOReturn
DarwinMaliUserClient::userMemory(struct mali_user_memory * r)
{
	const bool readOnly = (r->flags & kMaliUserReadOnly) != 0;

	if (r->size == 0 || r->size > MALI_BUFFER_MAX || ((r->address | r->size) & PAGE_MASK) != 0) {
		return kIOReturnBadArgument;
	}
	IOMemoryDescriptor * memory = IOMemoryDescriptor::withAddressRange(r->address, r->size,
	    readOnly ? kIODirectionOut : kIODirectionInOut, fTask);

	if (memory == NULL) {
		return kIOReturnNoMemory;
	}
	if (memory->prepare() != kIOReturnSuccess) {
		memory->release();
		return kIOReturnVMError;
	}
	IOLockLock(gMaliLock);
	uint32_t handle;
	struct mali_buffer * b = fClosed ? NULL : newHandle(&handle);
	IOReturn ret = b == NULL ? kIOReturnNoResources : enter(memory, 0, 0, r->size, readOnly, &b->gpu);

	if (ret != kIOReturnSuccess) {
		if (b != NULL) {
			bzero(b, sizeof(*b));
		}
		IOLockUnlock(gMaliLock);
		memory->complete();
		memory->release();
		return ret;
	}
	b->kind = BO_USER;
	b->size = r->size;
	b->memory = memory;
	gMaliStat.buffers++;
	r->handle = handle;
	IOLockUnlock(gMaliLock);
	return kIOReturnSuccess;
}

/* (with the lock) a cached buffer's pages out of the processors' caches, by their physical addresses */
static void
pushOut(struct mali_buffer * b, uint64_t offset, uint64_t size)
{
	/* (the bytes before the memory's start, of a surface around its maker's memory, are not the buffer's to push out) */
	if (offset < b->shift) {
		size = size > b->shift - offset ? size - (b->shift - offset) : 0;
		offset = b->shift;
	}
	for (uint64_t at = offset; at < offset + size;) {
		IOByteCount length = 0;
		addr64_t phys = b->memory->getPhysicalSegment(b->memoryOffset + at - b->shift, &length, kIOMemoryMapperNone);

		if (phys == 0 || length == 0) {
			break;
		}
		length = MIN((uint64_t) length, offset + size - at);
		flush_dcache64(phys, (unsigned) length, TRUE);
		at += length;
	}
	gMaliStat.pushedBytes += size;
}

/*
 * Chains as one submission: the buffers named first pushed out of the caches where the processors may hold what the
 * GPU is to read (the program's pages, every time; a surface when its seed moved, or a while after it last was), each
 * marked with the submission, a surface written by it with its drawing (MiniIOSurfaceDrawn waits for it).
 */
IOReturn
DarwinMaliUserClient::submit(const struct mali_chain * chains, uint32_t count, user_addr_t handles, uint32_t handleCount,
    uint32_t * seq)
{
	uint32_t * bos = NULL;
	struct gsi_gpu_kbase_chain c[GSI_GPU_KBASE_CHAINS];
	IOReturn ret = kIOReturnSuccess;
	uint64_t now = mach_absolute_time(), again;

	if (count == 0 || count > GSI_GPU_KBASE_CHAINS || handleCount > MALI_BUFFERS) {
		return kIOReturnBadArgument;
	}
	for (uint32_t i = 0; i < count; i++) {
		if (chains[i].jc == 0) {
			return kIOReturnBadArgument;
		}
		c[i].jc = chains[i].jc;
		c[i].requirements = (chains[i].requirements & PANFROST_JD_REQ_FS) ? GSI_GPU_KBASE_FRAGMENT : 0;
		c[i].reserved = 0;
	}
	if (handleCount != 0) {
		bos = IONewData(uint32_t, handleCount);
		if (bos == NULL) {
			return kIOReturnNoMemory;
		}
		if (copyin(handles, bos, handleCount * sizeof(uint32_t)) != 0) {
			IODeleteData(bos, uint32_t, handleCount);
			return kIOReturnVMError;
		}
	}
	nanoseconds_to_absolutetime(MALI_PUSH_AGAIN_MS * NSEC_PER_MSEC, &again);
	IOLockLock(gMaliLock);
	const uint64_t locked = mach_absolute_time() - now;
	gMaliStat.lockTicks += locked;
	gMaliStat.lockWorst = MAX(gMaliStat.lockWorst, locked);
	/* a surface this draws into that the display's driver is copying right now: waited for (BoardGPU.cpp does the same) */
	for (uint32_t waited = 0; waited < MALI_SHOWN_WAIT_MS * 10; waited++) {
		bool reading = false;

		for (uint32_t i = 0; i < handleCount && !reading; i++) {
			struct mali_buffer * b = buffer(bos[i]);

			reading = b != NULL && b->surface != NULL && b->surface->shownReading != 0 && !(bos[i] & kMaliSubmitSampled);
		}
		if (!reading) {
			break;
		}
		if (waited == 1) {
			gMaliStat.shownWaits++;
		}
		IOLockUnlock(gMaliLock);
		delay_for_interval(100, NSEC_PER_USEC);
		IOLockLock(gMaliLock);
	}
	if (fClosed) {
		ret = kIOReturnNotOpen;
		goto out;
	}
	if (++gMaliFlushTurn == 0) {
		gMaliFlushTurn = 1;
	}
	for (uint32_t i = 0; i < handleCount; i++) {
		struct mali_buffer * b = buffer(bos[i]);

		if (b == NULL || b->flushed == gMaliFlushTurn || (b->kind != BO_SURFACE && b->kind != BO_USER)) {
			continue;
		}
		b->flushed = gMaliFlushTurn;
		if (b->kind == BO_SURFACE) {
			const uint32_t seed = b->surface->cpuSeed();

			if (seed == b->seed && now - b->pushed < again) {
				continue;
			}
			b->seed = seed;
			b->pushed = now;
		}
		pushOut(b, 0, b->size);
	}
	*seq = gsi_mali_submit(c, count);
	if (*seq == 0) {
		ret = kIOReturnNotReady;
		goto out;
	}
	gMaliStat.submits++;
	gMaliStat.chains += count;
	for (uint32_t i = 0; i < handleCount; i++) {
		struct mali_buffer * b = buffer(bos[i]);

		if (b == NULL) {
			continue;
		}
		b->lastSeq = *seq;
		if (b->surface != NULL && !(bos[i] & kMaliSubmitSampled)) {
			b->surface->drawn = *seq;
			MiniIOSurfaceSeedForGPU(b->surface);
		}
	}
	reapLater(false);
	gMaliStat.submitTicks += mach_absolute_time() - now;
	gMaliStat.submitWorst = MAX(gMaliStat.submitWorst, mach_absolute_time() - now);
out:
	IOLockUnlock(gMaliLock);
	if (bos != NULL) {
		IODeleteData(bos, uint32_t, handleCount);
	}
	return ret;
}

/* (with the lock) gpud's page, read-only, in the program: its `retired` says which submissions are done */
IOReturn
DarwinMaliUserClient::status(struct mali_status * r)
{
	if (fStatusMap == NULL) {
		fStatusMap = gMaliRegion->createMappingInTask(fTask, 0, kIOMapAnywhere | kIOMapReadOnly | kIOMapWriteCombineCache,
		    0, GSI_GPU_KBASE_PAGE);
		if (fStatusMap == NULL) {
			return kIOReturnNoMemory;
		}
	}
	r->address = fStatusMap->getAddress();
	r->size = GSI_GPU_KBASE_PAGE;
	return kIOReturnSuccess;
}

static uint32_t
millisecondsOf(int64_t ns)
{
	return ns <= 0 ? 0 : ns >= 60 * (int64_t) NSEC_PER_SEC ? 60000 : (uint32_t) ((ns + NSEC_PER_MSEC - 1) / NSEC_PER_MSEC);
}

/* the GPU done with submission SEQ within MS: with no lock held. FAULTS: kIOReturnIOError when a chain of it faulted
 * (kDarwinMaliWait's; panfrost's WAIT_BO says only whether the buffer is free) */
static IOReturn
maliWait(uint32_t seq, uint32_t ms, bool faults)
{
	if (seq == 0) {
		return kIOReturnSuccess;
	}
	if ((int32_t) (seq - gsi_mali_last()) > 0) {
		/* (never given to the GPU, never done: a wait has one of gpud's channels, and few of these have them all) */
		return kIOReturnBadArgument;
	}
	if (!gsi_mali_done(seq)) {
		gMaliStat.waits++;
		if (ms == 0 || !gsi_mali_wait(seq, ms)) {
			if (ms != 0) {
				gMaliStat.waitTimeouts++;
			}
			return kIOReturnTimeout;
		}
	}
	return faults && gsi_mali_fault(seq) != 0 ? kIOReturnIOError : kIOReturnSuccess;
}

IOReturn
DarwinMaliUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	union {
		struct drm_gem_close close;
		struct drm_panfrost_submit submit;
		struct drm_panfrost_wait_bo waitBO;
		struct drm_panfrost_create_bo create;
		struct drm_panfrost_mmap_bo mmap;
		struct drm_panfrost_get_param param;
		struct drm_panfrost_get_bo_offset boOffset;
		struct drm_panfrost_madvise madvise;
		struct mali_status status;
		struct mali_upload upload;
		struct mali_submit_chains chains;
		struct mali_sync sync;
		struct mali_user_memory user;
		struct mali_wait wait;
		struct mali_surface surface;
	} r;
	size_t size = args->structureInputSize;
	IOReturn ret = kIOReturnSuccess;

	if (args->structureInput == NULL || size > sizeof(r)) {
		return kIOReturnBadArgument;
	}
	if (fClosed) {
		return kIOReturnNotOpen;
	}
	if (gsi_mali_page() == NULL || gsi_mali_page()->state != GSI_GPU_KBASE_READY) {
		return kIOReturnNotReady;
	}
	bzero(&r, sizeof(r));
	memcpy(&r, args->structureInput, size);

	switch (selector) {
	case kPanfrostGetParam: {
		const volatile struct gsi_gpu_kbase_page * p = gsi_mali_page();

		if (r.param.param < GSI_GPU_KBASE_PARAMS) {
			r.param.value = p->param[r.param.param];
		} else if (r.param.param == kMaliParamRegion) {
			r.param.value = p->region_bytes - p->window;
		} else if (r.param.param == kMaliParamFree) {
			r.param.value = gMaliWindowFree;
		} else if (r.param.param == kMaliParamCoherent) {
			r.param.value = p->coherent;
		} else if (r.param.param == kMaliParamWrittenHandles) {
			r.param.value = 1;
		} else {
			ret = kIOReturnBadArgument;
		}
		break;
	}
	case kPanfrostCreateBO:
		IOLockLock(gMaliLock);
		ret = fClosed ? kIOReturnNotOpen : createBuffer(&r.create);
		IOLockUnlock(gMaliLock);
		break;
	case kPanfrostMmapBO:
		IOLockLock(gMaliLock);
		ret = mapBuffer(&r.mmap);
		IOLockUnlock(gMaliLock);
		break;
	case kPanfrostGetBOOffset: {
		IOLockLock(gMaliLock);
		struct mali_buffer * b = buffer(r.boOffset.handle);
		if (b == NULL) {
			ret = kIOReturnBadArgument;
		} else {
			r.boOffset.offset = b->gpu;
		}
		IOLockUnlock(gMaliLock);
		break;
	}
	case kDrmGemClose: {
		IOLockLock(gMaliLock);
		struct mali_buffer * b = buffer(r.close.handle);
		if (b == NULL) {
			ret = kIOReturnBadArgument;
		} else {
			dropBuffer(b);
		}
		IOLockUnlock(gMaliLock);
		break;
	}
	case kPanfrostMadvise:                  /* (nothing is taken back here: kept) */
		r.madvise.retained = 1;
		break;
	case kPanfrostSubmit: {
		struct mali_chain c = { r.submit.jc, r.submit.requirements, 0 };
		uint32_t seq = 0;

		ret = submit(&c, 1, (user_addr_t) r.submit.bo_handles, r.submit.bo_handle_count, &seq);
		r.submit.jc = seq;
		break;
	}
	case kDarwinMaliSubmitChains: {
		struct mali_chain c[GSI_GPU_KBASE_CHAINS];
		uint32_t seq = 0;

		if (r.chains.count == 0 || r.chains.count > GSI_GPU_KBASE_CHAINS ||
		    copyin((user_addr_t) r.chains.chains, c, r.chains.count * sizeof(c[0])) != 0) {
			ret = r.chains.count == 0 || r.chains.count > GSI_GPU_KBASE_CHAINS ? kIOReturnBadArgument : kIOReturnVMError;
			break;
		}
		ret = submit(c, r.chains.count, (user_addr_t) r.chains.bo_handles, r.chains.bo_handle_count, &seq);
		r.chains.seq = seq;
		break;
	}
	case kPanfrostWaitBO: {
		IOLockLock(gMaliLock);
		struct mali_buffer * b = buffer(r.waitBO.handle);
		uint32_t seq = b == NULL ? 0 : b->lastSeq;
		if (b != NULL && b->surface != NULL && (int32_t) (b->surface->drawn - seq) > 0) {
			seq = b->surface->drawn;
		}
		IOLockUnlock(gMaliLock);
		ret = b == NULL ? kIOReturnBadArgument : maliWait(seq, millisecondsOf(r.waitBO.timeout_ns), false);
		break;
	}
	case kDarwinMaliWait:
		ret = maliWait((uint32_t) r.wait.seq, millisecondsOf(r.wait.timeout_ns), true);
		break;
	case kDarwinMaliStatus:
		IOLockLock(gMaliLock);
		ret = fClosed ? kIOReturnNotOpen : status(&r.status);
		IOLockUnlock(gMaliLock);
		break;
	case kDarwinMaliUpload:
		ret = upload(&r.upload);
		break;
	case kDarwinMaliSurface:
		ret = surfaceBuffer(&r.surface);
		break;
	case kDarwinMaliUserMemory:
		ret = userMemory(&r.user);
		break;
	case kDarwinMaliSync: {
		IOLockLock(gMaliLock);
		struct mali_buffer * b = buffer(r.sync.handle);
		if (b == NULL || (b->kind != BO_SURFACE && b->kind != BO_USER) || r.sync.offset > b->size ||
		    r.sync.size > b->size - r.sync.offset) {
			ret = b != NULL && b->kind == BO_WINDOW ? kIOReturnSuccess : kIOReturnBadArgument;   /* (not cached) */
		} else {
			pushOut(b, r.sync.offset, r.sync.size);
		}
		IOLockUnlock(gMaliLock);
		break;
	}
	default:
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

/*
 * (BoardGPU.cpp's MiniIOSurfaceDrawn, under the GSI) A surface the Mali draws into: its last submission done within
 * MILLISECONDS, and what the GPU wrote dropped from the processors' caches (the display's driver copies it out next, and
 * lines of the frame before, which it read, would be read in place of the GPU's). True with no Mali.
 */
extern "C" bool
GsiMaliSurfaceDrawn(MiniIOSurface * s, uint64_t milliseconds)
{
	const uint32_t seq = s->drawn;

	if (!gMaliActive || seq == 0) {
		return true;
	}
	if (!gsi_mali_done(seq) && (milliseconds == 0 || !gsi_mali_wait(seq, (uint32_t) MIN(milliseconds, 60000ull)))) {
		return false;
	}
	if (s->cpuSynced != seq && s->kpixels != NULL && gsi_mali_page()->coherent == 0) {
		darwin_gpu_to_memory(s->kpixels, s->info.allocSize);
		s->cpuSynced = seq;
		gMaliStat.droppedBytes += s->info.allocSize;
	}
	return true;
}

/* (sysctl kern.darwin.gsi_mali_service) */
extern "C" int
GsiMaliReport(char * out, size_t room)
{
	const uint64_t n = MAX(gMaliStat.submits, 1ull);
	uint64_t submit, submitWorst, lock, lockWorst;

	absolutetime_to_nanoseconds(gMaliStat.submitTicks / n, &submit);
	absolutetime_to_nanoseconds(gMaliStat.submitWorst, &submitWorst);
	absolutetime_to_nanoseconds(gMaliStat.lockTicks / n, &lock);
	absolutetime_to_nanoseconds(gMaliStat.lockWorst, &lockWorst);
	return snprintf(out, room, "%llu clients, %llu buffers (%llu surfaces); window %llu KB free in %u pieces, %llu KB "
	           "made in all, %llu refused; %llu submissions of %llu chains, %llu us each (at worst %llu), %llu of it for the "
	           "lock (at worst %llu); %llu waits, %llu ran out; %llu KB out of the caches before, %llu KB dropped after; %llu "
	           "waits for the display; %u to go later", gMaliStat.clients,
	           gMaliStat.buffers, gMaliStat.surfaces, gMaliWindowFree >> 10, gMaliExtentCount, gMaliStat.windowBytes >> 10,
	           gMaliStat.refused, gMaliStat.submits, gMaliStat.chains, submit / 1000, submitWorst / 1000, lock / 1000,
	           lockWorst / 1000, gMaliStat.waits, gMaliStat.waitTimeouts,
	           gMaliStat.pushedBytes >> 10, gMaliStat.droppedBytes >> 10, gMaliStat.shownWaits, gMaliLaterCount);
}

/* (MiniIOMobileFramebuffer.cpp, once gsi_mali.c has the GPU) the service published, for programs to find by name */
extern "C" void
GsiMaliStart(void)
{
	const volatile struct gsi_gpu_kbase_page * p = gsi_mali_page();
	IOService * provider = IOService::getPlatform();
	DarwinMali * mali;

	if (p == NULL || gMaliActive) {
		return;
	}
	gMaliLock = IOLockAlloc();
	gMaliRegion = IODeviceMemory::withRange(GSI_GPU_REGION_PHYS, p->region_bytes);
	if (gMaliLock == NULL || gMaliRegion == NULL || p->window >= p->region_bytes) {
		IOLog("DarwinMali: no lock or no region\n");
		return;
	}
	gMaliExtents[0].offset = (p->window + MALI_GRAIN - 1) & ~(MALI_GRAIN - 1);
	gMaliExtents[0].size = (p->region_bytes - gMaliExtents[0].offset) & ~(MALI_GRAIN - 1);
	gMaliExtentCount = 1;
	gMaliWindowFree = gMaliExtents[0].size;
	gMaliActive = true;
	mali = OSTypeAlloc(DarwinMali);
	if (mali == NULL || provider == NULL || !mali->init() || !mali->attach(provider)) {
		OSSafeReleaseNULL(mali);
		IOLog("DarwinMali: cannot create the service\n");
		return;
	}
	if (!mali->start(provider)) {
		mali->detach(provider);
		IOLog("DarwinMali: the service did not start\n");
	} else {
		IOLog("DarwinMali: %s for programs: %llu MB of the region for buffers of data\n", (const char *) p->name,
		    gMaliWindowFree >> 20);
	}
	mali->release();
}

#endif /* DARWIN_GSI */

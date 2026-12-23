/*
 * Darwin arch/um: the GPU's user clients (osfmk/um/um_gpu.h). The accelerator (IOAcceleratorES,
 * MiniIOMobileFramebuffer.cpp) makes one for each of the three kinds reims-vgpu's Metal plug-in opens: the IOGPU
 * family's device (type 1: IOGPUDeviceCreateWithOptions), the accelerator's own ('RGFX') and the surfaces' ('RGSE').
 * What they do is darwin-gpud's, the device's driver beside the device: every call goes there whole (UMG_CALL), and
 * its answer back. What gpud cannot do from Android -- map part of the region into the calling task, take it away --
 * it asks of the calling thread meanwhile (UMG_UPCALL), and this client does it as reims-vgpu's kext does on a Mac
 * (RgfxAcceleratorUserClientWindow.cpp): a context's window, an anonymous read-only range of the region's size, over
 * which the region's blocks are mapped where they are granted, and the window's own pages again where they are taken
 * back.
 */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

#if DARWIN_UM

#include "../../osfmk/um/um_gles.h"
#include "../../osfmk/um/um_gpu.h"
#include "MiniIOSurface.h"

extern "C" void proc_selfname(char * buf, int size);
extern "C" int proc_selfpid(void);
extern "C" pmap_t get_task_pmap(task_t);
extern "C" int32_t um_user_tgid(pmap_t pmap);   /* osfmk/um/um_user.c */

#define kUmGpuTypeDevice        1u              /* the IOGPU family's (its options in the upper half) */
#define kUmGpuTypeAccelerator   0x52474658u     /* 'RGFX' */
#define kUmGpuTypeSurfaces      0x52475345u     /* 'RGSE' */
#define kUmGpuPage              0x4000ull

static IODeviceMemory * gUmGpuRegion;
static uint64_t gUmGpuNextClient;

/*
 * The GPU's pending writes of surfaces. reims-vgpu's Metal plug-in draws an IOSurface into a copy of it in the region
 * (a shared block, UMG_UP_PHYS) and writes the copy back to the surface's pixels when the command buffer completes. It
 * names the surfaces a buffer writes as it commits it (SurfaceWrites) and retires them once written back
 * (SurfaceRetire), and the kext has every CPU lock of them wait in between (RgfxAcceleratorLocks.cpp). Here the
 * display's driver waits too -- the window server swaps a frame as soon as its buffer is committed, and without the wait
 * the panel got the pixels from before the GPU's (MiniIOMobileFramebuffer show(): MiniIOSurfaceDrawn()). Both are
 * answered here, without gpud: what they keep is the kernel's surfaces.
 */
#define kUmGpuRgfxSurfaceRetire 9u              /* RgfxUserClientABI.hpp: kRgfxAccelMethodSurfaceRetire */
#define kUmGpuRgfxSurfaceWrites 0x10cu          /* ... kRgfxAccelMethodSurfaceWrites */
#define kUmGpuWritesMax         512             /* pending at a time, of all clients; past that a write is not waited for */
#define kUmGpuWritesWords       (3 + 2 * 64)    /* the most one naming takes: 64 surfaces */
#define kUmGpuWriteStaleMs      5000            /* a write not retired by then is let go (its process gone, say) */

struct UmGpuWrite {
	MiniIOSurface * surface;                /* held (MiniIOSurfaceCopy) while the write is pending */
	uint64_t        client, queue, seqno;
	uint64_t        named;                  /* mach_absolute_time() */
};
static IOLock * gUmGpuWritesLock;
static struct UmGpuWrite gUmGpuWrites[kUmGpuWritesMax];
static unsigned gUmGpuWriteCount;
static uint32_t gUmGpuWritesTold;
static uint32_t gUmGpuWritesSaid;       /* (the first namings and retires, said with their times: a debug aid) */

static uint64_t
umGpuMs(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

/* Take the writes of CLIENT's queue QUEUE up to SEQNO, or all of CLIENT's (whole), or those named before STALE (stale != 0) */
static void
umGpuWritesRetire(uint64_t client, bool whole, uint64_t queue, uint64_t seqno, uint64_t stale = 0)
{
	IOLock * lock = gUmGpuWritesLock;
	bool woken = false;

	if (lock == NULL) {
		return;
	}
	IOLockLock(lock);
	for (unsigned i = 0; i < gUmGpuWriteCount;) {
		struct UmGpuWrite * w = &gUmGpuWrites[i];
		const bool taken = stale != 0 ? w->named < stale :
		    w->client == client && (whole || (w->queue == queue && w->seqno <= seqno));

		if (!taken) {
			i++;
			continue;
		}
		if (stale != 0 && gUmGpuWritesTold < 8) {
			gUmGpuWritesTold++;
			printf("um-gpu: a GPU write of IOSurface %u (queue %llu, buffer %llu) not retired in %u ms: let go\n",
			    w->surface->sid, w->queue, w->seqno, kUmGpuWriteStaleMs);
		}
		w->surface->gpuWrites--;
		/* (the surfaces' lock after ours, never the other way: MiniIOSurfaceDrawn is never called under it) */
		MiniIOSurfaceDrop(w->surface);
		*w = gUmGpuWrites[--gUmGpuWriteCount];
		woken = true;
	}
	if (woken) {
		IOLockWakeup(lock, &gUmGpuWriteCount, false);
	}
	IOLockUnlock(lock);
}

bool
UmGpuSurfaceWritten(MiniIOSurface * s, uint64_t milliseconds)
{
	IOLock * lock = gUmGpuWritesLock;
	uint64_t deadline;
	bool done;

	if (lock == NULL || __atomic_load_n(&s->gpuWrites, __ATOMIC_ACQUIRE) == 0) {
		return true;
	}
	if (milliseconds == 0) {
		return false;
	}
	clock_interval_to_deadline((uint32_t)milliseconds, kMillisecondScale, &deadline);
	IOLockLock(lock);
	while (s->gpuWrites != 0) {
		if (IOLockSleepDeadline(lock, &gUmGpuWriteCount, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
			break;
		}
	}
	done = s->gpuWrites == 0;
	IOLockUnlock(lock);
	return done;
}

class UmGpuUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(UmGpuUserClient);

	task_t                          fTask;
	uint64_t                        fId;
	uint32_t                        fType;
	int                             fPid;
	char                            fName[32];
	bool                            fOpen;
	IOLock *                        fWindowLock;
	IOBufferMemoryDescriptor *      fWindowMemory;
	IOMemoryMap *                   fWindowMap;
	mach_vm_address_t               fWindowBase;
	uint64_t                        fWindowSize;

	static int32_t upcallThunk(void * ctx, uint32_t kind, const uint64_t * in, uint32_t nin, uint64_t * out);
	int32_t upcall(uint32_t kind, const uint64_t * in, uint32_t nin, uint64_t * out);
	void closeWindow(void);
	IOReturn tell(uint16_t op);
	IOReturn surfaceWrites(IOExternalMethodArguments * args);

public:
	IOReturn open(void) { return tell(UMG_OPEN); }
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(UmGpuUserClient, IOUserClient);

bool
UmGpuUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	task_reference(fTask);                  /* (tell() at the end, and the window, are its: it may have ended before) */
	fType = type == kUmGpuTypeAccelerator || type == kUmGpuTypeSurfaces || type == UMG_GLES_CLIENT ? type : (type & 0xffff);
	fId = __atomic_add_fetch(&gUmGpuNextClient, 1, __ATOMIC_RELAXED);
	fPid = proc_selfpid();
	proc_selfname(fName, sizeof(fName));
	fWindowLock = IOLockAlloc();
	return fWindowLock != NULL;
}

/* UMG_OPEN or UMG_CLOSE of this client */
IOReturn
UmGpuUserClient::tell(uint16_t op)
{
	struct um_gpu_channel * ch = um_gpu_take();

	if (ch == NULL) {
		return kIOReturnNotReady;
	}
	struct umg_msg * m = um_gpu_message(ch);
	const size_t n = strnlen(fName, sizeof(fName));

	bzero(m, sizeof(*m));
	m->op = op;
	m->selector = fType;
	m->client = fId;
	m->pid = fPid;
	m->a[0] = (uint64_t)um_user_tgid(get_task_pmap(fTask));         /* (its stub, for logs) */
	memcpy(m + 1, fName, n);
	m->bytes = (uint32_t)n;
	IOReturn r = um_gpu_exchange(ch, upcallThunk, this);
	if (r == kIOReturnSuccess) {
		r = m->ret;
	}
	um_gpu_give(ch);
	if (op == UMG_OPEN) {
		fOpen = r == kIOReturnSuccess;
	}
	return r;
}

IOReturn
UmGpuUserClient::clientClose(void)
{
	if (__atomic_exchange_n(&fOpen, false, __ATOMIC_ACQ_REL)) {
		(void)tell(UMG_CLOSE);
	}
	umGpuWritesRetire(fId, true, 0, 0);
	closeWindow();
	terminate();
	return kIOReturnSuccess;
}

void
UmGpuUserClient::free(void)
{
	if (__atomic_exchange_n(&fOpen, false, __ATOMIC_ACQ_REL)) {
		(void)tell(UMG_CLOSE);
	}
	umGpuWritesRetire(fId, true, 0, 0);
	if (fWindowLock != NULL) {
		closeWindow();
		IOLockFree(fWindowLock);
		fWindowLock = NULL;
	}
	if (fTask != NULL) {
		task_deallocate(fTask);
		fTask = NULL;
	}
	IOUserClient::free();
}

void
UmGpuUserClient::closeWindow(void)
{
	IOLockLock(fWindowLock);
	IOMemoryMap * map = fWindowMap;
	IOBufferMemoryDescriptor * memory = fWindowMemory;

	fWindowMap = NULL;
	fWindowMemory = NULL;
	fWindowBase = 0;
	fWindowSize = 0;
	IOLockUnlock(fWindowLock);
	/* (the window's range goes, every span mapped in it with it) */
	OSSafeReleaseNULL(map);
	OSSafeReleaseNULL(memory);
}

int32_t
UmGpuUserClient::upcallThunk(void * ctx, uint32_t kind, const uint64_t * in, uint32_t nin, uint64_t * out)
{
	return static_cast<UmGpuUserClient *>(ctx)->upcall(kind, in, nin, out);
}

int32_t
UmGpuUserClient::upcall(uint32_t kind, const uint64_t * in, uint32_t nin, uint64_t * out)
{
	IOReturn r = kIOReturnSuccess;

	switch (kind) {
	case UMG_UP_RESERVE: {
		const uint64_t size = (in[0] + kUmGpuPage - 1) & ~(kUmGpuPage - 1);

		if (nin < 2 || size == 0 || size > um_gpu_region_size()) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fWindowLock);
		if (fWindowMap != NULL) {
			out[0] = fWindowBase;
			IOLockUnlock(fWindowLock);
			return kIOReturnSuccess;
		}
		/* (the process's own, made on its thread: its footprint counts only the pages it reads there) */
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithOptions(TASK_NULL,
		    kIODirectionInOut | kIOMemoryPageable | kIOMemoryPurgeable, size, kUmGpuPage);
		IOMemoryMap * map = memory != NULL ?
		    memory->createMappingInTask(fTask, 0, kIOMapAnywhere | kIOMapReadOnly, 0, size) : NULL;
		if (map == NULL) {
			IOLockUnlock(fWindowLock);
			OSSafeReleaseNULL(memory);
			IOLog("UmGpu: %s (%d): no window of 0x%llx bytes\n", fName, fPid, size);
			return kIOReturnNoMemory;
		}
		fWindowMemory = memory;
		fWindowMap = map;
		fWindowBase = map->getAddress();
		fWindowSize = size;
		out[0] = fWindowBase;
		IOLockUnlock(fWindowLock);
		return kIOReturnSuccess;
	}
	case UMG_UP_MAP:
	case UMG_UP_UNMAP: {
		const bool map = kind == UMG_UP_MAP;
		const uint64_t va = in[0], length = map ? in[2] : in[1], offset = map ? in[1] : 0;

		if (nin < (map ? 4u : 2u)) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fWindowLock);
		const uint64_t at = va - fWindowBase;
		if (fWindowMap == NULL) {
			r = kIOReturnNotOpen;
		} else if (va < fWindowBase || at > fWindowSize || length > fWindowSize - at || length == 0 ||
		    (at | length | offset) & (kUmGpuPage - 1) ||
		    (map && (offset > gUmGpuRegion->getLength() || length > gUmGpuRegion->getLength() - offset))) {
			r = kIOReturnBadArgument;
		} else if (map) {
			const IOOptionBits cache = (in[3] & UMG_MAP_WRITE_COMBINE) ? kIOMapWriteCombineCache : kIOMapCopybackCache;
			IOMemoryMap * m = gUmGpuRegion->createMappingInTask(fTask, va, kIOMapOverwrite | cache, offset, length);

			/* (the mapping stays: an overwrite mapping is never taken down by its release) */
			if (m != NULL) {
				m->release();
			} else {
				r = kIOReturnNoMemory;
			}
		} else {
			/* the window's own bytes, read-only, back over the span */
			IOMemoryMap * m = fWindowMemory->createMappingInTask(fTask, va, kIOMapOverwrite | kIOMapReadOnly, at, length);

			if (m != NULL) {
				m->release();
			} else {
				/* (the span stays mapped, and the process could reach what goes there next: its window goes) */
				IOLog("UmGpu: %s (%d): 0x%llx bytes at 0x%llx not taken back: the window goes\n", fName, fPid,
				    length, va);
				IOMemoryMap * window = fWindowMap;
				IOBufferMemoryDescriptor * memory = fWindowMemory;
				fWindowMap = NULL;
				fWindowMemory = NULL;
				fWindowBase = 0;
				fWindowSize = 0;
				IOLockUnlock(fWindowLock);
				OSSafeReleaseNULL(window);
				OSSafeReleaseNULL(memory);
				return kIOReturnSuccess;
			}
		}
		IOLockUnlock(fWindowLock);
		if (r != kIOReturnSuccess && r != kIOReturnNotOpen) {
			IOLog("UmGpu: %s (%d): 0x%llx bytes at 0x%llx not %s: 0x%x\n", fName, fPid, length, va,
			    map ? "mapped in" : "taken back", r);
		}
		return r;
	}
	case UMG_UP_RELEASE:
		closeWindow();
		return kIOReturnSuccess;
	case UMG_UP_PHYS: {
		if (nin < 2 || in[1] == 0) {
			return kIOReturnBadArgument;
		}
		IOMemoryDescriptor * md = IOMemoryDescriptor::withAddressRange(in[0], in[1], kIODirectionOutIn, fTask);

		if (md == NULL) {
			return kIOReturnBadArgument;
		}
		r = md->prepare(kIODirectionOutIn);
		if (r == kIOReturnSuccess) {
			IOByteCount segment = 0;

			out[0] = md->getPhysicalSegment(0, &segment, kIOMemoryMapperNone);
			md->complete(kIODirectionOutIn);
			r = out[0] != 0 ? kIOReturnSuccess : kIOReturnBadArgument;
		}
		md->release();
		return r;
	}
	default:
		return kIOReturnUnsupported;
	}
}

IOReturn
UmGpuUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch __unused, OSObject * target __unused, void * reference __unused)
{
	if (!fOpen) {
		return kIOReturnNotOpen;
	}
	if (fType == kUmGpuTypeAccelerator && selector == kUmGpuRgfxSurfaceWrites) {
		return surfaceWrites(args);
	}
	if (fType == kUmGpuTypeAccelerator && selector == kUmGpuRgfxSurfaceRetire) {
		if (args->scalarInputCount != 2) {
			return kIOReturnBadArgument;
		}
		if (gUmGpuWritesSaid < 80) {
			gUmGpuWritesSaid++;
			printf("um-gpu: %s[%d] retires queue %llu to buffer %llu at %llu ms\n", fName, fPid, args->scalarInput[0],
			    args->scalarInput[1], umGpuMs());
		}
		umGpuWritesRetire(fId, false, args->scalarInput[0], args->scalarInput[1]);
		return kIOReturnSuccess;
	}
	if (args->scalarInputCount > UMG_SCALARS || args->scalarOutputCount > UMG_SCALARS) {
		return kIOReturnBadArgument;
	}
	/*
	 * An OpenGL ES context's texture made the picture of a surface, held by the GPU alone (um_gles.h's SURFACE): only a
	 * frame of the window server's for the display (whose pixels nobody but the display reads), its size the surface's
	 * own; marked once gpud has done it, for the display's driver (MiniIOMobileFramebuffer scanoutOf). Any other surface
	 * is refused here, and the library copies it as before.
	 */
	MiniIOSurface * held = NULL;
	if (fType == UMG_GLES_CLIENT && selector == UMG_GLES_SURFACE) {
		if (args->scalarInputCount != 4 || args->scalarOutputCount < 3 || args->scalarInput[3] == 0 ||
		    args->scalarInput[3] > UINT32_MAX) {
			return kIOReturnBadArgument;
		}
		held = MiniIOSurfaceCopy((uint32_t)args->scalarInput[3]);
		if (held == NULL) {
			return kIOReturnNotFound;
		}
		if (!held->displayFrame || held->info.planeCount != 0 || held->info.bytesPerElement != 4) {
			MiniIOSurfaceDrop(held);
			return kIOReturnUnsupported;
		}
	}
	IOMemoryDescriptor * inDesc = args->structureInputDescriptor;
	IOMemoryDescriptor * outDesc = args->structureOutputDescriptor;
	const uint64_t inBytes = inDesc != NULL ? inDesc->getLength() : args->structureInputSize;
	const uint64_t outBytes = outDesc != NULL ? outDesc->getLength() : args->structureOutputSize;

	if (inBytes > UMG_STRUCT_MAX) {
		if (held != NULL) {
			MiniIOSurfaceDrop(held);
		}
		return kIOReturnBadArgument;
	}
	struct um_gpu_channel * ch = um_gpu_take();
	if (ch == NULL) {
		if (held != NULL) {
			MiniIOSurfaceDrop(held);
		}
		return kIOReturnNotReady;
	}
	struct umg_msg * m = um_gpu_message(ch);
	uint8_t * data = reinterpret_cast<uint8_t *>(m + 1);
	IOReturn r = kIOReturnSuccess;

	bzero(m, sizeof(*m));
	m->op = UMG_CALL;
	m->selector = selector;
	m->client = fId;
	m->pid = proc_selfpid();
	m->nscalars = (uint16_t)args->scalarInputCount;
	for (uint32_t i = 0; i < args->scalarInputCount; i++) {
		m->a[i] = args->scalarInput[i];
	}
	if (held != NULL) {
		/* (its size, as the surface has it) */
		m->a[4] = held->info.width;
		m->a[5] = held->info.height;
		m->nscalars = 6;
	}
	if (inDesc != NULL) {
		r = inDesc->prepare(kIODirectionOut);
		if (r == kIOReturnSuccess) {
			if (inDesc->readBytes(0, data, inBytes) != inBytes) {
				r = kIOReturnVMError;
			}
			inDesc->complete(kIODirectionOut);
		}
	} else if (inBytes != 0) {
		memcpy(data, args->structureInput, inBytes);
	}
	m->bytes = (uint32_t)inBytes;
	m->out_scalars = args->scalarOutputCount;
	m->out_bytes = (uint32_t)(outBytes < UMG_STRUCT_MAX ? outBytes : UMG_STRUCT_MAX);
	if (r == kIOReturnSuccess) {
		r = um_gpu_exchange(ch, upcallThunk, this);
	}
	if (r == kIOReturnSuccess) {
		r = m->ret;
		const uint32_t ns = m->nscalars < args->scalarOutputCount ? m->nscalars : args->scalarOutputCount;
		for (uint32_t i = 0; i < ns; i++) {
			args->scalarOutput[i] = m->a[i];
		}
		args->scalarOutputCount = ns;
		const uint32_t nb = m->bytes < outBytes ? m->bytes : (uint32_t)outBytes;
		if (outDesc != NULL) {
			if (nb != 0 && outDesc->prepare(kIODirectionIn) == kIOReturnSuccess) {
				outDesc->writeBytes(0, data, nb);
				outDesc->complete(kIODirectionIn);
			}
			args->structureOutputDescriptorSize = nb;
		} else {
			if (nb != 0) {
				memcpy(args->structureOutput, data, nb);
			}
			args->structureOutputSize = nb;
		}
	}
	um_gpu_give(ch);
	if (held != NULL) {
		if (r == kIOReturnSuccess && args->scalarOutputCount >= 3 && args->scalarOutput[2] == 0 && !held->gpuHeld) {
			held->gpuHeld = true;
			printf("um-gpu: %s[%d]: surface %u (%ux%u) is held by the GPU: the display is given its buffer\n", fName, fPid,
			    held->sid, held->info.width, held->info.height);
		}
		MiniIOSurfaceDrop(held);
	}
	return r;
}

/*
 * kRgfxAccelMethodSurfaceWrites: the surfaces a command buffer of the client's queue writes, words of 64 bits: the queue,
 * the buffer's seqno there, a count n, then n pairs of a shared block's region offset and its surface's IOSurfaceID.
 * Each surface's seed moves once for the write, and its locks and the display wait until the write retires.
 */
IOReturn
UmGpuUserClient::surfaceWrites(IOExternalMethodArguments * args)
{
	IOMemoryDescriptor * desc = args->structureInputDescriptor;
	const uint64_t size = desc != NULL ? desc->getLength() : args->structureInputSize;
	uint64_t words[kUmGpuWritesWords];
	uint64_t stale;

	if (args->scalarInputCount != 0 || size < 3 * sizeof(uint64_t) || size % sizeof(uint64_t) != 0 ||
	    size > sizeof(words) || gUmGpuWritesLock == NULL) {
		return kIOReturnBadArgument;
	}
	if (desc != NULL) {
		IOReturn r = desc->prepare(kIODirectionOut);

		if (r != kIOReturnSuccess) {
			return r;
		}
		r = desc->readBytes(0, words, size) == size ? kIOReturnSuccess : kIOReturnBadArgument;
		desc->complete(kIODirectionOut);
		if (r != kIOReturnSuccess) {
			return r;
		}
	} else {
		memcpy(words, args->structureInput, size);
	}
	const uint64_t count = words[2];
	if (count > (kUmGpuWritesWords - 3) / 2 || size != (3 + 2 * count) * sizeof(uint64_t)) {
		return kIOReturnBadArgument;
	}
	/* (first, the writes that have waited too long: a buffer whose retire never came) */
	nanoseconds_to_absolutetime((uint64_t)kUmGpuWriteStaleMs * NSEC_PER_MSEC, &stale);
	stale = mach_absolute_time() > stale ? mach_absolute_time() - stale : 0;
	if (stale != 0) {
		umGpuWritesRetire(0, false, 0, 0, stale);
	}
	if (gUmGpuWritesSaid < 40) {
		gUmGpuWritesSaid++;
		printf("um-gpu: %s[%d] names %llu writes of queue %llu buffer %llu at %llu ms, the first of IOSurface %llu\n", fName,
		    fPid, count, words[0], words[1], umGpuMs(), count != 0 ? words[4] : 0ull);
	}
	for (uint64_t i = 0; i < count; i++) {
		const uint64_t id = words[3 + 2 * i + 1];
		MiniIOSurface * s = id != 0 && id <= UINT32_MAX ? MiniIOSurfaceCopy((uint32_t)id) : NULL;

		if (s == NULL) {
			continue;
		}
		MiniIOSurfaceSeedForGPU(s);
		IOLockLock(gUmGpuWritesLock);
		if (gUmGpuWriteCount < kUmGpuWritesMax) {
			struct UmGpuWrite * w = &gUmGpuWrites[gUmGpuWriteCount++];

			w->surface = s;
			w->client = fId;
			w->queue = words[0];
			w->seqno = words[1];
			w->named = mach_absolute_time();
			s->gpuWrites++;
			s = NULL;
		}
		IOLockUnlock(gUmGpuWritesLock);
		if (s != NULL) {
			if (gUmGpuWritesTold < 8) {
				gUmGpuWritesTold++;
				printf("um-gpu: %u GPU writes of surfaces pending: one of IOSurface %u is not waited for\n",
				    kUmGpuWritesMax, (uint32_t)id);
			}
			MiniIOSurfaceDrop(s);
		}
	}
	return kIOReturnSuccess;
}

/*
 * (IOAcceleratorES::newUserClient) one of the three, opened in gpud; kIOReturnUnsupported for another type. Where gpud's
 * GPU is the phone's OpenGL ES (um_gles.h), a context of it (UMG_GLES_CLIENT) and nothing of reims-vgpu's.
 */
IOReturn
UmGpuNewUserClient(IOService * provider, task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties,
    IOUserClient ** handler)
{
	if (um_gpu_region_size() == 0) {
		return kIOReturnUnsupported;
	}
	if (um_gpu_kind() == UMG_KIND_GLES ? type != UMG_GLES_CLIENT :
	    type != kUmGpuTypeAccelerator && type != kUmGpuTypeSurfaces && (type & 0xffff) != kUmGpuTypeDevice) {
		return kIOReturnUnsupported;
	}
	if (gUmGpuWritesLock == NULL) {
		IOLock * lock = IOLockAlloc();

		if (lock != NULL && !OSCompareAndSwapPtr(NULL, lock, &gUmGpuWritesLock)) {
			IOLockFree(lock);
		}
	}
	if (gUmGpuRegion == NULL) {
		IODeviceMemory * region = IODeviceMemory::withRange(UMG_REGION_PHYS, um_gpu_region_size());

		if (region == NULL || !OSCompareAndSwapPtr(NULL, region, &gUmGpuRegion)) {
			OSSafeReleaseNULL(region);
		}
		if (gUmGpuRegion == NULL) {
			return kIOReturnNoMemory;
		}
	}
	UmGpuUserClient * client = OSTypeAlloc(UmGpuUserClient);

	if (client == NULL || !client->initWithTask(owningTask, securityID, type, properties) || !client->attach(provider)) {
		OSSafeReleaseNULL(client);
		return kIOReturnNoMemory;
	}
	if (!client->start(provider)) {
		client->detach(provider);
		client->release();
		return kIOReturnNoMemory;
	}
	IOReturn r = client->open();
	if (r != kIOReturnSuccess) {
		client->detach(provider);
		client->release();
		return r;
	}
	*handler = client;
	return kIOReturnSuccess;
}

#endif /* DARWIN_UM */

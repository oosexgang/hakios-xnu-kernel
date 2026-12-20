/*
 * IOSurfaceRootUserClient: what a process calls to make surfaces, find them by number or by port, lock them, set and copy their
 * values, and signal and wait for shared events (IOSurface.framework's IOConnectCallMethod selectors and IOConnectTrap traps, as
 * MiniIOSurfacePrivate.h numbers them). The surfaces themselves are MiniIOSurface.cpp's.
 */

#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitServer.h>                  /* ipc_port_copy_send_mqueue: a send right of its own for each waiting notification */
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSUnserialize.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/thread_call.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/board/services.h>
#include <sys/board/loader.h>
#include <sys/board/gpu.h>

#include "MiniIOSurfacePrivate.h"

/* darwin: once user space owns the console the kernel's IOLog reaches no log we can read: say it in the loader's */
#define IOLog(...) darwin_tl(__VA_ARGS__)

/* One surface as one client has it. */
struct minisurf_client_ref {
	uint32_t        writers;                /* write locks to release if the client exits */
	MiniIOSurface * surface;                /* held */
	IOMemoryMap *   map;                    /* the whole of it in the client's address space */
	IOMemoryMap *   pixelMap;               /* ... the pixels, where those are another client's memory */
	uint32_t        use[2];                 /* what this client added to the use counts */
	bool            detached;               /* the client let go of it and will release shortly */
};

class IOSurfaceRootUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOSurfaceRootUserClient);

	task_t                          fTask;          /* held (initWithTask): a call may come after its program is gone */
	bool                            fClosed;        /* clientClose(): no call is served after (set under gSurfaceLock) */
	struct minisurf_client_ref *    fRefs;
	uint32_t                        fRefCount;
	uint32_t                        fRefCapacity;
	IOExternalTrap                  fTraps[kSurfaceTrapCount];
	/* Under gEventLock. */
	struct {
		uint64_t                key;            /* the listener object's address (its reference's refcon); 0: a free place */
		OSAsyncReference64      ref;
		/*
		 * The call that added the listener handed over a send right to its wake port (which `ref` names), the driver's
		 * once the call succeeded: kept here, and given back when the listener is replaced, removed or forgotten.
		 */
		mach_port_t             port;
	}                               fListeners[16];
	OSArray *                       fEventMaps;     /* the event pages mapped into the task */

	struct minisurf_client_ref * findRef(uint32_t sid, bool detached);
	struct minisurf_client_ref * addRef(MiniIOSurface * surface);
	void dropRef(struct minisurf_client_ref * ref);
	IOReturn returnSurface(struct minisurf_client_ref * ref, bool known, IOExternalMethodArguments * args);
	IOReturn returnSurface26(struct minisurf_client_ref * ref, bool known, IOExternalMethodArguments * args);

	IOReturn method(uint32_t selector, IOExternalMethodArguments * args);
	IOReturn methodInit(IOExternalMethodArguments * args);
	IOReturn methodCreate(IOExternalMethodArguments * args);
	IOReturn methodLookup(IOExternalMethodArguments * args);
	IOReturn methodLookupFromPort(IOExternalMethodArguments * args);
	IOReturn methodCreatePort(IOExternalMethodArguments * args);
	IOReturn methodSetValue(IOExternalMethodArguments * args, const uint8_t * in, size_t inSize);
	IOReturn methodCopyValue(IOExternalMethodArguments * args, const uint8_t * in, size_t inSize);
	IOReturn methodRemoveValue(IOExternalMethodArguments * args, const uint8_t * in, size_t inSize);
	IOReturn methodSetBulkAttachments(const uint8_t * in, size_t inSize);

	IOReturn trapIncrementUseCount(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn trapDecrementUseCount(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn trapLock(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn trapUnlock(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn trapDetach(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn trapRelease(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn trapEventWait(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn trapEventSignal(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn trapRemoveBridgedValues(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn trapRemoveBulkAttachments(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn trapTransactions(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn trapUnsupported(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn methodSetBridgedKeys(const uint8_t * in, size_t inSize);
	MiniSharedEvent * copyEvent(mach_port_name_t name);
	IOReturn mapEvent(MiniSharedEvent * event, uint64_t * address);
	IOReturn methodEventCreate(IOExternalMethodArguments * args);
	IOReturn methodEventMap(IOExternalMethodArguments * args);
	IOReturn methodEventNotify(IOExternalMethodArguments * args);
	IOReturn methodEventAddListener(IOExternalMethodArguments * args);
	IOReturn methodEventRemoveListener(IOExternalMethodArguments * args);
	void forgetEventWaits(void);
	static void eventTell(MiniSharedEvent * event, uint64_t value);
	IOReturn lockCommon(uint32_t sid, uint32_t options, user_addr_t seedOut, bool locking);
	IOReturn useCountCommon(uint32_t sid, uint32_t category, int delta);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
	virtual IOExternalTrap * getTargetAndTrapForIndex(IOService ** targetP, UInt32 index) APPLE_KEXT_OVERRIDE;
	static mach_port_name_t makeSendRight(task_t task, MiniIOSurface * surface);
};

OSDefineMetaClassAndStructors(IOSurfaceRootUserClient, IOUserClient);

bool
IOSurfaceRootUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	/*
	 * (held, not only named: surfaces are mapped and ports looked up and made in it. A program that hands its connection
	 * to another and exits is gone before the connection is, and the other's calls -- refused once it has closed, but one
	 * may be on its way -- must not find a task that has been freed)
	 */
	fTask = owningTask;
	task_reference(fTask);
	{
		char procname[32] = "?";
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniIOSurface: opened by %s[%d], type %u\n", procname, proc_selfpid(), (unsigned) type);
	}
	return true;
}

bool
IOSurfaceRootUserClient::start(IOService * provider)
{
	if (!IOUserClient::start(provider)) {
		return false;
	}
	fTraps[kSurfaceTrapIncrementUseCount].func = (IOTrap) & IOSurfaceRootUserClient::trapIncrementUseCount;
	fTraps[kSurfaceTrapDecrementUseCount].func = (IOTrap) & IOSurfaceRootUserClient::trapDecrementUseCount;
	fTraps[kSurfaceTrapLock].func = (IOTrap) & IOSurfaceRootUserClient::trapLock;
	fTraps[kSurfaceTrapUnlock].func = (IOTrap) & IOSurfaceRootUserClient::trapUnlock;
	fTraps[kSurfaceTrapDetach].func = (IOTrap) & IOSurfaceRootUserClient::trapDetach;
	fTraps[kSurfaceTrapRelease].func = (IOTrap) & IOSurfaceRootUserClient::trapRelease;
	fTraps[kSurfaceTrapEventWait].func = (IOTrap) & IOSurfaceRootUserClient::trapEventWait;
	fTraps[kSurfaceTrapEventSignal].func = (IOTrap) & IOSurfaceRootUserClient::trapEventSignal;
	fTraps[kSurfaceTrapRemoveCoreVideoBridgedValues].func = (IOTrap) & IOSurfaceRootUserClient::trapRemoveBridgedValues;
	fTraps[kSurfaceTrapRemoveBulkAttachments].func = (IOTrap) & IOSurfaceRootUserClient::trapRemoveBulkAttachments;
	fTraps[kSurfaceTrapSignalEvent].func = (IOTrap) & IOSurfaceRootUserClient::trapUnsupported;
	fTraps[kSurfaceTrapAppendTransaction].func = (IOTrap) & IOSurfaceRootUserClient::trapTransactions;
	fTraps[kSurfaceTrapPruneTransactionList].func = (IOTrap) & IOSurfaceRootUserClient::trapTransactions;
	for (unsigned i = 0; i < kSurfaceTrapCount; i++) {
		fTraps[i].object = this;
	}
	return true;
}

IOReturn
IOSurfaceRootUserClient::clientClose(void)
{
	/* (first: whoever else has the connection -- it was handed on -- is not served in the place of the program that is gone) */
	IOLockLock(gSurfaceLock);
	fClosed = true;
	IOLockUnlock(gSurfaceLock);
	forgetEventWaits();
	IOLockLock(gSurfaceLock);
	while (fRefCount != 0) {
		dropRef(&fRefs[fRefCount - 1]);
	}
	IOLockUnlock(gSurfaceLock);
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
IOSurfaceRootUserClient::free(void)
{
	if (fRefs != NULL) {
		if (gSurfaceLock != NULL) {
			IOLockLock(gSurfaceLock);
			while (fRefCount != 0) {
				dropRef(&fRefs[fRefCount - 1]);
			}
			IOLockUnlock(gSurfaceLock);
		}
		IODelete(fRefs, struct minisurf_client_ref, fRefCapacity);
		fRefs = NULL;
	}
	forgetEventWaits();
	OSSafeReleaseNULL(fEventMaps);
	if (fTask != NULL) {
		task_deallocate(fTask);
		fTask = NULL;
	}
	IOUserClient::free();
}

/* All three with the lock held. */
struct minisurf_client_ref *
IOSurfaceRootUserClient::findRef(uint32_t sid, bool detached)
{
	for (uint32_t i = 0; i < fRefCount; i++) {
		if (fRefs[i].surface->sid == sid && fRefs[i].detached == detached) {
			return &fRefs[i];
		}
	}
	return NULL;
}

struct minisurf_client_ref *
IOSurfaceRootUserClient::addRef(MiniIOSurface * surface)
{
	struct minisurf_client_ref * ref;
	IOMemoryMap * map;

	if (fRefCount == fRefCapacity) {
		uint32_t capacity = fRefCapacity ? fRefCapacity * 2 : 16;
		struct minisurf_client_ref * refs = IONew(struct minisurf_client_ref, capacity);

		if (refs == NULL) {
			return NULL;
		}
		if (fRefs != NULL) {
			memcpy(refs, fRefs, fRefCount * sizeof(*refs));
			IODelete(fRefs, struct minisurf_client_ref, fRefCapacity);
		}
		fRefs = refs;
		fRefCapacity = capacity;
	}
	map = surface->memory->createMappingInTask(fTask, 0, kIOMapAnywhere | surface->memoryCache);
	if (map == NULL) {
		IOLog("MiniIOSurface: cannot map surface %u (%u bytes) into the client\n", surface->sid, surface->info.allocSize);
		return NULL;
	}
	ref = &fRefs[fRefCount++];
	bzero(ref, sizeof(*ref));
	ref->surface = surface;
	ref->map = map;
	if (surface->client != NULL && surface->clientTask != fTask) {
		ref->pixelMap = surface->client->createMappingInTask(fTask, 0, kIOMapAnywhere);
	}
	surfaceHold(surface);
	return ref;
}

void
IOSurfaceRootUserClient::dropRef(struct minisurf_client_ref * ref)
{
	MiniIOSurface * s = ref->surface;

	if (ref->writers != 0) {
		IOLockLock(s->snapshotLock);
		s->writers -= ref->writers;
		IOLockUnlock(s->snapshotLock);
	}
	for (unsigned c = 0; c < 2; c++) {
		s->useCount[c] -= ref->use[c];
	}
	s->shared()->useCount = (uint64_t) s->useCount[1] << 32 | s->useCount[0];
	OSSafeReleaseNULL(ref->map);
	OSSafeReleaseNULL(ref->pixelMap);
	*ref = fRefs[--fRefCount];
	surfaceUnhold(s);
}

static uint32_t
resultSize(const MiniIOSurface * s)
{
	uint32_t planes = s->info.planeCount ? s->info.planeCount : 1;

	return (uint32_t) (sizeof(struct minisurf_result) + planes * sizeof(struct minisurf_plane));
}

/*
 * The description Darwin 26's IOSurface.framework takes (it reserves 0xc68 bytes for it, and copies it to
 * offset 0x70 of its client object, where its getters read it): the Darwin 16.5 one with the sizes widened
 * to 64 bits. In the header, allocSize, width, height, bytesPerRow and offset become 64-bit and what
 * follows them moves down; each plane's first six words (width, height, -, offset, bytesPerRow, size)
 * become 64-bit and the rest of the plane moves down by 0x18, so a plane is 0x98 bytes.
 */
#define MINISURF_RESULT26_HEADER 0x88
#define MINISURF_PLANE26_SIZE    0x98
#define MINISURF_RESULT26_MAX    (MINISURF_RESULT26_HEADER + 20 * MINISURF_PLANE26_SIZE)
static_assert(MINISURF_RESULT26_MAX == 0xc68, "Darwin 26 result size");

static void
put64(uint8_t * p, size_t at, uint64_t v)
{
	memcpy(p + at, &v, sizeof(v));
}

static void
put32(uint8_t * p, size_t at, uint32_t v)
{
	memcpy(p + at, &v, sizeof(v));
}

IOReturn
IOSurfaceRootUserClient::returnSurface26(struct minisurf_client_ref * ref, bool known, IOExternalMethodArguments * args)
{
	MiniIOSurface * s = ref->surface;
	const struct minisurf_result * i = &s->info;
	uint32_t planes = i->planeCount ? i->planeCount : 1;
	uint32_t size = MINISURF_RESULT26_HEADER + planes * MINISURF_PLANE26_SIZE;
	uint8_t * r = (uint8_t *) args->structureOutput;
	mach_vm_address_t address = ref->map->getAddress();

	if (r == NULL || args->structureOutputSize < size) {
		return kIOReturnBadArgument;
	}
	bzero(r, size);
	put64(r, 0x00, known ? ~0ULL : s->client == NULL ? address + PAGE_SIZE :
	    ref->pixelMap != NULL ? ref->pixelMap->getAddress() : s->clientAddress);
	put64(r, 0x08, address);
	put64(r, 0x10, address + MINISURF_AUX_OFFSET);
	put32(r, 0x18, i->sid);
	put64(r, 0x20, i->allocSize);
	put64(r, 0x28, i->width);
	put64(r, 0x30, i->height);
	put64(r, 0x38, i->bytesPerRow);
	put64(r, 0x40, i->offset);
	put32(r, 0x48, i->pixelFormat);
	put32(r, 0x58, i->planeCount);
	/* bytesPerElement .. lockSeed, then subsampling .. protectionOptions: as in Darwin 16.5, 0x20 further on */
	memcpy(r + 0x60, (const uint8_t *) i + 0x40, 0x88 - 0x60);
	for (uint32_t k = 0; k < planes; k++) {
		const struct minisurf_plane * p = &s->planes[k];
		uint8_t * o = r + MINISURF_RESULT26_HEADER + k * MINISURF_PLANE26_SIZE;

		put64(o, 0x00, p->width);
		put64(o, 0x08, p->height);
		put64(o, 0x18, p->offset);
		put64(o, 0x20, p->bytesPerRow);
		put64(o, 0x28, p->size);
		memcpy(o + 0x30, (const uint8_t *) p + 0x18, sizeof(*p) - 0x18);
	}
	args->structureOutputSize = size;
	return kIOReturnSuccess;
}

/* Describe the surface to the client. known: it has the surface already, do not build a second view. */
IOReturn
IOSurfaceRootUserClient::returnSurface(struct minisurf_client_ref * ref, bool known, IOExternalMethodArguments * args)
{
	MiniIOSurface * s = ref->surface;
	uint32_t size = resultSize(s);
	struct minisurf_result * r = (struct minisurf_result *) args->structureOutput;
	mach_vm_address_t address = ref->map->getAddress();

	if (r == NULL || args->structureOutputSize < size) {
		return kIOReturnBadArgument;
	}
	if (args->structureOutputSize >= MINISURF_RESULT26_MAX) {
		return returnSurface26(ref, known, args);
	}
	*r = s->info;
	memcpy(r + 1, s->planes, size - sizeof(*r));
	r->shared = address;
	r->aux = address + MINISURF_AUX_OFFSET;
	r->base = known ? ~0ULL : s->client == NULL ? address + PAGE_SIZE :
	    ref->pixelMap != NULL ? ref->pixelMap->getAddress() : s->clientAddress;
	args->structureOutputSize = size;
	return kIOReturnSuccess;
}

IOReturn
IOSurfaceRootUserClient::methodInit(IOExternalMethodArguments * args)
{
	struct {
		uint32_t allocAlignMask;
		uint32_t rowAlignMask;
		uint32_t maxBytesPerRow;
		uint32_t maxWidth;
		uint32_t maxHeight;
		uint16_t reserved;
		uint16_t version;
	} reply;

	/*
	 * Darwin 26 (IOSurface.framework, _iosConnectInitalize) asks for 0x28 bytes: the same limits with the
	 * maxima widened to 64 bits, a byte at 0x20 it reads in IOSurfaceClientInitDetachModeCode and
	 * IOSurfaceClientSetIndexedTimestamp (left 0), and the version, which must be 1, at 0x22.
	 */
	struct {
		uint32_t allocAlignMask;
		uint32_t rowAlignMask;
		uint64_t maxBytesPerRow;
		uint64_t maxWidth;
		uint64_t maxHeight;
		uint8_t  features;
		uint8_t  reserved;
		uint16_t version;
		uint32_t reserved2;
	} reply26;

	static_assert(sizeof(reply) == 0x18, "init reply");
	static_assert(sizeof(reply26) == 0x28, "init reply (Darwin 26)");
	if (args->structureOutput != NULL && args->structureOutputSize >= sizeof(reply26)) {
		bzero(&reply26, sizeof(reply26));
		reply26.allocAlignMask = (uint32_t) PAGE_MASK;
		reply26.rowAlignMask = MINISURF_ROW_ALIGN - 1;
		reply26.maxBytesPerRow = MINISURF_MAX_BYTES_PER_ROW;
		reply26.maxWidth = MINISURF_MAX_DIMENSION;
		reply26.maxHeight = MINISURF_MAX_DIMENSION;
		reply26.version = 1;
		memcpy(args->structureOutput, &reply26, sizeof(reply26));
		args->structureOutputSize = sizeof(reply26);
		return kIOReturnSuccess;
	}
	if (args->structureOutput == NULL || args->structureOutputSize < sizeof(reply)) {
		return kIOReturnBadArgument;
	}
	reply.allocAlignMask = (uint32_t) PAGE_MASK;
	reply.rowAlignMask = MINISURF_ROW_ALIGN - 1;
	reply.maxBytesPerRow = MINISURF_MAX_BYTES_PER_ROW;
	reply.maxWidth = MINISURF_MAX_DIMENSION;
	reply.maxHeight = MINISURF_MAX_DIMENSION;
	reply.reserved = 0;
	reply.version = 1;
	memcpy(args->structureOutput, &reply, sizeof(reply));
	args->structureOutputSize = sizeof(reply);
	return kIOReturnSuccess;
}

/* The serialized object in a request, or NULL. */
static OSObject *
unserialize(const uint8_t * data, size_t size)
{
	if (data == NULL || size < 4) {
		return NULL;
	}
	return OSUnserializeXML((const char *) data, size, NULL);
}

IOReturn
IOSurfaceRootUserClient::methodCreate(IOExternalMethodArguments * args)
{
	IOReturn ret;
	IOMemoryMap * inMap = NULL;
	const uint8_t * in = (const uint8_t *) args->structureInput;
	size_t inSize = args->structureInputSize;
	OSObject * obj;
	OSDictionary * props;
	MiniIOSurface * s;
	struct minisurf_client_ref * ref;
	uint64_t began = mach_absolute_time();

	if (args->scalarInputCount >= 1 && args->scalarInput[0] != 0) {
		IOLog("MiniIOSurface: child surfaces are not supported (parent %llu)\n", args->scalarInput[0]);
		return kIOReturnUnsupported;
	}
	if (args->structureInputDescriptor != NULL) {
		inMap = args->structureInputDescriptor->map(kIOMapReadOnly);
		if (inMap == NULL) {
			return kIOReturnNoMemory;
		}
		in = (const uint8_t *) inMap->getVirtualAddress();
		inSize = inMap->getLength();
	}
	obj = unserialize(in, inSize);
	OSSafeReleaseNULL(inMap);
	props = OSDynamicCast(OSDictionary, obj);
	if (props == NULL) {
		OSSafeReleaseNULL(obj);
		return kIOReturnBadArgument;
	}
	uint64_t made_at = mach_absolute_time();
	s = surfaceCreate(props, &ret);
	made_at = mach_absolute_time() - made_at;
	if (s == NULL) {
		IOLog("MiniIOSurface: create failed 0x%x: %ux%u format 0x%x alloc %u\n", ret,
		    dictNumber(props, "IOSurfaceWidth", 0), dictNumber(props, "IOSurfaceHeight", 0),
		    dictNumber(props, "IOSurfacePixelFormat", 0), dictNumber(props, "IOSurfaceAllocSize", 0));
		props->release();
		return ret;
	}
	{
		char procname[32] = "?";
		static unsigned keysSaid;

		proc_selfname(procname, sizeof(procname));
		/* what a traced program asks for, key by key (the first few surfaces) */
		if (gSurfaceTraceOf[0] != 0 && strncmp(procname, gSurfaceTraceOf, strlen(gSurfaceTraceOf)) == 0 && keysSaid++ < 12) {
			OSCollectionIterator * keys = OSCollectionIterator::withCollection(props);
			char line[512];
			size_t used = 0;
			OSSymbol * key;

			line[0] = 0;
			while (keys != NULL && (key = OSDynamicCast(OSSymbol, keys->getNextObject())) != NULL && used < sizeof(line)) {
				OSNumber * n = OSDynamicCast(OSNumber, props->getObject(key));
				OSString * text = OSDynamicCast(OSString, props->getObject(key));
				OSBoolean * yes = OSDynamicCast(OSBoolean, props->getObject(key));

				if (text != NULL) {
					used += (size_t) snprintf(line + used, sizeof(line) - used, " %s=\"%s\"", key->getCStringNoCopy(),
					    text->getCStringNoCopy());
				} else if (yes != NULL) {
					used += (size_t) snprintf(line + used, sizeof(line) - used, " %s=%s", key->getCStringNoCopy(),
					    yes->isTrue() ? "true" : "false");
				} else {
					used += (size_t) snprintf(line + used, sizeof(line) - used, " %s=%lld", key->getCStringNoCopy(),
					    n ? (long long) n->unsigned64BitValue() : -1LL);
				}
			}
			OSSafeReleaseNULL(keys);
			traceLine("MiniIOSurface: %s asks for a surface with%s\n", procname, line);
		}
	}
	props->release();
	{
		char procname[32] = "?";

		proc_selfname(procname, sizeof(procname));
		if (gSurfaceTraceOf[0] != 0 && strncmp(procname, gSurfaceTraceOf, strlen(gSurfaceTraceOf)) != 0) {
			procname[0] = 0;        /* (not one of those asked about: not counted) */
		}
		if (procname[0] != 0 && gSurfaceTraced < gSurfaceTrace) {
			s->traced = gSurfaceTraceOf[0] != 0;
		}
	}
	if (s->traced || (gSurfaceTraceOf[0] == 0 && gSurfaceTraced < gSurfaceTrace)) {
		char procname[32] = "?";

		gSurfaceTraced++;
		proc_selfname(procname, sizeof(procname));
		traceLine("MiniIOSurface: %s[%d] created surface %u: %ux%u '%c%c%c%c', %u bytes per row, %u planes, %u bytes\n",
		    procname, proc_selfpid(), s->sid, s->info.width, s->info.height, (int) (s->info.pixelFormat >> 24 & 0xff),
		    (int) (s->info.pixelFormat >> 16 & 0xff), (int) (s->info.pixelFormat >> 8 & 0xff),
		    (int) (s->info.pixelFormat & 0xff), s->info.bytesPerRow, s->info.planeCount, s->info.allocSize);
	}

	uint64_t mapped_at = mach_absolute_time();
	/* (read now: where the client got no reference, the hold given up below was the last and s is gone) */
	bool big = s->info.allocSize >= SURFACE_KEEP_FROM;
	IOLockLock(gSurfaceLock);
	ref = addRef(s);
	ret = ref ? returnSurface(ref, false, args) : kIOReturnNoMemory;
	if (ref != NULL && ret != kIOReturnSuccess) {
		dropRef(ref);
	}
	surfaceUnhold(s);                       /* the creator's hold; the client's own is in the ref */
	IOLockUnlock(gSurfaceLock);
	mapped_at = mach_absolute_time() - mapped_at;
	OSAddAtomic64((SInt64) (mach_absolute_time() - began), (SInt64 *) &gSurfaceMaking);
	OSIncrementAtomic(&gSurfacesMade);
	if (big) {
		/* the big ones (the window server's of the whole display): where the time to make one goes, every 5 s */
		static uint64_t since, all, making, mapping;
		static uint32_t count;
		uint64_t now = mach_absolute_time(), ns;

		count++;
		all += now - began;
		making += made_at;
		mapping += mapped_at;
		absolutetime_to_nanoseconds(now - since, &ns);
		if (since == 0) {
			since = now;
		} else if (ns >= 5 * NSEC_PER_SEC) {
			uint64_t a, m, p;

			absolutetime_to_nanoseconds(all, &a);
			absolutetime_to_nanoseconds(making, &m);
			absolutetime_to_nanoseconds(mapping, &p);
			IOLog("MiniIOSurface: %u big surfaces made, %llu us each: %llu getting the memory and the surface, %llu mapping it "
			    "for its maker; memory not kept as somebody else had it %u times, a piece kept longer put out for it %u times\n",
			    count, a / 1000 / count, m / 1000 / count, p / 1000 / count, OSBitAndAtomic(0, &gSurfacesNotKept[0]),
			    OSBitAndAtomic(0, &gSurfacesNotKept[1]));
			since = now;
			count = 0;
			all = making = mapping = 0;
		}
	}
	return ret;
}

IOReturn
IOSurfaceRootUserClient::methodLookup(IOExternalMethodArguments * args)
{
	IOReturn ret = kIOReturnNotFound;
	uint32_t sid;
	struct minisurf_client_ref * ref;

	if (args->scalarInputCount < 1) {
		return kIOReturnBadArgument;
	}
	sid = (uint32_t) args->scalarInput[0];
	IOLockLock(gSurfaceLock);
	ref = findRef(sid, false);
	if (ref == NULL && sid != 0 && sid < MINISURF_TABLE_SIZE && gSurfaceTable[sid] != NULL) {
		ref = addRef(gSurfaceTable[sid]);
		if (ref == NULL) {
			ret = kIOReturnNoMemory;
		}
	}
	if (ref != NULL) {
		ret = returnSurface(ref, false, args);
	}
	IOLockUnlock(gSurfaceLock);
	return ret;
}

IOReturn
IOSurfaceRootUserClient::methodLookupFromPort(IOExternalMethodArguments * args)
{
	IOReturn ret;
	OSObject * obj = NULL;
	IOSurfaceSendRight * right;
	struct minisurf_client_ref * ref;
	bool known;

	if (args->scalarInputCount < 1) {
		return kIOReturnBadArgument;
	}
	ret = copyObjectForPortNameInTask(fTask, (mach_port_name_t) args->scalarInput[0], &obj);
	right = OSDynamicCast(IOSurfaceSendRight, obj);
	if (ret != kIOReturnSuccess || right == NULL || right->surface == NULL) {
		static unsigned said;

		if (said++ < 48) {
			char procname[32] = "?";

			proc_selfname(procname, sizeof(procname));
			traceLine("MiniIOSurface: %s[%d] looked up a surface from port %#llx: %s\n", procname, proc_selfpid(),
			    args->scalarInput[0], ret != kIOReturnSuccess ? "no object behind the port" : obj ? "not a surface's port" :
			    "no surface");
		}
		OSSafeReleaseNULL(obj);
		return kIOReturnBadArgument;
	}
	{
		static unsigned found;

		if (found++ < 48) {
			char procname[32] = "?";

			proc_selfname(procname, sizeof(procname));
			traceLine("MiniIOSurface: %s[%d] found surface %u (%ux%u) from port %#llx (%u found)\n", procname, proc_selfpid(),
			    right->surface->sid, right->surface->info.width, right->surface->info.height, args->scalarInput[0], found);
		}
	}
	IOLockLock(gSurfaceLock);
	ref = findRef(right->surface->sid, false);
	known = ref != NULL;
	if (ref == NULL) {
		ref = addRef(right->surface);
	}
	ret = ref ? returnSurface(ref, known, args) : kIOReturnNoMemory;
	IOLockUnlock(gSurfaceLock);
	if (right->surface->traced) {
		char procname[32] = "?";
		uint32_t format = right->surface->info.pixelFormat, nonzero = 0, first = 0, middle = 0;
		const uint8_t * pixels = right->surface->kpixels;
		uint32_t size = right->surface->info.allocSize;

		/* what is in it by now: how many of its bytes are not zero, its first pixel and one in the middle */
		for (uint32_t at = 0; pixels != NULL && at < size; at += 64) {
			nonzero += pixels[at] != 0 || pixels[at + 1] != 0 || pixels[at + 2] != 0 || pixels[at + 3] != 0;
		}
		if (pixels != NULL && size >= 8) {
			memcpy(&first, pixels, 4);
			memcpy(&middle, pixels + (size / 2 & ~3u), 4);
		}
		proc_selfname(procname, sizeof(procname));
		traceLine("MiniIOSurface: %s[%d] looked up surface %u (%ux%u '%c%c%c%c') from a port: %#x; of every 64 bytes %u of %u "
		    "begin with a pixel that is not 0, the first 0x%08x, one in the middle 0x%08x\n", procname, proc_selfpid(),
		    right->surface->sid, right->surface->info.width, right->surface->info.height, (int) (format >> 24 & 0xff),
		    (int) (format >> 16 & 0xff), (int) (format >> 8 & 0xff), (int) (format & 0xff), ret, nonzero, size / 64, first, middle);
	}
	obj->release();
	return ret;
}

mach_port_name_t
IOSurfaceRootUserClient::makeSendRight(task_t task, MiniIOSurface * s)
{
	IOSurfaceSendRight * right;
	mach_port_name_t name = 0;

	right = OSTypeAlloc(IOSurfaceSendRight);
	if (right == NULL || !right->init()) {
		OSSafeReleaseNULL(right);
		return 0;
	}
	IOLockLock(gSurfaceLock);
	surfaceHold(s);                         /* for as long as the send right exists */
	IOLockUnlock(gSurfaceLock);
	right->surface = s;
	copyPortNameForObjectInTask(task, right, &name);
	right->release();
	return name;
}

mach_port_name_t
MiniIOSurfaceMakeSendRight(task_t task, MiniIOSurface * surface)
{
	return IOSurfaceRootUserClient::makeSendRight(task, surface);
}

IOReturn
IOSurfaceRootUserClient::methodCreatePort(IOExternalMethodArguments * args)
{
	MiniIOSurface * s;
	mach_port_name_t name;

	if (args->scalarInputCount < 1 || args->scalarOutputCount < 1) {
		return kIOReturnBadArgument;
	}
	s = MiniIOSurfaceCopy((uint32_t) args->scalarInput[0]);
	if (s == NULL) {
		static unsigned missed;

		/* backboardd looked up port 0 for the wallpaper's surfaces: a maker's port that was never made */
		if (missed++ < 32) {
			char procname[32] = "?";

			proc_selfname(procname, sizeof(procname));
			traceLine("MiniIOSurface: %s[%d] asked a port for surface %llu, which is not there\n", procname, proc_selfpid(),
			    args->scalarInput[0]);
		}
		return kIOReturnNotFound;
	}
	name = makeSendRight(fTask, s);
	{
		static unsigned made;

		if (made++ < 48 || name == 0) {
			char procname[32] = "?";

			proc_selfname(procname, sizeof(procname));
			traceLine("MiniIOSurface: %s[%d] port for surface %u (%ux%u): %#x (%u ports made)\n", procname, proc_selfpid(), s->sid,
			    s->info.width, s->info.height, name, made);
		}
	}
	if (s->traced) {
		char procname[32] = "?";

		proc_selfname(procname, sizeof(procname));
		traceLine("MiniIOSurface: %s[%d] made a port for surface %u: %#x\n", procname, proc_selfpid(), s->sid, name);
	}
	MiniIOSurfaceDrop(s);
	args->scalarOutput[0] = name;
	args->scalarOutputCount = 1;
	return name != 0 ? kIOReturnSuccess : kIOReturnNoMemory;
}

/*
 * Requests about values start with a header of 12 bytes, the surface number in the first 4 (iOS 27's IOSurface: Apple's
 * framework leaves the rest unwritten, or puts a flag at 8 in a copy); the serialized value or the key follows. The reply
 * to a change is the new seed; to a copy, the same 12 bytes with the seed at 4, then the serialized value. The header
 * was 8 bytes in iOS 16.5, which this file was written against: read as such, every value set on iOS 27 was refused (the
 * serialized array read 4 bytes early), a key lost its first 4 characters and a copy its first 4 bytes, so no value
 * reached another process or stayed in the one that set it (IOSurfaceSetValue, then IOSurfaceCopyValue in the same
 * process: nothing), and a copy of a surface's values ended in "IOCFUnserialize: syntax error" and a crash.
 * (VALUE_HEADER, at the top.)
 */
static IOReturn
returnSeed(IOExternalMethodArguments * args, uint32_t seed)
{
	if (args->structureOutput != NULL && args->structureOutputSize >= sizeof(seed)) {
		memcpy(args->structureOutput, &seed, sizeof(seed));
		args->structureOutputSize = sizeof(seed);
	}
	return kIOReturnSuccess;
}

IOReturn
IOSurfaceRootUserClient::methodSetValue(IOExternalMethodArguments * args, const uint8_t * in, size_t inSize)
{
	uint32_t sid, seed = 0;
	OSObject * obj;
	OSArray * array;
	struct minisurf_client_ref * ref;
	IOReturn ret = kIOReturnBadArgument;

	if (inSize < VALUE_HEADER + 4) {
		return kIOReturnBadArgument;
	}
	memcpy(&sid, in, sizeof(sid));
	obj = unserialize(in + VALUE_HEADER, inSize - VALUE_HEADER);
	array = OSDynamicCast(OSArray, obj);
	if (array == NULL) {
		OSSafeReleaseNULL(obj);
		return kIOReturnBadArgument;
	}
	IOLockLock(gSurfaceLock);
	ref = findRef(sid, false);
	if (ref == NULL) {
		ret = kIOReturnNotFound;
	} else if (ref->surface->values != NULL) {
		MiniIOSurface * s = ref->surface;
		OSString * key = OSDynamicCast(OSString, array->getObject(1));
		OSDictionary * all = OSDynamicCast(OSDictionary, array->getObject(0));

		if (array->getCount() == 2 && key != NULL) {
			s->values->setObject(key, array->getObject(0));         /* [value, key] */
			ret = kIOReturnSuccess;
		} else if (array->getCount() == 1 && all != NULL) {
			s->values->merge(all);                                   /* [all the values] */
			ret = kIOReturnSuccess;
		}
		if (ret == kIOReturnSuccess) {
			s->updateValuesState();
			seed = s->shared()->valuesSeed;
		}
	}
	IOLockUnlock(gSurfaceLock);
	obj->release();
	return ret == kIOReturnSuccess ? returnSeed(args, seed) : ret;
}

/* The keys after a 12-byte header (IOSurfaceClientSetCoreVideoBridgedKeys leaves it unwritten): every process sends the
 * same list, the last one is kept. */
IOReturn
IOSurfaceRootUserClient::methodSetBridgedKeys(const uint8_t * in, size_t inSize)
{
	OSObject * obj;
	OSArray * keys;

	if (inSize <= 12) {
		return kIOReturnBadArgument;
	}
	obj = unserialize(in + 12, inSize - 12);
	keys = OSDynamicCast(OSArray, obj);
	if (keys == NULL) {
		OSSafeReleaseNULL(obj);
		return kIOReturnBadArgument;
	}
	for (unsigned i = 0; i < keys->getCount(); i++) {
		if (OSDynamicCast(OSString, keys->getObject(i)) == NULL) {
			obj->release();
			return kIOReturnBadArgument;
		}
	}
	IOLockLock(gSurfaceLock);
	OSArray * old = gBridgedKeys;
	gBridgedKeys = keys;            /* (obj's reference) */
	IOLockUnlock(gSurfaceLock);
	OSSafeReleaseNULL(old);
	return kIOReturnSuccess;
}

IOReturn
IOSurfaceRootUserClient::methodRemoveValue(IOExternalMethodArguments * args, const uint8_t * in, size_t inSize)
{
	uint32_t sid, seed = 0;
	struct minisurf_client_ref * ref;
	IOReturn ret = kIOReturnNotFound;

	if (inSize < VALUE_HEADER + 1 || in[inSize - 1] != 0) {
		return kIOReturnBadArgument;
	}
	memcpy(&sid, in, sizeof(sid));
	IOLockLock(gSurfaceLock);
	ref = findRef(sid, false);
	if (ref != NULL && ref->surface->values != NULL) {
		MiniIOSurface * s = ref->surface;
		const char * key = (const char *) in + VALUE_HEADER;

		if (key[0] == 0) {
			s->values->flushCollection();
		} else {
			s->values->removeObject(key);
		}
		s->updateValuesState();
		seed = s->shared()->valuesSeed;
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gSurfaceLock);
	return ret == kIOReturnSuccess ? returnSeed(args, seed) : ret;
}

/* The reply: 4 bytes unused, the seed, 4 bytes unused, then the serialized value (a dictionary when all were asked for). */
IOReturn
IOSurfaceRootUserClient::methodCopyValue(IOExternalMethodArguments * args, const uint8_t * in, size_t inSize)
{
	uint32_t sid, header[VALUE_HEADER / 4] = { 0, 0, 0 };
	struct minisurf_client_ref * ref;
	OSSerialize * s = NULL;
	IOReturn ret = kIOReturnNotFound;
	uint32_t length = 0, total;

	if (inSize < VALUE_HEADER + 1 || in[inSize - 1] != 0) {
		return kIOReturnBadArgument;
	}
	memcpy(&sid, in, sizeof(sid));
	IOLockLock(gSurfaceLock);
	ref = findRef(sid, false);
	if (ref != NULL && ref->surface->values != NULL) {
		const char * key = (const char *) in + VALUE_HEADER;
		OSObject * value = key[0] ? ref->surface->values->getObject(key) : ref->surface->values;

		header[1] = ref->surface->shared()->valuesSeed;
		ret = kIOReturnSuccess;
		if (value != NULL && (key[0] != 0 || ref->surface->values->getCount() != 0)) {
			s = OSSerialize::binaryWithCapacity(4096);
			if (s == NULL || !value->serialize(s)) {
				ret = kIOReturnNoMemory;
			} else {
				length = s->getLength();
			}
		}
	}
	IOLockUnlock(gSurfaceLock);

	total = (uint32_t) sizeof(header) + length;
	if (ret == kIOReturnSuccess) {
		if (args->structureOutputDescriptor != NULL) {
			IOMemoryDescriptor * out = args->structureOutputDescriptor;

			if (out->getLength() < total) {
				ret = kIOReturnNoSpace;
			} else if ((ret = out->prepare()) == kIOReturnSuccess) {
				out->writeBytes(0, header, sizeof(header));
				if (length != 0) {
					out->writeBytes(sizeof(header), s->text(), length);
				}
				out->complete();
				args->structureOutputDescriptorSize = total;
			}
		} else if (args->structureOutput == NULL || args->structureOutputSize < total) {
			ret = kIOReturnNoSpace;
		} else {
			memcpy(args->structureOutput, header, sizeof(header));
			if (length != 0) {
				memcpy((uint8_t *) args->structureOutput + sizeof(header), s->text(), length);
			}
			args->structureOutputSize = total;
		}
	}
	OSSafeReleaseNULL(s);
	return ret;
}

/*
 * Colour space, transfer function and the like: a fixed structure kept in the shared page (attachments), by field,
 * as iOS 27's IOSurface lays it out (getDirtyMask: which bit names which bytes).
 */
static const struct {
	uint8_t from, to;
} gBulkFields[22] = {
	{ 0x00, 0x20 }, { 0x20, 0x30 }, { 0x30, 0x38 }, { 0x38, 0x39 }, { 0x39, 0x3a }, { 0x3a, 0x3b }, { 0x3b, 0x3c },
	{ 0x3c, 0x3d }, { 0x3d, 0x3e }, { 0x3e, 0x3f }, { 0x3f, 0x40 }, { 0x40, 0x58 }, { 0x58, 0x5c }, { 0x5c, 0x64 },
	{ 0x64, 0x65 }, { 0x68, 0x70 }, { 0x70, 0x74 }, { 0x65, 0x66 }, { 0x66, 0x67 }, { 0x74, 0x80 }, { 0x80, 0x82 },
	{ 0x82, 0x84 },
};

/*
 * The request (IOSurfaceClientSetBulkAttachments, 0xa0 bytes): the structure (0x84 bytes), its size at 0x88, a mask of
 * the fields that changed at 0x90, the surface number at 0x98. (iOS 16.5's was 0x88 bytes with the size, mask and
 * surface at 0x70, 0x78 and 0x80: read so, every iOS 27 request named a surface by a colour's bytes and was dropped.)
 */
IOReturn
IOSurfaceRootUserClient::methodSetBulkAttachments(const uint8_t * in, size_t inSize)
{
	uint64_t size, mask;
	uint32_t sid;
	struct minisurf_client_ref * ref;
	IOReturn ret = kIOReturnNotFound;

	if (inSize < 0x9c) {
		return kIOReturnBadArgument;
	}
	memcpy(&size, in + 0x88, sizeof(size));
	memcpy(&mask, in + 0x90, sizeof(mask));
	memcpy(&sid, in + 0x98, sizeof(sid));
	if (size > sizeof(((struct minisurf_shared *) NULL)->attachments)) {
		return kIOReturnBadArgument;
	}
	IOLockLock(gSurfaceLock);
	ref = findRef(sid, false);
	if (ref != NULL) {
		uint8_t * attachments = ref->surface->shared()->attachments;

		for (unsigned i = 0; i < sizeof(gBulkFields) / sizeof(gBulkFields[0]); i++) {
			if ((mask & (1ULL << i)) && gBulkFields[i].to <= size) {
				memcpy(attachments + gBulkFields[i].from, in + gBulkFields[i].from, gBulkFields[i].to - gBulkFields[i].from);
			}
		}
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gSurfaceLock);
	return ret;
}

/*
 * A call made asynchronously hands over a send right to its wake port, which is the driver's once the call succeeds (MIG
 * takes it back only on an error). Adding a listener keeps it (methodEventAddListener); no other call does, so it is
 * given back here, or every such call would leave a port behind for good (as MiniIOMobileFramebuffer.cpp).
 */
IOReturn
IOSurfaceRootUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	IOReturn ret;

	(void) dispatch;
	(void) target;
	(void) reference;
	/*
	 * (closed: its program is gone, or let go of it, and whoever else has the connection -- it was handed on -- is not
	 * served in its place. Read without the lock, which the task being held makes enough: a call that passed this as the
	 * client closed finds the task still there, and what it leaves behind goes with free())
	 */
	if (fClosed) {
		return kIOReturnNotOpen;
	}
	ret = method(selector, args);
	if (ret == kIOReturnSuccess && args->asyncWakePort != MACH_PORT_NULL && selector != kSurfaceMethodEventAddListener) {
		releaseAsyncReference64(args->asyncReference);
	}
	return ret;
}

/* The fields of mask P2 of surface P1's attachments back to nothing (IOSurfaceRemoveBulkAttachments). */
IOReturn
IOSurfaceRootUserClient::trapRemoveBulkAttachments(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	const uint64_t mask = (uint64_t) p2;
	struct minisurf_client_ref * ref;

	IOLockLock(gSurfaceLock);
	ref = findRef((uint32_t) (uintptr_t) p1, false);
	if (ref != NULL) {
		uint8_t * attachments = ref->surface->shared()->attachments;

		for (unsigned i = 0; i < sizeof(gBulkFields) / sizeof(gBulkFields[0]); i++) {
			if (mask & (1ULL << i)) {
				bzero(attachments + gBulkFields[i].from, gBulkFields[i].to - gBulkFields[i].from);
			}
		}
	}
	IOLockUnlock(gSurfaceLock);
	return ref != NULL ? kIOReturnSuccess : kIOReturnNotFound;
}

/*
 * IOSurface transactions (iOS 26 and later): a list kept with a surface of the GPU work that reads or writes it, each an
 * IOSurfaceSharedEvent and the value it reaches when that work is done, which a reader asks for (IOSurfaceQueryTransaction
 * List, selector 58) to wait on before it reads -- implicit synchronisation for GPUs that run work out of order across
 * queues. Here the one GPU runs everything from one ring in the order it was sent, and a lock of a surface waits for the
 * GPU's last work on it (lockCommon): there is nothing a reader has to wait for that the order does not already give,
 * so the list is always empty, an append is taken and kept nowhere, a prune has nothing to do. Unanswered, the window
 * server's every frame logged "IOSurfaceQueryTransactionList got non-success return from kernel" as a fault, twice,
 * each with a state dump: about 110 a second while the wallpaper gallery's icons moved.
 */
IOReturn
IOSurfaceRootUserClient::trapTransactions(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	struct minisurf_client_ref * ref;

	IOLockLock(gSurfaceLock);
	ref = findRef((uint32_t) (uintptr_t) p1, false);
	IOLockUnlock(gSurfaceLock);
	return ref != NULL ? kIOReturnSuccess : kIOReturnNotFound;
}

IOReturn
IOSurfaceRootUserClient::trapUnsupported(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	return kIOReturnUnsupported;
}

IOReturn
IOSurfaceRootUserClient::method(uint32_t selector, IOExternalMethodArguments * args)
{
	const uint8_t * in = (const uint8_t *) args->structureInput;
	size_t inSize = args->structureInputSize;
	IOMemoryMap * inMap = NULL;
	struct minisurf_client_ref * ref;
	IOReturn ret;
	static uint32_t calls_said;

	if (calls_said < 40) {
		char procname[32] = "?";

		calls_said++;
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniIOSurface: %s[%d] selector %u (scalars %u in, %u out; structure %u in, %u out)\n", procname,
		    proc_selfpid(), selector, args->scalarInputCount, args->scalarOutputCount, args->structureInputSize,
		    args->structureOutputSize);
	}

	switch (selector) {
	case kSurfaceMethodInit:
		return methodInit(args);
	case kSurfaceMethodCreate:
		return methodCreate(args);
	case kSurfaceMethodLookup:
		return methodLookup(args);
	case kSurfaceMethodLookupFromPort:
		return methodLookupFromPort(args);
	case kSurfaceMethodCreatePort:
		return methodCreatePort(args);
	case kSurfaceMethodEventCreate:
		return methodEventCreate(args);
	case kSurfaceMethodEventMap:
		return methodEventMap(args);
	case kSurfaceMethodEventNotify:
		return methodEventNotify(args);
	case kSurfaceMethodEventAddListener:
		return methodEventAddListener(args);
	case kSurfaceMethodEventRemoveListener:
		return methodEventRemoveListener(args);

	case kSurfaceMethodSetValue:
	case kSurfaceMethodCopyValue:
	case kSurfaceMethodRemoveValue:
	case kSurfaceMethodSetBulkAttachments:
	case kSurfaceMethodSetCoreVideoBridgedKeys:
		if (args->structureInputDescriptor != NULL) {
			inMap = args->structureInputDescriptor->map(kIOMapReadOnly);
			if (inMap == NULL) {
				return kIOReturnNoMemory;
			}
			in = (const uint8_t *) inMap->getVirtualAddress();
			inSize = inMap->getLength();
		}
		if (in == NULL) {
			ret = kIOReturnBadArgument;
		} else if (selector == kSurfaceMethodSetValue) {
			ret = methodSetValue(args, in, inSize);
		} else if (selector == kSurfaceMethodCopyValue) {
			ret = methodCopyValue(args, in, inSize);
		} else if (selector == kSurfaceMethodRemoveValue) {
			ret = methodRemoveValue(args, in, inSize);
		} else if (selector == kSurfaceMethodSetCoreVideoBridgedKeys) {
			ret = methodSetBridgedKeys(in, inSize);
		} else {
			ret = methodSetBulkAttachments(in, inSize);
		}
		OSSafeReleaseNULL(inMap);
		return ret;

	case kSurfaceMethodSetPurgeable:                /* in: surface, new state; out: old state */
		if (args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		ret = kIOReturnNotFound;
		IOLockLock(gSurfaceLock);
		ref = findRef((uint32_t) args->scalarInput[0], false);
		if (ref != NULL) {
			if (args->scalarOutputCount >= 1) {
				args->scalarOutput[0] = ref->surface->purgeable;
				args->scalarOutputCount = 1;
			}
			if (args->scalarInput[1] != 3) {        /* 3 = keep current */
				ref->surface->purgeable = (uint32_t) args->scalarInput[1];
			}
			ret = kIOReturnSuccess;
		}
		IOLockUnlock(gSurfaceLock);
		return ret;

	case kSurfaceMethodBindAccel:                   /* in: surface, accelerator, sub-id */
		if (args->scalarInputCount < 3) {
			return kIOReturnBadArgument;
		}
		IOLockLock(gSurfaceLock);
		ref = findRef((uint32_t) args->scalarInput[0], false);
		if (ref != NULL) {
			ref->surface->shared()->accelID = (uint16_t) args->scalarInput[1];
			ref->surface->shared()->accelSubID = (uint16_t) args->scalarInput[2];
		}
		IOLockUnlock(gSurfaceLock);
		return ref ? kIOReturnSuccess : kIOReturnNotFound;

	case kSurfaceMethodSetYCbCrMatrix:              /* in: surface, matrix */
		if (args->scalarInputCount < 2) {
			break;
		}
		IOLockLock(gSurfaceLock);
		ref = findRef((uint32_t) args->scalarInput[0], false);
		if (ref != NULL) {
			ref->surface->shared()->attachments[MINISURF_ATTACHMENT_YCBCR_MATRIX] = (uint8_t) args->scalarInput[1];
		}
		IOLockUnlock(gSurfaceLock);
		return ref ? kIOReturnSuccess : kIOReturnNotFound;

	case kSurfaceMethodQueryTransactionList:        /* (see trapTransactions) none written, none kept, none selected */
		if (args->scalarInputCount < 1) {
			return kIOReturnBadArgument;
		}
		IOLockLock(gSurfaceLock);
		ref = findRef((uint32_t) args->scalarInput[0], false);
		IOLockUnlock(gSurfaceLock);
		if (ref == NULL) {
			return kIOReturnNotFound;
		}
		if (args->scalarOutputCount != 0) {
			bzero(args->scalarOutput, args->scalarOutputCount * sizeof(args->scalarOutput[0]));
		}
		return kIOReturnSuccess;

	case kSurfaceMethodSetOwnership:
	case kSurfaceMethodSetOwnershipIdentity:
	case kSurfaceMethodSetTimestamp:
	case kSurfaceMethodSetIndexedTimestamp:
	case kSurfaceMethodDetachModeCode:
	case kSurfaceMethodLog:
		/* accounting and diagnostics: nothing depends on them here */
		if (args->scalarOutputCount != 0) {
			bzero(args->scalarOutput, args->scalarOutputCount * sizeof(args->scalarOutput[0]));
		}
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 128 && !(gSurfaceLogged[selector / 64] & (1ULL << (selector % 64)))) {
		gSurfaceLogged[selector / 64] |= 1ULL << (selector % 64);
		IOLog("MiniIOSurface: selector %u not implemented (scalars %u in, %u out; structure %u in, %u out)\n", selector,
		    args->scalarInputCount, args->scalarOutputCount, args->structureInputSize, args->structureOutputSize);
	}
	return kIOReturnUnsupported;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */
/* IOSurfaceSharedEvent (MiniSharedEvent above) */

MiniSharedEvent *
IOSurfaceRootUserClient::copyEvent(mach_port_name_t name)
{
	OSObject * obj = NULL;
	MiniSharedEvent * event;

	if (copyObjectForPortNameInTask(fTask, name, &obj) != kIOReturnSuccess) {
		return NULL;
	}
	event = OSDynamicCast(IOSurfaceSendRight, obj);
	if (event == NULL || event->ev == NULL) {
		OSSafeReleaseNULL(obj);
		return NULL;
	}
	return event;
}

/* The event's page, read-only, in this client's task (kept until the client goes): its value's address there. */
IOReturn
IOSurfaceRootUserClient::mapEvent(MiniSharedEvent * event, uint64_t * address)
{
	IOMemoryMap * map;

	map = event->ev->page->createMappingInTask(fTask, 0, kIOMapAnywhere | kIOMapReadOnly);
	if (map == NULL) {
		return kIOReturnNoMemory;
	}
	IOLockLock(gEventLock);
	if (fEventMaps == NULL) {
		fEventMaps = OSArray::withCapacity(4);
	}
	if (fEventMaps != NULL) {
		fEventMaps->setObject(map);
	}
	IOLockUnlock(gEventLock);
	*address = map->getAddress();
	map->release();
	return fEventMaps != NULL ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn
IOSurfaceRootUserClient::methodEventCreate(IOExternalMethodArguments * args)
{
	MiniSharedEvent * event;
	mach_port_name_t name = 0;
	uint64_t address = 0;
	IOReturn ret;

	if (args->scalarOutputCount < 2) {
		return kIOReturnBadArgument;
	}
	event = OSTypeAlloc(IOSurfaceSendRight);
	if (event == NULL || !event->init()) {
		OSSafeReleaseNULL(event);
		return kIOReturnNoMemory;
	}
	event->ev = (struct mini_event_data *) IOMallocZeroData(sizeof(struct mini_event_data));
	if (event->ev != NULL) {
		event->ev->page = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryKernelUserShared, PAGE_SIZE, PAGE_SIZE);
	}
	if (event->ev == NULL || event->ev->page == NULL) {
		event->release();
		return kIOReturnNoMemory;
	}
	event->ev->value = (volatile uint64_t *) event->ev->page->getBytesNoCopy();
	bzero((void *) event->ev->value, PAGE_SIZE);
	event->ev->id = OSIncrementAtomic64((SInt64 *) &gEventIds) + 1;
	ret = mapEvent(event, &address);
	if (ret == kIOReturnSuccess) {
		copyPortNameForObjectInTask(fTask, event, &name);
	}
	event->release();
	if (ret != kIOReturnSuccess || name == 0) {
		return ret != kIOReturnSuccess ? ret : kIOReturnNoMemory;
	}
	args->scalarOutput[0] = name;
	args->scalarOutput[1] = address;
	args->scalarOutputCount = 2;
	return kIOReturnSuccess;
}

IOReturn
IOSurfaceRootUserClient::methodEventMap(IOExternalMethodArguments * args)
{
	MiniSharedEvent * event;
	uint64_t address = 0;
	IOReturn ret;

	if (args->scalarInputCount < 1 || args->scalarOutputCount < 4) {
		return kIOReturnBadArgument;
	}
	event = copyEvent((mach_port_name_t) args->scalarInput[0]);
	if (event == NULL) {
		return kIOReturnBadArgument;
	}
	ret = mapEvent(event, &address);
	if (ret == kIOReturnSuccess) {
		args->scalarOutput[0] = 0;
		args->scalarOutput[1] = address;
		args->scalarOutput[2] = event->ev->id;
		args->scalarOutput[3] = 0;
		args->scalarOutputCount = 4;
	}
	event->release();
	return ret;
}

/* Tell, outside the lock, the listeners whose values `event` has reached (every event's where `event` is NULL and `client` given: none) */
void
IOSurfaceRootUserClient::eventTell(MiniSharedEvent * event, uint64_t value)
{
	struct {
		OSAsyncReference64 ref;
		io_user_reference_t args[3];
		MiniSharedEvent * event;
		mach_port_t port;
	} told[16];
	unsigned count;

	do {
		count = 0;
		IOLockLock(gEventLock);
		for (unsigned i = 0; i < MINI_EVENT_WAITS && count < 16; i++) {
			struct mini_event_wait * w = &gEventWaits[i];

			if (w->event == event && w->target <= value) {
				memcpy(told[count].ref, w->ref, sizeof(w->ref));
				memcpy(told[count].args, w->args, sizeof(w->args));
				told[count].event = w->event;
				told[count].port = w->port;
				count++;
				bzero(w, sizeof(*w));
			}
		}
		IOLockUnlock(gEventLock);
		for (unsigned i = 0; i < count; i++) {
			IOUserClient::sendAsyncResult64(told[i].ref, kIOReturnSuccess, told[i].args, 3);
			IOUserClient::releaseNotificationPort(told[i].port);
			told[i].event->release();
		}
	} while (count == 16);
}

IOReturn
IOSurfaceRootUserClient::methodEventNotify(IOExternalMethodArguments * args)
{
	MiniSharedEvent * event;
	uint64_t listener, target;
	IOReturn ret = kIOReturnNoResources;
	mach_port_t port = MACH_PORT_NULL;
	unsigned l;

	if (args->scalarInputCount < 5) {
		return kIOReturnBadArgument;
	}
	event = copyEvent((mach_port_name_t) args->scalarInput[0]);
	if (event == NULL) {
		return kIOReturnBadArgument;
	}
	listener = args->scalarInput[1];
	target = args->scalarInput[4];
	IOLockLock(gEventLock);
	for (l = 0; l < 16 && fListeners[l].key != listener; l++) {
	}
	if (l == 16 || listener == 0) {
		ret = kIOReturnNotFound;
	} else {
		/* (a right of the wait's own: see mini_event_wait. NULL for a port of the kernel's, the dead name for one that is
		 * gone: nobody to tell either way) */
		port = ipc_port_copy_send_mqueue(fListeners[l].port);
		if (!IPC_PORT_VALID(port)) {
			port = MACH_PORT_NULL;
			ret = kIOReturnBadArgument;
		}
	}
	if (port != MACH_PORT_NULL) {
		for (unsigned i = 0; i < MINI_EVENT_WAITS; i++) {
			struct mini_event_wait * w = &gEventWaits[i];

			if (w->event == NULL) {
				w->event = event;
				event->retain();
				w->client = this;
				w->target = target;
				w->port = port;
				port = MACH_PORT_NULL;          /* (the wait's now) */
				memcpy(w->ref, fListeners[l].ref, sizeof(w->ref));
				w->args[0] = args->scalarInput[3];      /* the block */
				w->args[1] = args->scalarInput[2];      /* the event object */
				w->args[2] = target;
				ret = kIOReturnSuccess;
				break;
			}
		}
	}
	IOLockUnlock(gEventLock);
	if (port != MACH_PORT_NULL) {
		releaseNotificationPort(port);          /* (no place left for the wait) */
	}
	if (ret == kIOReturnSuccess) {
		eventTell(event, *event->ev->value);        /* reached already */
	} else {
		static unsigned said;

		if (said++ < 8) {
			IOLog("MiniIOSurface: an event's notification refused: %#x\n", ret);
		}
	}
	event->release();
	return ret;
}

/*
 * The wake port's send right that came with the call is the listener's from here on (on a refusal MIG takes it back);
 * a listener of the same key that was there before is replaced, and its right given back.
 */
IOReturn
IOSurfaceRootUserClient::methodEventAddListener(IOExternalMethodArguments * args)
{
	uint64_t key;
	IOReturn ret = kIOReturnNoResources;
	mach_port_t replaced = MACH_PORT_NULL;
	unsigned l, place = 16;

	if (args->asyncWakePort == MACH_PORT_NULL || args->asyncReference == NULL || args->asyncReferenceCount == 0) {
		return kIOReturnBadArgument;
	}
	key = args->asyncReference[kIOAsyncCalloutRefconIndex];
	if (key == 0) {
		return kIOReturnBadArgument;            /* (0 marks a free place, and no notification names it: methodEventNotify) */
	}
	IOLockLock(gEventLock);
	/* (its own place again if it has one, so that a key is never in two places; else the first free one) */
	for (l = 0; l < 16 && fListeners[l].key != key; l++) {
		if (fListeners[l].key == 0 && place == 16) {
			place = l;
		}
	}
	if (l < 16) {
		place = l;
		replaced = fListeners[l].port;
	}
	if (place < 16) {
		fListeners[place].key = key;
		bzero(fListeners[place].ref, sizeof(fListeners[place].ref));
		memcpy(fListeners[place].ref, args->asyncReference,
		    MIN(sizeof(fListeners[place].ref), args->asyncReferenceCount * sizeof(io_user_reference_t)));
		fListeners[place].port = args->asyncWakePort;
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gEventLock);
	if (replaced != MACH_PORT_NULL) {
		releaseNotificationPort(replaced);      /* (a notification still waiting for it has a right of its own) */
	}
	return ret;
}

IOReturn
IOSurfaceRootUserClient::methodEventRemoveListener(IOExternalMethodArguments * args)
{
	mach_port_t ports[16];
	unsigned count = 0;

	if (args->scalarInputCount < 1) {
		return kIOReturnBadArgument;
	}
	if (args->scalarInput[0] == 0) {
		return kIOReturnSuccess;                /* (0 is no listener's: methodEventAddListener) */
	}
	IOLockLock(gEventLock);
	for (unsigned l = 0; l < 16; l++) {
		if (fListeners[l].key == args->scalarInput[0]) {
			ports[count++] = fListeners[l].port;
			bzero(&fListeners[l], sizeof(fListeners[l]));
		}
	}
	IOLockUnlock(gEventLock);
	for (unsigned i = 0; i < count; i++) {
		releaseNotificationPort(ports[i]);      /* (the waits still for it have rights of their own) */
	}
	return kIOReturnSuccess;
}

/* The client goes: its notifications still waiting are dropped, and its listeners' wake ports given back. */
void
IOSurfaceRootUserClient::forgetEventWaits(void)
{
	MiniSharedEvent * drop[16];
	mach_port_t dropPorts[16], listenerPorts[16];
	unsigned count, listeners;

	if (gEventLock == NULL) {
		return;
	}
	do {
		count = 0;
		listeners = 0;
		IOLockLock(gEventLock);
		for (unsigned i = 0; i < MINI_EVENT_WAITS && count < 16; i++) {
			if (gEventWaits[i].event != NULL && gEventWaits[i].client == this) {
				drop[count] = gEventWaits[i].event;
				dropPorts[count++] = gEventWaits[i].port;
				bzero(&gEventWaits[i], sizeof(gEventWaits[i]));
			}
		}
		for (unsigned l = 0; l < 16; l++) {
			if (fListeners[l].key != 0) {
				listenerPorts[listeners++] = fListeners[l].port;
			}
		}
		bzero(fListeners, sizeof(fListeners));
		IOLockUnlock(gEventLock);
		for (unsigned i = 0; i < count; i++) {
			releaseNotificationPort(dropPorts[i]);
			drop[i]->release();
		}
		for (unsigned i = 0; i < listeners; i++) {
			releaseNotificationPort(listenerPorts[i]);
		}
	} while (count == 16);
}

IOReturn
IOSurfaceRootUserClient::trapEventSignal(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	MiniSharedEvent * event = copyEvent((mach_port_name_t) (uintptr_t) p1);
	uint64_t value = (uint64_t) p2;

	if (event == NULL) {
		return kIOReturnBadArgument;
	}
	IOLockLock(gEventLock);
	*event->ev->value = value;
	IOLockWakeup(gEventLock, (event_t) event, false);
	IOLockUnlock(gEventLock);
	eventTell(event, value);
	event->release();
	return kIOReturnSuccess;
}

IOReturn
IOSurfaceRootUserClient::trapEventWait(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	MiniSharedEvent * event = copyEvent((mach_port_name_t) (uintptr_t) p1);
	uint64_t target = (uint64_t) p2, ms = (uint64_t) p3, deadline;
	IOReturn ret = kIOReturnSuccess;

	if (event == NULL) {
		return kIOReturnBadArgument;
	}
	clock_interval_to_deadline((uint32_t) MIN(ms, 0xffffffffull), kMillisecondScale, &deadline);
	IOLockLock(gEventLock);
	while (*event->ev->value < target) {
		int r = IOLockSleepDeadline(gEventLock, (event_t) event, deadline, THREAD_ABORTSAFE);

		if (r != THREAD_AWAKENED && *event->ev->value < target) {
			ret = r == THREAD_TIMED_OUT ? kIOReturnTimeout : kIOReturnAborted;
			break;
		}
	}
	IOLockUnlock(gEventLock);
	event->release();
	return ret;
}

/* The bridged values off surface P1; its values seed, changed or not, to P2. */
IOReturn
IOSurfaceRootUserClient::trapRemoveBridgedValues(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	const uint32_t sid = (uint32_t) (uintptr_t) p1;
	const user_addr_t seedOut = (user_addr_t) (uintptr_t) p2;
	struct minisurf_client_ref * ref;
	uint32_t seed = 0;

	IOLockLock(gSurfaceLock);
	ref = findRef(sid, false);
	if (ref != NULL && ref->surface->values != NULL) {
		MiniIOSurface * s = ref->surface;
		bool removed = false;

		for (unsigned i = 0; gBridgedKeys != NULL && i < gBridgedKeys->getCount(); i++) {
			OSString * key = OSDynamicCast(OSString, gBridgedKeys->getObject(i));

			if (key != NULL && s->values->getObject(key) != NULL) {
				s->values->removeObject(key);
				removed = true;
			}
		}
		if (removed) {
			s->updateValuesState();
		}
		seed = s->shared()->valuesSeed;
	}
	IOLockUnlock(gSurfaceLock);
	if (ref == NULL) {
		return kIOReturnNotFound;
	}
	if (seedOut != 0) {
		copyout(&seed, seedOut, sizeof(seed));
	}
	return kIOReturnSuccess;
}

IOExternalTrap *
IOSurfaceRootUserClient::getTargetAndTrapForIndex(IOService ** targetP, UInt32 index)
{
	if (index >= kSurfaceTrapCount || fClosed) {    /* (closed: as externalMethod) */
		return NULL;
	}
	*targetP = this;
	return &fTraps[index];
}

IOReturn
IOSurfaceRootUserClient::useCountCommon(uint32_t sid, uint32_t category, int delta)
{
	struct minisurf_client_ref * ref;
	IOReturn ret = kIOReturnNotFound;

	if (category > 1) {
		return kIOReturnBadArgument;
	}
	IOLockLock(gSurfaceLock);
	ref = findRef(sid, false);
	if (ref != NULL) {
		MiniIOSurface * s = ref->surface;

		if (delta > 0 || ref->use[category] != 0) {
			ref->use[category] += delta;
			s->useCount[category] += delta;
			s->shared()->useCount = (uint64_t) s->useCount[1] << 32 | s->useCount[0];
		}
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gSurfaceLock);
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapIncrementUseCount(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	return useCountCommon((uint32_t) (uintptr_t) p1, (uint32_t) (uintptr_t) p2, 1);
}

IOReturn
IOSurfaceRootUserClient::trapDecrementUseCount(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	return useCountCommon((uint32_t) (uintptr_t) p1, (uint32_t) (uintptr_t) p2, -1);
}

/*
 * Lock and unlock do not exclude anybody: the memory is shared and always mapped.
 * What matters is the seed, which tells readers that the pixels may have changed.
 */
IOReturn
IOSurfaceRootUserClient::lockCommon(uint32_t sid, uint32_t options, user_addr_t seedOut, bool locking)
{
	struct minisurf_client_ref * ref;
	uint32_t seed = 0;

	IOLockLock(gSurfaceLock);
	ref = findRef(sid, false);
	if (ref != NULL) {
		struct minisurf_shared * sh = ref->surface->shared();

		if (!(options & kSurfaceLockReadOnly)) {
			MiniIOSurface * s = ref->surface;
			if (s->snapshotLock != NULL) {
				IOLockLock(s->snapshotLock);
				if (locking) {
					s->writers++;
					ref->writers++;
				} else if (ref->writers != 0) {
					s->writers--;
					ref->writers--;
				}
			}
			sh->seed++;
			if (s->snapshotLock != NULL) {
				IOLockUnlock(s->snapshotLock);
			}
		}
		seed = sh->seed;
	}
	IOLockUnlock(gSurfaceLock);
	if (ref == NULL) {
		return kIOReturnNotFound;
	}
	if (seedOut != 0) {
		copyout(&seed, seedOut, sizeof(seed));
	}
	return kIOReturnSuccess;
}

/*
 * A lock waits for the GPU (IOSurfaceLock without kIOSurfaceLockAvoidSync, as Apple's IOSurface does): what a submission
 * that names the surface's pixels draws is in them once the lock is taken, and out of this processor's cache, so that
 * the rows read are the GPU's and not lines the cache held from before. Without it SpringBoard took a scene's snapshot
 * from the surface while backboardd's GPU work for it was still running -- the passes done by then in the JPEG, the
 * later ones not: Settings' card in the switcher without its title and account cell (29.11), and more often the
 * busier the GPU. The surface's own `drawn` is the submission (BoardGPU.cpp, as the display's driver waits for it).
 */
static void
surfaceSyncWithGPU(MiniIOSurface * s)
{
	const uint32_t fence = s->drawn;

	if (fence == 0 || fence == s->cpuSynced) {
		return;
	}
	OSIncrementAtomic64((volatile SInt64 *) &gSurfaceLockSyncs);
	if (!MiniIOSurfaceDrawn(s, 0)) {
		const uint64_t began = mach_absolute_time();
		uint64_t ns;

		OSIncrementAtomic64((volatile SInt64 *) &gSurfaceLockWaits);
		const bool done = MiniIOSurfaceDrawn(s, SURFACE_LOCK_GPU_MS);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		OSAddAtomic64((SInt64) (ns / 1000), (volatile SInt64 *) &gSurfaceLockWaited);
		if (!done) {
			return;         /* (a GPU that does not answer: the rows as they are, as before) */
		}
	}
	if (s->kpixels != NULL) {
		surfaceMemoryWriteBack(s->kpixels, (vm_size_t) s->info.allocSize);
	}
	s->cpuSynced = fence;
}

IOReturn
IOSurfaceRootUserClient::trapLock(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	const uint32_t sid = (uint32_t) (uintptr_t) p1, options = (uint32_t) (uintptr_t) p2;

	if (!(options & kSurfaceLockAvoidSync)) {
		struct minisurf_client_ref * ref;
		MiniIOSurface * s = NULL;

		IOLockLock(gSurfaceLock);
		ref = findRef(sid, false);
		if (ref != NULL && ref->surface != NULL) {
			s = ref->surface;
			s->retain();
		}
		IOLockUnlock(gSurfaceLock);
		if (s != NULL) {
			surfaceSyncWithGPU(s);
			s->release();
		}
	}
	return lockCommon(sid, options, (user_addr_t) (uintptr_t) p3, true);
}

IOReturn
IOSurfaceRootUserClient::trapUnlock(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	return lockCommon((uint32_t) (uintptr_t) p1, (uint32_t) (uintptr_t) p2, (user_addr_t) (uintptr_t) p3, false);
}

/*
 * A client drops a surface in two steps: "detach" while it still holds its own lock, and
 * "release" after it. A lookup of the same surface in between must make a fresh view.
 */
IOReturn
IOSurfaceRootUserClient::trapDetach(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	struct minisurf_client_ref * ref;

	IOLockLock(gSurfaceLock);
	ref = findRef((uint32_t) (uintptr_t) p1, false);
	if (ref != NULL) {
		ref->detached = true;
	}
	IOLockUnlock(gSurfaceLock);
	return kIOReturnSuccess;
}

IOReturn
IOSurfaceRootUserClient::trapRelease(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	struct minisurf_client_ref * ref;
	uint32_t sid = (uint32_t) (uintptr_t) p1;

	IOLockLock(gSurfaceLock);
	ref = findRef(sid, true);
	if (ref == NULL) {
		ref = findRef(sid, false);
	}
	if (ref != NULL) {
		dropRef(ref);
	}
	IOLockUnlock(gSurfaceLock);
	return ref ? kIOReturnSuccess : kIOReturnNotFound;
}

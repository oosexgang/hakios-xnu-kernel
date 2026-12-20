/*
 * What the files of MiniIOSurface share (MiniIOSurface.cpp: the surfaces; MiniIOSurfaceUserClient.cpp: what processes call):
 * the user client's selectors and traps, the limits on a surface, the table of surfaces and its lock, the shared events and
 * the send rights surfaces and events travel as.
 */
#ifndef _IOKIT_MINIIOSURFACEPRIVATE_H
#define _IOKIT_MINIIOSURFACEPRIVATE_H

#include "MiniIOSurface.h"

/* IOConnectCallMethod selectors of IOSurfaceRootUserClient (Darwin 16.5) */
enum {
	kSurfaceMethodCreate            = 0,
	kSurfaceMethodLookup            = 4,
	kSurfaceMethodSetYCbCrMatrix    = 5,
	kSurfaceMethodWrapClientImage   = 6,
	kSurfaceMethodWrapClientMemory  = 7,
	kSurfaceMethodSetValue          = 9,
	kSurfaceMethodCopyValue         = 10,
	kSurfaceMethodRemoveValue       = 11,
	kSurfaceMethodBindAccel         = 12,
	kSurfaceMethodInit              = 13,
	kSurfaceMethodLog               = 19,
	kSurfaceMethodSetPurgeable      = 20,
	kSurfaceMethodSetOwnership      = 21,
	kSurfaceMethodSetTiled          = 22,
	kSurfaceMethodSetTimestamp      = 24,
	kSurfaceMethodSetBulkAttachments = 27,
	kSurfaceMethodCommPageAddress   = 32,
	kSurfaceMethodSetIndexedTimestamp = 33,
	kSurfaceMethodLookupFromPort    = 34,
	kSurfaceMethodCreatePort        = 35,
	kSurfaceMethodEventCreate       = 36,   /* IOSurfaceSharedEvent: in options; out its port, its value's address here */
	kSurfaceMethodEventMap          = 38,   /* in an event's port; out -, its value's address here, its id, 0 */
	kSurfaceMethodEventNotify       = 39,   /* in the event's port, the listener, the event object, the block, the value */
	kSurfaceMethodEventAddListener  = 40,   /* async: the listener's notification port and its reference (callback, listener) */
	kSurfaceMethodEventRemoveListener = 41, /* in the listener */
	kSurfaceMethodDetachModeCode    = 43,
	kSurfaceMethodSetOwnershipIdentity = 44,
	kSurfaceMethodSetCoreVideoBridgedKeys = 54,     /* in: 12 bytes, then the keys as a binary-serialized array */
	kSurfaceMethodQueryTransactionList = 58,        /* in: surface, the list's address, its room, 2 more; out: 3 counts */
};

#define VALUE_HEADER    12      /* the header of a request about values, and of a copy's reply (see returnSeed) */

/* IOConnectTrap indices */
enum {
	kSurfaceTrapIncrementUseCount   = 0,
	kSurfaceTrapDecrementUseCount   = 1,
	kSurfaceTrapLock                = 2,
	kSurfaceTrapUnlock              = 3,
	kSurfaceTrapDetach              = 4,    /* the client is about to release: forget it has the surface */
	kSurfaceTrapRelease             = 5,
	kSurfaceTrapEventWait           = 6,    /* the event's port, the value, a timeout in ms */
	kSurfaceTrapEventSignal         = 7,    /* the event's port, the value */
	kSurfaceTrapRemoveCoreVideoBridgedValues = 8,   /* the surface, where its new values seed goes */
	kSurfaceTrapRemoveBulkAttachments = 9,          /* the surface, a mask of the fields */
	kSurfaceTrapSignalEvent         = 10,
	kSurfaceTrapAppendTransaction   = 11,           /* the surface, an event's port, a value, whether it writes */
	kSurfaceTrapPruneTransactionList = 12,          /* the surface */
	kSurfaceTrapCount
};

#define kSurfaceLockReadOnly    1u
#define kSurfaceLockAvoidSync   2u      /* kIOSurfaceLockAvoidSync: "don't wait for the GPU" -- without it a lock waits */
#define SURFACE_LOCK_GPU_MS     500     /* how long a lock waits for the GPU to finish drawing into the surface (under gpuWait's second, past which a wait reports a hung core) */

#define MINISURF_TABLE_SIZE     16384
#define MINISURF_MAX_DIMENSION  16384
#define MINISURF_MAX_ALLOC      (512u << 20)
#define MINISURF_ROW_ALIGN      64
#define MINISURF_MAX_BYTES_PER_ROW (MINISURF_MAX_DIMENSION * 16)   /* what methodInit says a row may be */
#define SURFACE_KEEP_FROM       (4u << 20)      /* bytes: smaller ones are not worth it */

/* The table of surfaces, by number ([0] unused), and the lock over it, the bridged keys and the clients' references. */
extern IOLock *         gSurfaceLock;
extern MiniIOSurface *  gSurfaceTable[MINISURF_TABLE_SIZE];
extern OSArray *        gBridgedKeys;           /* the keys CoreVideo bridges (selector 54) */
extern uint64_t         gSurfaceLogged[2];      /* selectors already complained about */
extern uint32_t         gSurfaceTrace;          /* boot-arg surftrace=N */
extern uint32_t         gSurfaceTraced;
extern char             gSurfaceTraceOf[32];    /* boot-arg surftrace_of=NAME */
extern uint32_t         gSurfacesNotKept[2];
/* what making surfaces and taking them away has cost since it was last asked (MiniIOSurfaceCost()) */
extern uint64_t         gSurfaceMaking, gSurfaceFreeing;
extern uint32_t         gSurfacesMade, gSurfacesFreed;
/* locks that had to make the GPU's drawing visible, those that waited for it, and how long (MiniIOSurfaceLockReport()) */
extern uint64_t         gSurfaceLockSyncs, gSurfaceLockWaits, gSurfaceLockWaited;    /* memory not kept: somebody else had it too; it put out a piece kept longer */

void traceLine(const char * format, ...) __printflike(1, 2);    /* about a traced surface, to the loader's log too */
void surfaceMemoryWriteBack(const void * from, vm_size_t bytes);
uint32_t dictNumber(OSDictionary * dict, const char * key, uint32_t missing);
MiniIOSurface * surfaceCreate(OSDictionary * props, IOReturn * error);
void surfaceHold(MiniIOSurface * s);
void surfaceUnhold(MiniIOSurface * s);

/* What a Mach send right for a surface points at. Holds the surface while any right exists. */
/*
 * IOSurfaceSharedEvent, the events processes signal each other's frames with (CoreAnimation, PosterKit): a value of 64 bits in a
 * page every holder maps read-only, set through a trap, waited for through another, and listeners told by an asynchronous message
 * once it reaches theirs. The event's port is the event object's own.
 */
/* The event: kept by an IOSurfaceSendRight (whose port is the event's) in memory of no type -- a class of its own was one kalloc type
 * too many for its size (g2k17 panicked at boot: KT_ZONES_FOR_SIZE_SIZE). */
struct mini_event_data {
	IOBufferMemoryDescriptor *      page;
	volatile uint64_t *             value;
	uint64_t                        id;
};
class IOSurfaceSendRight;
typedef IOSurfaceSendRight MiniSharedEvent;

#define MINI_EVENT_WAITS        512
struct mini_event_wait {
	MiniSharedEvent *       event;          /* held while waiting */
	void *                  client;         /* the user client that asked (forgotten as it closes) */
	uint64_t                target;
	OSAsyncReference64      ref;
	/*
	 * A send right of its own to the port `ref` names (the listener's wake port), given back once the notification is
	 * sent or dropped: the listener's own right goes with the listener, which may be replaced or removed, or its client
	 * closed, while this still waits -- or is being sent, outside the lock (eventTell).
	 */
	mach_port_t             port;
	io_user_reference_t     args[3];        /* the block, the event object, the value */
};
extern IOLock * gEventLock;
extern struct mini_event_wait gEventWaits[MINI_EVENT_WAITS];
extern uint64_t gEventIds;

class IOSurfaceSendRight : public OSObject
{
	OSDeclareDefaultStructors(IOSurfaceSendRight);

public:
	MiniIOSurface * surface;
	struct mini_event_data * ev;            /* an IOSurfaceSharedEvent's, not a surface's */

	virtual bool
	init(void) APPLE_KEXT_OVERRIDE
	{
		return OSObject::init();
	}
	virtual void free(void) APPLE_KEXT_OVERRIDE;
};

#endif /* _IOKIT_MINIIOSURFACEPRIVATE_H */

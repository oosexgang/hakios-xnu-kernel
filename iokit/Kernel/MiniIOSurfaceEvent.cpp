/*
 * IOSurfaceSharedEvent, as IOSurfaceRootUserClient serves it: events made and mapped read-only into each holder, their value
 * set by a trap and waited for by another, and the listeners told by an asynchronous message once it reaches theirs.
 * The event and its waits are described in MiniIOSurfacePrivate.h (struct mini_event_data, struct mini_event_wait).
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

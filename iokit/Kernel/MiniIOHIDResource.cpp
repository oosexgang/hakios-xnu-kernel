/*
 * IOHIDResource: where a program makes a HID device of its own (IOKit's IOHIDUserDevice) -- bluetoothd, for a Bluetooth
 * keyboard, mouse or game controller once its HID channels are open ("Creating IOHIDUserDevice for device ...").
 * IOHIDFamily, which has it on an iPhone, is not in this kernel; without the service bluetoothd's device is not made
 * ("IOHIDResource not found", "Failed to create HID device"), and it drops the connection it has just made.
 *
 * What IOKit's IOHIDUserDeviceCreateWithOptions does here (iOS 27.2, IOKit 0x18f615a2c), and this stand-in answers:
 *   IOServiceGetMatchingService(IOServiceMatching("IOHIDResource")), IOServiceOpen(type 0): a user client of the class
 *   IOHIDResourceDeviceUserClient (the name a sandbox lets a program open);
 *   method 0, create: one scalar (options), the device's properties as IOCFSerialize writes them (XML) -- its report
 *   descriptor, product, vendor and product IDs, transport;
 *   IOConnectGetService and IORegistryEntryGetRegistryEntryID: the device, a registry entry of its own here
 *   (IOHIDUserDevice, under the service, with those properties: ioreg shows it);
 *   IOConnectMapMemory(type 0): the queue of the device's requests (get and set report), an IODataQueue the program
 *   reads when told through its notification port -- here always empty: nothing is ever asked of the device;
 *   method 2, handle report: one scalar (its time), the input report's bytes;
 *   methods 3 and 5, answers to requests there never are; method 1, the device's end, as closing the connection is.
 * What the device is and gives goes to /dev/darwin-hid (bsd/dev/board/input/hid.c), where backboardd takes it up.
 */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSUnserialize.h>
#include <sys/proc.h>
#include <sys/board/hid.h>
#include <sys/board/loader.h>

#include "MiniDrivers.h"

enum {
	kMethodCreate = 0,
	kMethodTerminate = 1,
	kMethodHandleReport = 2,
	kMethodPostReportResponse = 3,
	kMethodPostReportResponseLength = 5,
};

#define QUEUE_BYTES             4096u   /* the request queue: a page */
#define QUEUE_HEADER            12u     /* IODataQueueMemory: queueSize, head, tail */
#define QUEUE_APPENDIX          32u     /* IODataQueueAppendix: a version and a mach_msg_header_t */

class IOHIDResource : public IOService
{
	OSDeclareDefaultStructors(IOHIDResource);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOHIDResource, IOService);

/* the device a program made: a registry entry for IOConnectGetService, its properties for ioreg */
class IOHIDUserDevice : public IOService
{
	OSDeclareDefaultStructors(IOHIDUserDevice);
};

OSDefineMetaClassAndStructors(IOHIDUserDevice, IOService);

class IOHIDResourceDeviceUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOHIDResourceDeviceUserClient);

	uint32_t fID;                           /* the device's number in /dev/darwin-hid, 0 before it is made */
	uint32_t fReports;
	IOHIDUserDevice * fDevice;
	IOBufferMemoryDescriptor * fQueue;
	char fProcess[33];

	IOReturn create(IOExternalMethodArguments * args);
	IOReturn handleReport(IOExternalMethodArguments * args);
	void end(void);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOService * getService(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOHIDResourceDeviceUserClient, IOUserClient);

static uint32_t gHIDNextID = 1;

bool
IOHIDResource::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "IOHIDResourceDeviceUserClient");
	registerService();
	return true;
}

bool
IOHIDResourceDeviceUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	proc_selfname(fProcess, sizeof(fProcess));
	/*
	 * (one call at a time: made twice at once, a device and its number were made for each and one of them forgotten, and a
	 * device taken away under a report on its way. IOUserClient.cpp reads these once the client is open.)
	 */
	setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanTrue);
	return true;
}

void
IOHIDResourceDeviceUserClient::end(void)
{
	if (fID != 0) {
		darwin_hid_post(DARWIN_HID_REMOVE, fID, mach_absolute_time(), NULL, 0);
		darwin_tl("hid: %s's device %u gone (%u reports)\n", fProcess, fID, fReports);
		fID = 0;
	}
	if (fDevice != NULL) {
		fDevice->detach(this);
		OSSafeReleaseNULL(fDevice);
	}
}

void
IOHIDResourceDeviceUserClient::free(void)
{
	end();
	OSSafeReleaseNULL(fQueue);
	IOUserClient::free();
}

IOReturn
IOHIDResourceDeviceUserClient::clientClose(void)
{
	end();
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

IOService *
IOHIDResourceDeviceUserClient::getService(void)
{
	return fDevice != NULL ? (IOService *) fDevice : getProvider();
}

/* told when a request is queued for the device; none ever is */
IOReturn
IOHIDResourceDeviceUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	releaseNotificationPort(port);
	return kIOReturnSuccess;
}

IOReturn
IOHIDResourceDeviceUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	if (type != 0) {
		return kIOReturnUnsupported;
	}
	if (fQueue == NULL) {
		fQueue = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared,
		    QUEUE_BYTES, page_size);
		if (fQueue == NULL) {
			return kIOReturnNoMemory;
		}
		bzero(fQueue->getBytesNoCopy(), QUEUE_BYTES);
		*(uint32_t *) fQueue->getBytesNoCopy() = QUEUE_BYTES - QUEUE_HEADER - QUEUE_APPENDIX;   /* queueSize; head = tail */
	}
	fQueue->retain();
	*memory = fQueue;
	*options = 0;
	return kIOReturnSuccess;
}

/*
 * a structure input: in the message, or (over 4 KB) a memory descriptor, read into a buffer of ours. `room`: what the buffer
 * is freed with. (Its size was worked out again from the descriptor for that, and one of 4 GB and 100 bytes, whose length in
 * 32 bits is 100, was allocated as 101 bytes and freed as 4 GB.)
 */
static uint8_t *
structureInput(IOExternalMethodArguments * args, uint32_t * length, vm_size_t * room, bool terminate)
{
	const uint64_t size = args->structureInputDescriptor != NULL ? args->structureInputDescriptor->getLength() :
	    args->structureInputSize;
	const uint32_t n = (uint32_t) size;
	uint8_t * bytes;

	if (size == 0 || size > 64 * 1024 || (bytes = (uint8_t *) IOMallocData(n + 1)) == NULL) {
		return NULL;
	}
	*room = n + 1;
	if (args->structureInputDescriptor != NULL) {
		bool read = false;

		if (args->structureInputDescriptor->prepare() == kIOReturnSuccess) {
			read = args->structureInputDescriptor->readBytes(0, bytes, n) == n;
			args->structureInputDescriptor->complete();
		}
		if (!read) {
			IOFreeData(bytes, *room);
			return NULL;
		}
	} else {
		memcpy(bytes, args->structureInput, n);
	}
	bytes[n] = 0;
	*length = terminate && bytes[n - 1] != 0 ? n + 1 : n;   /* (the XML handed on as a C string) */
	return bytes;
}

IOReturn
IOHIDResourceDeviceUserClient::create(IOExternalMethodArguments * args)
{
	uint32_t length = 0;
	vm_size_t room = 0;
	uint8_t * xml;
	OSObject * parsed;
	OSDictionary * properties;
	OSString * error = NULL;
	char product[64] = "?";

	if (fID != 0) {
		return kIOReturnBusy;
	}
	if ((xml = structureInput(args, &length, &room, true)) == NULL) {
		return kIOReturnBadArgument;
	}
	parsed = OSUnserializeXML((const char *) xml, length, &error);
	properties = OSDynamicCast(OSDictionary, parsed);
	if (properties == NULL) {
		darwin_tl("hid: %s's device: its properties do not read (%s)\n", fProcess,
		    error != NULL ? error->getCStringNoCopy() : "not a dictionary");
		OSSafeReleaseNULL(error);
		OSSafeReleaseNULL(parsed);
		IOFreeData(xml, room);
		return kIOReturnBadArgument;
	}
	{
		OSString * name = OSDynamicCast(OSString, properties->getObject("Product"));
		OSData * descriptor = OSDynamicCast(OSData, properties->getObject("ReportDescriptor"));

		if (name != NULL) {
			strlcpy(product, name->getCStringNoCopy(), sizeof(product));
		}
		fDevice = OSTypeAlloc(IOHIDUserDevice);
		if (fDevice != NULL && (!fDevice->init(properties) || !fDevice->attach(this))) {
			OSSafeReleaseNULL(fDevice);
		}
		fID = (uint32_t) OSIncrementAtomic((volatile SInt32 *) &gHIDNextID);
		darwin_hid_post(DARWIN_HID_ADD, fID, mach_absolute_time(), xml, length);
		darwin_tl("hid: %s made device %u, \"%s\": a report descriptor of %u bytes, properties %u bytes\n", fProcess, fID,
		    product, descriptor != NULL ? descriptor->getLength() : 0, length);
	}
	parsed->release();
	IOFreeData(xml, room);
	return kIOReturnSuccess;
}

IOReturn
IOHIDResourceDeviceUserClient::handleReport(IOExternalMethodArguments * args)
{
	uint32_t length = 0;
	vm_size_t room = 0;
	uint64_t time = args->scalarInputCount >= 1 && args->scalarInput[0] != 0 ? args->scalarInput[0] : mach_absolute_time();
	uint8_t * report;

	if (fID == 0) {
		return kIOReturnNotReady;
	}
	if ((report = structureInput(args, &length, &room, false)) == NULL) {
		return kIOReturnBadArgument;
	}
	darwin_hid_post(DARWIN_HID_REPORT, fID, time, report, length);
	if (fReports++ < 3) {
		darwin_tl("hid: device %u: a report of %u bytes (%02x %02x %02x ...)\n", fID, length, report[0],
		    length > 1 ? report[1] : 0, length > 2 ? report[2] : 0);
	}
	IOFreeData(report, room);
	return kIOReturnSuccess;
}

IOReturn
IOHIDResourceDeviceUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	static uint32_t unknown;

	switch (selector) {
	case kMethodCreate:
		return create(args);
	case kMethodTerminate:
		end();
		return kIOReturnSuccess;
	case kMethodHandleReport:
		return handleReport(args);
	case kMethodPostReportResponse:
	case kMethodPostReportResponseLength:
		return kIOReturnSuccess;
	default:
		if (unknown++ < 8) {
			darwin_tl("hid: %s asks method %u of its device, which there is not here\n", fProcess, selector);
		}
		return kIOReturnUnsupported;
	}
}

void
MiniIOHIDResourceStart(void)
{
	IOService * resources = IOService::getResourceService();
	IOHIDResource * service = OSTypeAlloc(IOHIDResource);

	if (resources == NULL || service == NULL || !service->init() || !service->attach(resources)) {
		OSSafeReleaseNULL(service);
		darwin_tl("hid: cannot create IOHIDResource\n");
		return;
	}
	if (!service->start(resources)) {
		service->detach(resources);
	}
	service->release();
}

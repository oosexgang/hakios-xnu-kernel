/*
 * Just enough of IOKit and libkern's C++ classes for a driver of drivers/iokit to run as a host program (iosurface_test.cpp),
 * over the fake kernel's threads, clock and boot-args (../fakekernel). Every header of this directory includes this one.
 *
 * What it holds a driver to, as the kernel does: an object released once too often, a lock taken twice by one thread, a lock
 * given back by who has not got it and a buffer freed with another size than it was made with end the test; a program's memory
 * is only what the program has (fake_program_memory()), a mapping that may be written of memory that may not is not made; and
 * what is left over is counted (fake_objects, fake_ports()).
 */
#ifndef FAKEIOKIT_H
#define FAKEIOKIT_H

#include <map>
#include <string>
#include <vector>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include "fakekernel.h"

typedef int IOReturn;
typedef uint32_t IOOptionBits;
typedef uint64_t IOByteCount;
typedef uint32_t UInt32;
typedef int32_t SInt32;
typedef int64_t SInt64;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
typedef uint64_t IOVirtualAddress;
typedef uint64_t addr64_t;
typedef uint64_t AbsoluteTime;
typedef uint32_t mach_port_name_t;
typedef uint64_t io_user_reference_t;
typedef io_user_reference_t OSAsyncReference64[8];
#define kIOAsyncCalloutRefconIndex      2
#ifndef MACH_PORT_NULL
#define MACH_PORT_NULL                  0
#endif
#ifndef __APPLE__                       /* (its <pthread.h> has it) */
typedef uint32_t mach_port_t;
#endif
#define IPC_PORT_VALID(port)            ((port) != 0 && (port) != ~0u)

#define kIOReturnSuccess                0
#define FAKE_IORETURN(n)                ((IOReturn) (0xe0000000u | (n)))
#define kIOReturnError                  FAKE_IORETURN(0x2bc)
#define kIOReturnNoMemory               FAKE_IORETURN(0x2bd)
#define kIOReturnNoResources            FAKE_IORETURN(0x2be)
#define kIOReturnNotPrivileged          FAKE_IORETURN(0x2c1)
#define kIOReturnNotPermitted           FAKE_IORETURN(0x2e2)
#define kIOReturnBadArgument            FAKE_IORETURN(0x2c2)
#define kIOReturnIPCError               FAKE_IORETURN(0x2c0)
#define kIOReturnUnsupported            FAKE_IORETURN(0x2c7)
#define kIOReturnIOError                FAKE_IORETURN(0x2ca)
#define kIOReturnVMError                FAKE_IORETURN(0x2c8)
#define kIOReturnNotOpen                FAKE_IORETURN(0x2cd)
#define kIOReturnBusy                   FAKE_IORETURN(0x2d5)
#define kIOReturnTimeout                FAKE_IORETURN(0x2d6)
#define kIOReturnNotReady               FAKE_IORETURN(0x2d8)
#define kIOReturnNotWritable            FAKE_IORETURN(0x2da)
#define kIOReturnNoSpace                FAKE_IORETURN(0x2db)
#define kIOReturnAborted                FAKE_IORETURN(0x2eb)
#define kIOReturnNotFound               FAKE_IORETURN(0x2f0)

#define APPLE_KEXT_OVERRIDE             override
#define PAGE_MASK_64                    ((uint64_t) PAGE_MASK)
#define round_page_64(x)                (((uint64_t) (x) + PAGE_MASK_64) & ~PAGE_MASK_64)
#define trunc_page_64(x)                ((uint64_t) (x) & ~PAGE_MASK_64)
#define page_size                       PAGE_SIZE
#define TUNABLE(type, variable, name, value)    type variable = (value)
#define kMillisecondScale               1000000u
#define THREAD_ABORTSAFE                2

[[noreturn]] void fake_panic(const char * format, ...) __printflike(1, 2);

/* ---- atomics: what was there before is returned ---- */
static inline SInt32 OSIncrementAtomic(volatile void * p) { return __sync_fetch_and_add((volatile SInt32 *) p, 1); }
static inline SInt32 OSDecrementAtomic(volatile void * p) { return __sync_fetch_and_sub((volatile SInt32 *) p, 1); }
static inline SInt64 OSAddAtomic64(SInt64 n, volatile SInt64 * p) { return __sync_fetch_and_add(p, n); }
static inline SInt64 OSIncrementAtomic64(volatile SInt64 * p) { return OSAddAtomic64(1, p); }
#define OSCompareAndSwapPtr(old, now, p)        __sync_bool_compare_and_swap((p), (__typeof__(*(p))) (old), (now))
static inline UInt32 OSBitAndAtomic(UInt32 mask, volatile UInt32 * p) { return __sync_fetch_and_and(p, mask); }

/* ---- memory: each piece remembers its size ---- */
void * fake_alloc(size_t size);
void fake_free(void * p, size_t size);
#define IOMallocData(size)              fake_alloc(size)
#define IOMallocZeroData(size)          fake_alloc(size)
#define IOMallocZero(size)              fake_alloc(size)
#define IOFreeData(p, size)             fake_free((p), (size))
#define IOMalloc(size)                  fake_alloc(size)
#define IOFree(p, size)                 fake_free((p), (size))
#define IONew(type, count)              ((type *) fake_alloc(sizeof(type) * (count)))
#define IONewZero(type, count)          IONew(type, (count))
#define IODelete(p, type, count)        fake_free((p), sizeof(type) * (count))
#define IONewData(type, count)          IONew(type, (count))
#define IODeleteData(p, type, count)    IODelete((p), type, (count))
/* how many more bytes the kernel will give for a buffer of IOKit's; and how many pieces of memory are out */
extern uint64_t fake_memory_left;
extern int fake_pieces;

/* ---- locks ---- */
struct IOLock;
IOLock * IOLockAlloc(void);
void IOLockFree(IOLock * lock);
void IOLockLock(IOLock * lock);
void IOLockUnlock(IOLock * lock);
int IOLockSleep(IOLock * lock, void * event, UInt32 interruptible);
int IOLockSleepDeadline(IOLock * lock, void * event, AbsoluteTime deadline, UInt32 interruptible);
void IOLockWakeup(IOLock * lock, void * event, bool one);
/*
 * Set by a test while a driver of this thread may not wait (the way back to the loader, a panic's: preemption is off there): a lock taken, a
 * sleep and memory asked for end the test then, as the kernel does.
 */
extern thread_local bool fake_no_waiting;
static inline void IODelay(unsigned us) { delay_for_interval(us, 1000); }
enum { kPEGraphicsMode = 1, kPEReleaseScreen = 4 };
void PE_initialize_console(void * info, int what);      /* the kernel's text console told so: the test's */

/* ---- tasks: a program, its memory and its ports ---- */
struct fake_range {
	uint8_t * bytes;
	uint64_t  size;
	bool      writable;
};
class OSObject;
struct fake_task {
	uint64_t                                id;             /* its unique id, never given again */
	int                                     holds;
	std::vector<struct fake_range>          ranges;
	std::map<mach_port_name_t, OSObject *>  ports;          /* the kernel's objects it has send rights to */
};
extern task_t kernel_task, fake_current_task;
static inline task_t current_task(void) { return fake_current_task; }
extern "C" uint64_t get_task_uniqueid(task_t task);
void task_reference(task_t task);
void task_deallocate(task_t task);
task_t fake_program(void);                      /* a new one, held by the test: fake_program_gone() */
/* it ends: its memory and its ports go, and the next program made may stand at its address, as in the kernel */
void fake_program_gone(task_t task);
uint8_t * fake_program_memory(task_t task, uint64_t size, bool writable);
/* what stands at ADDRESS, as a mapping made in TASK gave it, for SIZE bytes; NULL: nothing mapped there */
uint8_t * fake_at(task_t task, uint64_t address, uint64_t size, bool to_write);

/* ---- objects ---- */
extern int fake_objects;                        /* how many there are */

class OSObject
{
	volatile int retains = 1;

public:
	OSObject() { __sync_add_and_fetch(&fake_objects, 1); }
	virtual ~OSObject();
	/* (an object's memory is not given out again, so that one used after its end is known for what it is) */
	static void operator delete(void *) {}
	virtual bool init(void) { return true; }
	virtual void free(void) { delete this; }
	virtual void serializeTo(std::string & out) const { out += 'O'; }
	bool serialize(class OSSerialize * s) const;
	void retain(void);
	void release(void);
	int getRetainCount(void) const;
};
typedef OSObject OSMetaClassBase;

/* (a class's members start out as zeros, as memory of the kernel's for an object does: OSTypeAlloc's parentheses) */
#define OSDeclareDefaultStructors(name)         public: name() = default; virtual ~name() = default; private:
#define OSDefineMetaClassAndStructors(name, super)      static_assert(sizeof(name) >= sizeof(super), "a class")
#define OSTypeAlloc(type)                       (new type())
#define OSDynamicCast(type, object)             (dynamic_cast<type *>(object))
#define OSSafeReleaseNULL(object)               do { if ((object) != NULL) { (object)->release(); (object) = NULL; } } while (0)

class OSString : public OSObject
{
public:
	std::string text;

	explicit OSString(const char * s) : text(s) {}
	static OSString * withCString(const char * s) { return new OSString(s); }
	const char * getCStringNoCopy(void) const { return text.c_str(); }
	bool isEqualTo(const char * s) const { return text == s; }
	void serializeTo(std::string & out) const override;
};

class OSSymbol : public OSString
{
public:
	explicit OSSymbol(const char * s) : OSString(s) {}
};

class OSNumber : public OSObject
{
public:
	uint64_t value;

	explicit OSNumber(uint64_t n) : value(n) {}
	static OSNumber * withNumber(uint64_t n, unsigned bits) { return new OSNumber(bits < 64 ? n & ((1ull << bits) - 1) : n); }
	uint32_t unsigned32BitValue(void) const { return (uint32_t) value; }
	uint64_t unsigned64BitValue(void) const { return value; }
	void serializeTo(std::string & out) const override;
};

class OSBoolean : public OSObject
{
public:
	bool value;

	explicit OSBoolean(bool b) : value(b) {}
	bool isTrue(void) const { return value; }
	void serializeTo(std::string & out) const override;
};
extern OSBoolean * const kOSBooleanTrue, * const kOSBooleanFalse;

class OSData : public OSObject
{
public:
	std::string bytes;

	OSData(const void * p, size_t n) : bytes((const char *) p, n) {}
	static OSData * withBytes(const void * p, unsigned n) { return new OSData(p, n); }
	unsigned getLength(void) const { return (unsigned) bytes.size(); }
	const void * getBytesNoCopy(void) const { return bytes.data(); }
	void serializeTo(std::string & out) const override;
};

class OSArray : public OSObject
{
	std::vector<OSObject *> all;

public:
	static OSArray * withCapacity(unsigned) { return new OSArray; }
	unsigned getCount(void) const { return (unsigned) all.size(); }
	OSObject * getObject(unsigned i) const { return i < all.size() ? all[i] : NULL; }
	bool setObject(OSObject * object);
	void free(void) override;
	void serializeTo(std::string & out) const override;
};

class OSDictionary : public OSObject
{
public:
	std::map<std::string, OSObject *> all;

	static OSDictionary * withCapacity(unsigned) { return new OSDictionary; }
	unsigned getCount(void) const { return (unsigned) all.size(); }
	OSObject * getObject(const char * key) const;
	OSObject * getObject(const OSString * key) const { return getObject(key->getCStringNoCopy()); }
	bool setObject(const char * key, OSObject * object);
	bool setObject(const OSString * key, OSObject * object) { return setObject(key->getCStringNoCopy(), object); }
	void removeObject(const char * key);
	void removeObject(const OSString * key) { removeObject(key->getCStringNoCopy()); }
	bool merge(const OSDictionary * other);
	void flushCollection(void);
	void free(void) override;
	void serializeTo(std::string & out) const override;
};

class OSCollectionIterator : public OSObject
{
	std::vector<OSSymbol *> keys;
	size_t next = 0;

public:
	static OSCollectionIterator * withCollection(const OSDictionary * of);
	OSObject * getNextObject(void) { return next < keys.size() ? keys[next++] : NULL; }
	void free(void) override;
};

/* (a form of this test's own; what it reads and what it does not is not the kernel's parser's business here) */
class OSSerialize : public OSObject
{
public:
	std::string bytes;

	static OSSerialize * binaryWithCapacity(unsigned) { return new OSSerialize; }
	unsigned getLength(void) const { return (unsigned) bytes.size(); }
	const char * text(void) const { return bytes.data(); }
};
OSObject * OSUnserializeXML(const char * buffer, size_t size, OSString ** error);
std::string fake_serialized(const OSObject * object);

/* ---- memory descriptors ---- */
#define kIODirectionIn                  1u              /* a device writes the memory */
#define kIODirectionOut                 2u
#define kIODirectionInOut               3u
#define kIODirectionOutIn               3u
#define kIOMemoryPhysicallyContiguous   0x10u
#define kIOMemoryKernelUserShared       0x10000u
#define kIOMemoryMapperNone             0x800u
#define kIOMemoryPageable               0x400u
#define kIOMemoryPurgeable              0x80000u
#define kIOMapAnywhere                  0x1u
#define kIOMapDefaultCache              0u
#define kIOMapInhibitCache              0x100u
#define kIOMapOverwrite                 0x10000000u     /* (its address is not looked at here: the mapping is made anywhere) */
#define kIOMapCopybackCache             0x300u
#define kIOMapWriteCombineCache         0x400u
#define kIOMapReadOnly                  0x1000u
#define kIOMapReference                 0x20000u

class IOMemoryMap;
class IOMemoryDescriptor : public OSObject
{
public:
	uint8_t *       bytes;          /* in this process, once it is known to be there: prepare() */
	uint64_t        length;
	IOOptionBits    options;
	task_t          task;           /* whose memory it was made of */
	bool            writable;
	int             prepared;       /* how often: read or written while it is not, the kernel panics, and so does this */
	bool            own;            /* the kernel's own memory, always there */
	bool            readOnly;       /* prepared for reading alone: not prepared for writing as well until it is let go of */
	/* for the tests: called after every readBytes(), the moment another thread of the program changes its memory */
	void            (*afterRead)(IOMemoryDescriptor *);
	unsigned        mapped;                 /* how often a mapping was asked for */

	static IOMemoryDescriptor * withAddressRange(mach_vm_address_t address, mach_vm_size_t size, IOOptionBits options, task_t task);
	virtual IOByteCount getLength(void) const { return length; }
	virtual IOByteCount readBytes(IOByteCount from, void * to, IOByteCount size);
	virtual IOByteCount writeBytes(IOByteCount to, const void * from, IOByteCount size);
	virtual IOReturn prepare(IOOptionBits direction = 0);
	virtual IOReturn complete(IOOptionBits direction = 0);
	virtual addr64_t getPhysicalSegment(IOByteCount at, IOByteCount * got, IOOptionBits options = 0);
	IOMemoryMap * createMappingInTask(task_t into, mach_vm_address_t at, IOOptionBits options, mach_vm_size_t offset = 0,
	    mach_vm_size_t size = 0);
	IOMemoryMap * map(IOOptionBits options = 0) { return createMappingInTask(kernel_task, 0, options | kIOMapAnywhere); }
};

/* physical memory that is not the kernel's, and which fake_physical() has put there */
class IODeviceMemory : public IOMemoryDescriptor
{
public:
	static IODeviceMemory * withRange(uint64_t address, uint64_t size);
};

class IOBufferMemoryDescriptor : public IOMemoryDescriptor
{
public:
	static IOBufferMemoryDescriptor * inTaskWithOptions(task_t task, IOOptionBits options, vm_size_t size, vm_offset_t alignment = 1);
	static IOBufferMemoryDescriptor * inTaskWithPhysicalMask(task_t task, IOOptionBits options, mach_vm_size_t size, uint64_t mask);
	static IOBufferMemoryDescriptor * withOptions(IOOptionBits options, vm_size_t size, vm_offset_t alignment = 1);
	static IOBufferMemoryDescriptor * withCapacity(vm_size_t size, IOOptionBits direction, bool contiguous = false);
	vm_size_t       capacity;
	uint64_t        physical;       /* asked for below 4 GB: where it is, by the numbers a device would be given; else 0 */

	void * getBytesNoCopy(void) { return bytes; }
	vm_size_t getCapacity(void) const { return capacity; }
	void setLength(vm_size_t size);
	bool appendBytes(const void * from, vm_size_t size);    /* (as much of it as there is room for) */
	void free(void) override;
};
/* a part of another's memory, which it holds */
class IOSubMemoryDescriptor : public IOMemoryDescriptor
{
public:
	IOMemoryDescriptor *    whole;

	static IOSubMemoryDescriptor * withSubRange(IOMemoryDescriptor * of, IOByteCount offset, IOByteCount length, IOOptionBits options);
	void free(void) override;
};

/* physical memory that is not the kernel's: BYTES, a device's registers say, at ADDRESS (withAddressRange() of no task) */
void fake_physical(uint64_t address, void * bytes, uint64_t size);
/* what is at ADDRESS for SIZE bytes, there or in a buffer below 4 GB; NULL: nothing */
uint8_t * fake_at_physical(uint64_t address, uint64_t size);
/* how much there is below 4 GB for buffers in one piece: none, unless a test says so */
extern uint64_t fake_low_memory;

class IOMemoryMap : public OSObject
{
public:
	IOMemoryDescriptor *    memory;         /* held */
	task_t                  task;
	uint64_t                address, size, offset;
	bool                    readOnly;

	mach_vm_address_t getAddress(void) const { return address; }
	IOVirtualAddress getVirtualAddress(void) const { return address; }
	mach_vm_size_t getLength(void) const { return size; }
	void free(void) override;
};

#include "IOKit/IOReportTypes.h"

/* ---- services and user clients ---- */
#define kIOUserClientClassKey                                           "IOUserClientClass"
#define kIOUserClientDefaultLockingKey                                  "IOUserClientDefaultLocking"
#define kIOUserClientDefaultLockingSetPropertiesKey                     "IOUserClientDefaultLockingSetProperties"
#define kIOUserClientDefaultLockingSingleThreadExternalMethodKey        "IOUserClientDefaultLockingSingleThreadExternalMethod"

typedef const struct fake_plane * IORegistryPlane;
extern const IORegistryPlane gIODTPlane;

class IORegistryEntry : public OSObject
{
public:
	OSDictionary *  properties;

	virtual bool init(OSDictionary * properties);
	virtual bool init(void) override { return init(NULL); }
	virtual void free(void) override;
	bool setProperty(const char * key, OSObject * value);
	bool setProperty(const char * key, const char * value);
	bool setProperty(const char * key, unsigned long long value, unsigned bits);
	bool setProperty(const char * key, void * bytes, unsigned length);
	OSObject * getProperty(const char * key) const { return properties != NULL ? properties->getObject(key) : NULL; }
	void setName(const char *) {}
	bool attachToParent(IORegistryEntry * parent, IORegistryPlane plane);
	/* the device tree's node of that path (of those fake_node() made), returned; NULL: there is none */
	static IORegistryEntry * fromPath(const char * path, IORegistryPlane plane);
};
/* a node of the device tree, there from now on; and how many nodes were put under it */
IORegistryEntry * fake_node(const char * path);
unsigned fake_children(const char * path);

class IOService : public IORegistryEntry
{
public:
	IOService *     provider;       /* held */
	std::vector<IOService *> clients;       /* what is attached to it, held */
	bool            inactive, registered;

	virtual bool attach(IOService * to);
	virtual void detach(IOService * from);
	virtual bool start(IOService *) { return true; }
	virtual void free(void) override;
	void registerService(void) { registered = true; }
	bool isInactive(void) const { return inactive; }
	bool terminate(void) { inactive = true; return true; }
	IOService * getProvider(void) const { return provider; }
	static IOService * getResourceService(void);
	static IOService * getPlatform(void);

	const char * getName(void) const { return "a service"; }
	/* the reports of a driver (IOReportFamily), which has none unless it says so */
	virtual IOReturn configureReport(IOReportChannelList * channels, uint32_t action, void * result, void * destination);
	virtual IOReturn updateReport(IOReportChannelList * channels, uint32_t action, void * result, void * destination);
	static OSDictionary * registryEntryIDMatching(uint64_t id, OSDictionary * table = NULL);
	static IOService * copyMatchingService(OSDictionary * matching);
};
/* a service found by its registry entry ID, which is returned, until it is withdrawn (it is not held) */
uint64_t fake_publish(IOService * service);
void fake_withdraw(uint64_t id);
typedef IOReturn (IOService::* IOTrap)(void *, void *, void *, void *, void *, void *);
struct IOExternalTrap {
	IOService *     object;
	IOTrap          func;
};

struct IOExternalMethodDispatch;
struct IOExternalMethodArguments {
	uint32_t                version;
	uint32_t                selector;
	mach_port_t             asyncWakePort;
	io_user_reference_t *   asyncReference;
	uint32_t                asyncReferenceCount;
	const uint64_t *        scalarInput;
	uint32_t                scalarInputCount;
	const void *            structureInput;
	uint32_t                structureInputSize;
	IOMemoryDescriptor *    structureInputDescriptor;
	uint64_t *              scalarOutput;
	uint32_t                scalarOutputCount;
	void *                  structureOutput;
	uint32_t                structureOutputSize;
	IOMemoryDescriptor *    structureOutputDescriptor;
	uint32_t                structureOutputDescriptorSize;
};

#define kIOClientPrivilegeAdministrator "root"
class IOUserClient : public IOService
{
public:
	virtual bool initWithTask(task_t, void *, UInt32, OSDictionary * properties) { return IOService::init(properties); }
	virtual bool initWithTask(task_t, void *, UInt32) { return IOService::init(NULL); }
	virtual IOReturn clientClose(void) { return kIOReturnUnsupported; }
	virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *)
	{ return kIOReturnUnsupported; }
	virtual IOExternalTrap * getTargetAndTrapForIndex(IOService **, UInt32) { return NULL; }
	virtual IOReturn registerNotificationPort(mach_port_t, UInt32, io_user_reference_t) { return kIOReturnUnsupported; }
	virtual IOReturn clientMemoryForType(UInt32, IOOptionBits *, IOMemoryDescriptor **) { return kIOReturnUnsupported; }
	virtual IOService * getService(void) { return getProvider(); }

	static IOReturn clientHasPrivilege(void * task, const char * privilege);        /* fake_uid */
	static IOReturn copyObjectForPortNameInTask(task_t task, mach_port_name_t name, OSObject ** object);
	static IOReturn copyPortNameForObjectInTask(task_t task, OSObject * object, mach_port_name_t * name);
	static IOReturn sendAsyncResult64(OSAsyncReference64 reference, IOReturn result, io_user_reference_t args[], UInt32 count);
	static IOReturn sendAsyncResult64WithOptions(OSAsyncReference64 reference, IOReturn result, io_user_reference_t args[],
	    UInt32 count, IOOptionBits options);
	static void setAsyncReference64(OSAsyncReference64 reference, mach_port_t port, mach_vm_address_t callback,
	    io_user_reference_t refcon, task_t task);
	static IOReturn releaseNotificationPort(mach_port_t port);
	static IOReturn releaseAsyncReference64(OSAsyncReference64 reference);
};
#define kIOUserNotifyOptionCanDrop      1u
extern "C" mach_port_t ipc_port_copy_send_mqueue(mach_port_t port);

/* the ports notifications go to: a new one, with one send right; the rights to it that are left; and what was sent to it */
mach_port_t fake_port(void);
int fake_port_rights(mach_port_t port);
struct fake_message {
	mach_port_t             port;
	IOReturn                result;
	std::vector<uint64_t>   args;
};
extern std::vector<struct fake_message> fake_messages;

#endif /* FAKEIOKIT_H */

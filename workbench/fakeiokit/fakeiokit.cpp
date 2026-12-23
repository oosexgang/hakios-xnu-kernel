/* The stand-in for IOKit and libkern's C++ classes that the tests of drivers/iokit run over: fakeiokit.h says what it is. */
#include "fakeiokit.h"

#include <unistd.h>

#define DEAD    (-0x0dead)

void
fake_panic(const char * format, ...)
{
	va_list arguments;

	fprintf(stderr, "FAIL: the kernel would panic: ");
	va_start(arguments, format);
	vfprintf(stderr, format, arguments);
	va_end(arguments);
	fprintf(stderr, "\n");
	_exit(3);
}

/* one lock over everything of this file's; taken and given back within one function */
static pthread_mutex_t all_of_it = PTHREAD_MUTEX_INITIALIZER;
struct held {
	held() { pthread_mutex_lock(&all_of_it); }
	~held() { pthread_mutex_unlock(&all_of_it); }
};

/* ---- memory ---- */

uint64_t fake_memory_left = 1ull << 30;
int fake_pieces;
static std::map<void *, size_t> pieces;
thread_local bool fake_no_waiting;

static void
may_wait(const char * what)
{
	if (fake_no_waiting) {
		fake_panic("%s with preemption disabled", what);
	}
}

void *
fake_alloc(size_t size)
{
	may_wait("memory asked for");
	void * p = size != 0 && size <= 1u << 30 ? calloc(1, size) : NULL;

	if (p != NULL) {
		held lock;

		pieces[p] = size;
		fake_pieces++;
	}
	return p;
}

void
fake_free(void * p, size_t size)
{
	if (p == NULL) {
		return;
	}
	{
		held lock;
		std::map<void *, size_t>::iterator at = pieces.find(p);

		if (at == pieces.end()) {
			fake_panic("memory freed that is nobody's (%zu bytes)", size);
		}
		if (at->second != size) {
			fake_panic("memory of %zu bytes freed as %zu", at->second, size);
		}
		pieces.erase(at);
		fake_pieces--;
	}
	free(p);
}

/* ---- locks ---- */

struct IOLock {
	pthread_mutex_t mutex;
	pthread_cond_t  woken;
	pthread_t       owner;
	bool            taken;
};

IOLock *
IOLockAlloc(void)
{
	IOLock * lock = (IOLock *) fake_alloc(sizeof(IOLock));

	pthread_mutex_init(&lock->mutex, NULL);
	pthread_cond_init(&lock->woken, NULL);
	return lock;
}

void
IOLockFree(IOLock * lock)
{
	if (lock->taken) {
		fake_panic("a lock freed while it is held");
	}
	pthread_mutex_destroy(&lock->mutex);
	pthread_cond_destroy(&lock->woken);
	fake_free(lock, sizeof(*lock));
}

static bool
mine(const IOLock * lock)
{
	return lock->taken && pthread_equal(lock->owner, pthread_self());
}

void
IOLockLock(IOLock * lock)
{
	may_wait("a lock taken");
	if (mine(lock)) {
		fake_panic("a lock taken twice by one thread");
	}
	pthread_mutex_lock(&lock->mutex);
	lock->owner = pthread_self();
	lock->taken = true;
}

void
IOLockUnlock(IOLock * lock)
{
	if (!mine(lock)) {
		fake_panic("a lock given back by who has not got it");
	}
	lock->taken = false;
	pthread_mutex_unlock(&lock->mutex);
}

int
IOLockSleepDeadline(IOLock * lock, void *, AbsoluteTime deadline, UInt32)
{
	const uint64_t now = mach_absolute_time();
	uint64_t ns = 0;
	struct timespec until;
	int error;

	if (!mine(lock)) {
		fake_panic("a sleep with a lock that is not held");
	}
	if (deadline > now) {
		absolutetime_to_nanoseconds(deadline - now, &ns);
	}
	clock_gettime(CLOCK_REALTIME, &until);
	ns += (uint64_t) until.tv_nsec;
	until.tv_sec += (time_t) (ns / NSEC_PER_SEC);
	until.tv_nsec = (long) (ns % NSEC_PER_SEC);
	lock->taken = false;
	error = pthread_cond_timedwait(&lock->woken, &lock->mutex, &until);
	lock->owner = pthread_self();
	lock->taken = true;
	return error == 0 ? THREAD_AWAKENED : THREAD_TIMED_OUT;
}

int
IOLockSleep(IOLock * lock, void *, UInt32)
{
	if (!mine(lock)) {
		fake_panic("a sleep with a lock that is not held");
	}
	lock->taken = false;
	pthread_cond_wait(&lock->woken, &lock->mutex);
	lock->owner = pthread_self();
	lock->taken = true;
	return THREAD_AWAKENED;
}

/* (every sleeper of the lock looks again: which event it was is for its own condition to say) */
void
IOLockWakeup(IOLock * lock, void *, bool)
{
	pthread_cond_broadcast(&lock->woken);
}

/* ---- tasks ---- */

static struct fake_task the_kernel = { 1, 1, {}, {} };
task_t kernel_task = &the_kernel, fake_current_task = &the_kernel;
static uint64_t task_ids = 1;
static std::vector<task_t> gone;                        /* the memory of tasks that ended, for the next ones */
static std::vector<IOMemoryMap *> mappings;             /* every one there is, in any task */

uint64_t
get_task_uniqueid(task_t task)
{
	return task->id != 0 ? task->id : ~0ull;
}

void
task_reference(task_t task)
{
	__sync_add_and_fetch(&task->holds, 1);
}

void
task_deallocate(task_t task)
{
	const int left = __sync_sub_and_fetch(&task->holds, 1);

	if (left < 0) {
		fake_panic("a task let go once too often");
	}
	if (left == 0) {
		held lock;

		gone.push_back(task);
	}
}

task_t
fake_program(void)
{
	held lock;
	task_t task;

	if (!gone.empty()) {
		task = gone.back();
		gone.pop_back();
	} else {
		task = new fake_task();
	}
	task->id = ++task_ids;
	task->holds = 1;
	return task;
}

void
fake_program_gone(task_t task)
{
	std::map<mach_port_name_t, OSObject *> ports;

	ports.swap(task->ports);
	for (std::map<mach_port_name_t, OSObject *>::iterator at = ports.begin(); at != ports.end(); ++at) {
		at->second->release();
	}
	task->ranges.clear();           /* (the bytes stay: a descriptor that is prepared holds them) */
	task->id = 0;
	task_deallocate(task);
}

uint8_t *
fake_program_memory(task_t task, uint64_t size, bool writable)
{
	void * bytes = NULL;

	if (posix_memalign(&bytes, PAGE_SIZE, (size_t) round_page_64(size)) != 0) {
		fake_panic("the test has no memory");
	}
	memset(bytes, 0, (size_t) round_page_64(size));
	task->ranges.push_back(fake_range { (uint8_t *) bytes, round_page_64(size), writable });
	return (uint8_t *) bytes;
}

/* what TASK has at ADDRESS of its own memory */
static bool
its_own(task_t task, uint64_t address, uint64_t size, bool to_write)
{
	for (size_t i = 0; i < task->ranges.size(); i++) {
		const struct fake_range & r = task->ranges[i];
		const uint64_t from = (uint64_t) (uintptr_t) r.bytes;

		if (address >= from && size <= r.size && address - from <= r.size - size && (r.writable || !to_write)) {
			return true;
		}
	}
	return false;
}

uint8_t *
fake_at(task_t task, uint64_t address, uint64_t size, bool to_write)
{
	held lock;

	if (its_own(task, address, size, to_write)) {
		return (uint8_t *) (uintptr_t) address;
	}
	for (size_t i = 0; i < mappings.size(); i++) {
		const IOMemoryMap * map = mappings[i];

		if (map->task == task && address >= map->address && size <= map->size && address - map->address <= map->size - size &&
		    !(to_write && map->readOnly)) {
			return (uint8_t *) (uintptr_t) address;
		}
	}
	return NULL;
}

/* ---- objects ---- */

int fake_objects;

OSObject::~OSObject()
{
	__sync_sub_and_fetch(&fake_objects, 1);
	retains = DEAD;
}

int
OSObject::getRetainCount(void) const
{
	if (retains <= 0) {
		fake_panic("an object used after its end");
	}
	return retains;
}

void
OSObject::retain(void)
{
	if (__sync_fetch_and_add(&retains, 1) <= 0) {
		fake_panic("an object held after its end");
	}
}

void
OSObject::release(void)
{
	const int before = __sync_fetch_and_sub(&retains, 1);

	if (before <= 0) {
		fake_panic("an object let go once too often");
	}
	if (before == 1) {
		retains = 1;            /* (free() may ask) */
		free();
	}
}

bool
OSObject::serialize(OSSerialize * s) const
{
	serializeTo(s->bytes);
	return true;
}

static void
sized(std::string & out, char what, const std::string & bytes)
{
	out += what + std::to_string(bytes.size()) + ":" + bytes;
}

/* (no destructor runs for them at the program's end) */
OSBoolean * const kOSBooleanTrue = new OSBoolean(true), * const kOSBooleanFalse = new OSBoolean(false);

void OSString::serializeTo(std::string & out) const { sized(out, 'S', text); }
void OSData::serializeTo(std::string & out) const { sized(out, 'D', bytes); }
void OSNumber::serializeTo(std::string & out) const { out += "N" + std::to_string(value) + ";"; }
void OSBoolean::serializeTo(std::string & out) const { out += value ? 'T' : 'F'; }

void
OSArray::serializeTo(std::string & out) const
{
	out += "A" + std::to_string(all.size()) + ":";
	for (size_t i = 0; i < all.size(); i++) {
		all[i]->serializeTo(out);
	}
}

void
OSDictionary::serializeTo(std::string & out) const
{
	out += "M" + std::to_string(all.size()) + ":";
	for (std::map<std::string, OSObject *>::const_iterator at = all.begin(); at != all.end(); ++at) {
		sized(out, 'S', at->first);
		at->second->serializeTo(out);
	}
}

bool
OSArray::setObject(OSObject * object)
{
	if (object == NULL) {
		return false;
	}
	object->retain();
	all.push_back(object);
	return true;
}

void
OSArray::free(void)
{
	for (size_t i = 0; i < all.size(); i++) {
		all[i]->release();
	}
	all.clear();
	OSObject::free();
}

OSObject *
OSDictionary::getObject(const char * key) const
{
	std::map<std::string, OSObject *>::const_iterator at = all.find(key);

	return at != all.end() ? at->second : NULL;
}

bool
OSDictionary::setObject(const char * key, OSObject * object)
{
	if (key == NULL || object == NULL) {
		return false;
	}
	object->retain();               /* (first: it may be the one that is there) */
	removeObject(key);
	all[key] = object;
	return true;
}

void
OSDictionary::removeObject(const char * key)
{
	std::map<std::string, OSObject *>::iterator at = all.find(key);

	if (at != all.end()) {
		OSObject * object = at->second;

		all.erase(at);
		object->release();
	}
}

bool
OSDictionary::merge(const OSDictionary * other)
{
	for (std::map<std::string, OSObject *>::const_iterator at = other->all.begin(); at != other->all.end(); ++at) {
		setObject(at->first.c_str(), at->second);
	}
	return true;
}

void
OSDictionary::flushCollection(void)
{
	while (!all.empty()) {
		removeObject(all.begin()->first.c_str());
	}
}

void
OSDictionary::free(void)
{
	flushCollection();
	OSObject::free();
}

OSCollectionIterator *
OSCollectionIterator::withCollection(const OSDictionary * of)
{
	OSCollectionIterator * it = new OSCollectionIterator;

	for (std::map<std::string, OSObject *>::const_iterator at = of->all.begin(); at != of->all.end(); ++at) {
		it->keys.push_back(new OSSymbol(at->first.c_str()));
	}
	return it;
}

void
OSCollectionIterator::free(void)
{
	for (size_t i = 0; i < keys.size(); i++) {
		keys[i]->release();
	}
	OSObject::free();
}

/* what serializeTo() writes, read back; NULL for anything else */
static OSObject *
parsed(const char *& p, const char * end, int depth)
{
	const char what = p < end ? *p++ : 0;
	uint64_t n = 0;
	OSObject * object = NULL;

	if (what == 'T' || what == 'F') {
		object = what == 'T' ? kOSBooleanTrue : kOSBooleanFalse;
		object->retain();
		return object;
	}
	if (what == 0 || strchr("SDNAM", what) == NULL || depth > 8) {
		return NULL;
	}
	const char * digits = p;

	while (p < end && *p >= '0' && *p <= '9') {
		n = n * 10 + (uint64_t) (*p++ - '0');
	}
	if (p == digits || p == end || *p++ != (what == 'N' ? ';' : ':')) {
		return NULL;
	}
	if (what == 'N') {
		return new OSNumber(n);
	}
	if (what == 'S' || what == 'D') {
		if (n > (uint64_t) (end - p)) {
			return NULL;
		}
		const std::string text(p, (size_t) n);

		p += n;
		return what == 'S' ? (OSObject *) new OSString(text.c_str()) : new OSData(text.data(), text.size());
	}
	if (what == 'A') {
		OSArray * array = new OSArray;

		for (uint64_t i = 0; i < n; i++) {
			if ((object = parsed(p, end, depth + 1)) == NULL) {
				array->release();
				return NULL;
			}
			array->setObject(object);
			object->release();
		}
		return array;
	}
	OSDictionary * all = new OSDictionary;

	for (uint64_t i = 0; i < n; i++) {
		OSObject * key = parsed(p, end, depth + 1);
		OSString * name = OSDynamicCast(OSString, key);

		object = name != NULL ? parsed(p, end, depth + 1) : NULL;
		if (object != NULL) {
			all->setObject(name, object);
			object->release();
		}
		OSSafeReleaseNULL(key);
		if (object == NULL) {
			all->release();
			return NULL;
		}
	}
	return all;
}

OSObject *
OSUnserializeXML(const char * buffer, size_t size, OSString ** error)
{
	const char * p = buffer;
	OSObject * object = parsed(p, buffer + size, 0);

	if (object == NULL && error != NULL) {
		*error = OSString::withCString("syntax error");
	}
	return object;
}

std::string
fake_serialized(const OSObject * object)
{
	std::string out;

	object->serializeTo(out);
	return out;
}

/* ---- memory descriptors ---- */

IOMemoryDescriptor *
IOMemoryDescriptor::withAddressRange(mach_vm_address_t address, mach_vm_size_t size, IOOptionBits options, task_t task)
{
	IOMemoryDescriptor * memory;

	if (task == NULL) {
		uint8_t * there = fake_at_physical(address, size);

		if (there == NULL) {
			return NULL;
		}
		memory = new IOMemoryDescriptor();
		memory->bytes = there;
		memory->length = size;
		memory->options = options;
		memory->writable = memory->own = true;
		return memory;
	}
	memory = new IOMemoryDescriptor();
	memory->bytes = (uint8_t *) (uintptr_t) address;
	memory->length = size;
	memory->options = options;
	memory->task = task;
	memory->writable = (options & kIODirectionIn) != 0;
	return memory;
}

IODeviceMemory *
IODeviceMemory::withRange(uint64_t address, uint64_t size)
{
	uint8_t * there = fake_at_physical(address, size);
	IODeviceMemory * memory;

	if (there == NULL) {
		return NULL;
	}
	memory = new IODeviceMemory();
	memory->bytes = there;
	memory->length = size;
	memory->options = kIODirectionInOut;
	memory->writable = memory->own = true;
	return memory;
}

IOReturn
IOMemoryDescriptor::prepare(IOOptionBits direction)
{
	const bool to_write = ((direction != 0 ? direction : options) & kIODirectionIn) != 0;

	if (prepared != 0 && readOnly && to_write) {
		return kIOReturnNotWritable;
	}
	if (!own && !its_own(task, (uint64_t) (uintptr_t) bytes, length, writable)) {
		return kIOReturnVMError;
	}
	if (__sync_add_and_fetch(&prepared, 1) == 1) {
		readOnly = !to_write && !own;
	}
	return kIOReturnSuccess;
}

IOReturn
IOMemoryDescriptor::complete(IOOptionBits)
{
	if (__sync_sub_and_fetch(&prepared, 1) < 0) {
		fake_panic("memory let go more often than it was held");
	}
	return kIOReturnSuccess;
}

IOByteCount
IOMemoryDescriptor::readBytes(IOByteCount from, void * to, IOByteCount size)
{
	if (!own && prepared == 0) {
		fake_panic("IOGMD: not wired for the IODMACommand (%llu bytes read)", (unsigned long long) size);
	}
	if (from > length || size > length - from) {
		return 0;
	}
	memcpy(to, bytes + from, (size_t) size);
	if (afterRead != NULL) {
		afterRead(this);
	}
	return size;
}

IOByteCount
IOMemoryDescriptor::writeBytes(IOByteCount to, const void * from, IOByteCount size)
{
	if (!own && prepared == 0) {
		fake_panic("IOGMD: not wired for the IODMACommand (%llu bytes written)", (unsigned long long) size);
	}
	if (!writable || to > length || size > length - to) {
		return 0;
	}
	memcpy(bytes + to, from, (size_t) size);
	return size;
}

addr64_t
IOMemoryDescriptor::getPhysicalSegment(IOByteCount at, IOByteCount * got, IOOptionBits)
{
	if (got != NULL) {
		*got = at < length ? length - at : 0;
	}
	const IOBufferMemoryDescriptor * buffer = dynamic_cast<const IOBufferMemoryDescriptor *>(this);

	return at >= length ? 0 : (buffer != NULL && buffer->physical != 0 ? buffer->physical : (addr64_t) (uintptr_t) bytes) + at;
}

IOMemoryMap *
IOMemoryDescriptor::createMappingInTask(task_t into, mach_vm_address_t, IOOptionBits how, mach_vm_size_t offset, mach_vm_size_t size)
{
	IOMemoryMap * map;

	getRetainCount();                       /* (it is there) */
	if (how & kIOMapReference) {
		held lock;

		for (size_t i = 0; i < mappings.size(); i++) {
			if (mappings[i]->memory == this && mappings[i]->task == into) {
				mappings[i]->retain();
				return mappings[i];
			}
		}
		return NULL;
	}
	mapped++;
	if (into->id == 0 || offset > length || size > length - offset || (!writable && !(how & kIOMapReadOnly)) ||
	    (!own && !its_own(task, (uint64_t) (uintptr_t) bytes, length, writable) && prepared == 0)) {
		return NULL;
	}
	map = new IOMemoryMap();
	map->memory = this;
	retain();
	map->task = into;
	map->offset = offset;
	map->address = (uint64_t) (uintptr_t) bytes + offset;
	map->size = size != 0 ? size : length - offset;
	map->readOnly = (how & kIOMapReadOnly) != 0;
	held lock;
	mappings.push_back(map);
	return map;
}

void
IOMemoryMap::free(void)
{
	{
		held lock;

		for (size_t i = 0; i < mappings.size(); i++) {
			if (mappings[i] == this) {
				mappings.erase(mappings.begin() + (long) i);
				break;
			}
		}
	}
	memory->release();
	OSObject::free();
}

IOBufferMemoryDescriptor *
IOBufferMemoryDescriptor::inTaskWithOptions(task_t task, IOOptionBits options, vm_size_t size, vm_offset_t)
{
	IOBufferMemoryDescriptor * memory;
	void * bytes = NULL;

	{
		held lock;

		if (size == 0 || size > fake_memory_left) {
			return NULL;
		}
		fake_memory_left -= size;
	}
	if (posix_memalign(&bytes, PAGE_SIZE, round_page(size)) != 0) {
		fake_panic("the test has no memory");
	}
	memset(bytes, 0, round_page(size));
	memory = new IOBufferMemoryDescriptor();
	memory->bytes = (uint8_t *) bytes;
	memory->length = memory->capacity = size;
	memory->options = options;
	memory->task = task;
	memory->writable = memory->own = true;
	return memory;
}

struct physical_range {
	uint8_t *       bytes;
	uint64_t        size;
};
static std::map<uint64_t, struct physical_range> physical_ranges;
uint64_t fake_low_memory;

void
fake_physical(uint64_t address, void * bytes, uint64_t size)
{
	held lock;

	physical_ranges[address] = physical_range { (uint8_t *) bytes, size };
}

uint8_t *
fake_at_physical(uint64_t address, uint64_t size)
{
	held lock;
	std::map<uint64_t, struct physical_range>::iterator at = physical_ranges.upper_bound(address);

	if (at == physical_ranges.begin()) {
		return NULL;
	}
	--at;
	const uint64_t into = address - at->first;
	return into <= at->second.size && size <= at->second.size - into ? at->second.bytes + into : NULL;
}

IOBufferMemoryDescriptor *
IOBufferMemoryDescriptor::inTaskWithPhysicalMask(task_t task, IOOptionBits options, mach_vm_size_t size, uint64_t mask)
{
	static uint64_t next = 0xa0000000ull;
	IOBufferMemoryDescriptor * memory;

	if (mask >> 32 != 0) {
		return inTaskWithOptions(task, options, (vm_size_t) size);
	}
	if (size > fake_low_memory || (memory = inTaskWithOptions(task, options, (vm_size_t) size)) == NULL) {
		return NULL;
	}
	fake_low_memory -= size;
	memory->physical = next;
	next += round_page_64(size) + PAGE_SIZE;
	fake_physical(memory->physical, memory->bytes, size);
	return memory;
}

IOBufferMemoryDescriptor *
IOBufferMemoryDescriptor::withOptions(IOOptionBits options, vm_size_t size, vm_offset_t alignment)
{
	return inTaskWithOptions(kernel_task, options, size, alignment);
}

IOBufferMemoryDescriptor *
IOBufferMemoryDescriptor::withCapacity(vm_size_t size, IOOptionBits direction, bool)
{
	return inTaskWithOptions(kernel_task, direction, size);
}

void
IOBufferMemoryDescriptor::setLength(vm_size_t size)
{
	if (size > capacity) {
		fake_panic("a buffer of %zu bytes said to be %zu long", (size_t) capacity, (size_t) size);
	}
	length = size;
}

bool
IOBufferMemoryDescriptor::appendBytes(const void * from, vm_size_t size)
{
	size = MIN(size, capacity - (vm_size_t) length);
	memcpy(bytes + length, from, size);
	length += size;
	return true;
}

void
IOBufferMemoryDescriptor::free(void)
{
	{
		held lock;

		fake_memory_left += capacity;
	}
	::free(bytes);
	IOMemoryDescriptor::free();
}

IOSubMemoryDescriptor *
IOSubMemoryDescriptor::withSubRange(IOMemoryDescriptor * of, IOByteCount offset, IOByteCount length, IOOptionBits options)
{
	IOSubMemoryDescriptor * memory;

	if (offset > of->length || length > of->length - offset) {
		return NULL;
	}
	memory = new IOSubMemoryDescriptor();
	memory->bytes = of->bytes + offset;
	memory->length = length;
	memory->options = options;
	memory->task = of->task;
	memory->writable = of->writable;
	memory->own = of->own;
	memory->whole = of;
	of->retain();
	return memory;
}

void
IOSubMemoryDescriptor::free(void)
{
	whole->release();
	IOMemoryDescriptor::free();
}

/* ---- services ---- */

struct fake_plane {
	const char * name;
};
static const struct fake_plane device_tree = { "IODeviceTree" };
const IORegistryPlane gIODTPlane = &device_tree;
static std::map<std::string, IORegistryEntry *> nodes;
static std::map<IORegistryEntry *, std::vector<IORegistryEntry *>> below;

bool
IORegistryEntry::init(OSDictionary * from)
{
	properties = OSDictionary::withCapacity(4);
	return from == NULL || properties->merge(from);
}

void
IORegistryEntry::free(void)
{
	OSSafeReleaseNULL(properties);
	OSObject::free();
}

bool
IORegistryEntry::setProperty(const char * key, OSObject * value)
{
	return properties->setObject(key, value);
}

bool
IORegistryEntry::setProperty(const char * key, const char * value)
{
	OSString * text = OSString::withCString(value);
	const bool set = properties->setObject(key, text);

	text->release();
	return set;
}

bool
IORegistryEntry::setProperty(const char * key, unsigned long long value, unsigned bits)
{
	OSNumber * number = OSNumber::withNumber(value, bits);
	const bool set = properties->setObject(key, number);

	number->release();
	return set;
}

bool
IORegistryEntry::setProperty(const char * key, void * bytes, unsigned length)
{
	OSData * data = OSData::withBytes(bytes, length);
	const bool set = properties->setObject(key, data);

	data->release();
	return set;
}

bool
IORegistryEntry::attachToParent(IORegistryEntry * parent, IORegistryPlane)
{
	held lock;

	retain();
	below[parent].push_back(this);
	return true;
}

IORegistryEntry *
IORegistryEntry::fromPath(const char * path, IORegistryPlane)
{
	held lock;
	std::map<std::string, IORegistryEntry *>::iterator at = nodes.find(path);

	if (at == nodes.end()) {
		return NULL;
	}
	at->second->retain();
	return at->second;
}

IORegistryEntry *
fake_node(const char * path)
{
	IORegistryEntry * node = new IORegistryEntry();

	node->init();
	nodes[path] = node;
	return node;
}

unsigned
fake_children(const char * path)
{
	return (unsigned) below[nodes[path]].size();
}

bool
IOService::attach(IOService * to)
{
	to->retain();
	provider = to;
	retain();                       /* (the registry's own: a service stays until it is detached) */
	to->clients.push_back(this);
	return true;
}

void
IOService::detach(IOService * from)
{
	if (from != provider) {
		fake_panic("a service detached from what it is not attached to");
	}
	for (size_t i = 0; i < from->clients.size(); i++) {
		if (from->clients[i] == this) {
			from->clients.erase(from->clients.begin() + (long) i);
			OSSafeReleaseNULL(provider);
			release();
			return;
		}
	}
}

void
IOService::free(void)
{
	OSSafeReleaseNULL(provider);
	IORegistryEntry::free();
}

IOService *
IOService::getResourceService(void)
{
	static IOService * resources;

	if (resources == NULL) {
		resources = new IOService();
		resources->init();
	}
	return resources;
}

IOService *
IOService::getPlatform(void)
{
	static IOService * platform;

	if (platform == NULL) {
		platform = new IOService();
		platform->init();
	}
	return platform;
}

static std::map<uint64_t, IOService *> published;

uint64_t
fake_publish(IOService * service)
{
	static uint64_t last = 0x100000200ull;
	held lock;

	published[++last] = service;
	return last;
}

void
fake_withdraw(uint64_t id)
{
	held lock;

	published.erase(id);
}

OSDictionary *
IOService::registryEntryIDMatching(uint64_t id, OSDictionary *)
{
	OSDictionary * matching = OSDictionary::withCapacity(1);
	OSNumber * number = OSNumber::withNumber(id, 64);

	matching->setObject("IORegistryEntryID", number);
	number->release();
	return matching;
}

IOService *
IOService::copyMatchingService(OSDictionary * matching)
{
	OSNumber * id = OSDynamicCast(OSNumber, matching->getObject("IORegistryEntryID"));
	held lock;
	std::map<uint64_t, IOService *>::iterator at = published.find(id != NULL ? id->unsigned64BitValue() : 0);

	if (at == published.end()) {
		return NULL;
	}
	at->second->retain();
	return at->second;
}

IOReturn
IOService::configureReport(IOReportChannelList *, uint32_t, void *, void *)
{
	return kIOReturnUnsupported;
}

IOReturn
IOService::updateReport(IOReportChannelList *, uint32_t, void *, void *)
{
	return kIOReturnUnsupported;
}

/* ---- ports ---- */

static mach_port_name_t next_name = 0x103;
static std::map<mach_port_t, int> port_rights;
std::vector<struct fake_message> fake_messages;

IOReturn
IOUserClient::clientHasPrivilege(void *, const char *)
{
	return fake_uid == 0 ? kIOReturnSuccess : kIOReturnNotPrivileged;
}

IOReturn
IOUserClient::copyObjectForPortNameInTask(task_t task, mach_port_name_t name, OSObject ** object)
{
	held lock;
	std::map<mach_port_name_t, OSObject *>::iterator at = task->ports.find(name);

	*object = at != task->ports.end() ? at->second : NULL;
	if (*object != NULL) {
		(*object)->retain();
	}
	return *object != NULL ? kIOReturnSuccess : kIOReturnIPCError;
}

IOReturn
IOUserClient::copyPortNameForObjectInTask(task_t task, OSObject * object, mach_port_name_t * name)
{
	held lock;

	*name = 0;
	if (task->id == 0) {
		return kIOReturnIPCError;
	}
	for (std::map<mach_port_name_t, OSObject *>::iterator at = task->ports.begin(); at != task->ports.end(); ++at) {
		if (at->second == object) {
			*name = at->first;
			return kIOReturnSuccess;
		}
	}
	object->retain();
	*name = next_name;
	next_name += 0x100;
	task->ports[*name] = object;
	return kIOReturnSuccess;
}

mach_port_t
fake_port(void)
{
	static mach_port_t last = 0x9000;
	held lock;

	port_rights[++last] = 1;
	return last;
}

int
fake_port_rights(mach_port_t port)
{
	held lock;

	return port_rights[port];
}

mach_port_t
ipc_port_copy_send_mqueue(mach_port_t port)
{
	held lock;

	if (port_rights[port] <= 0) {
		return ~0u;
	}
	port_rights[port]++;
	return port;
}

IOReturn
IOUserClient::releaseNotificationPort(mach_port_t port)
{
	held lock;

	if (port != MACH_PORT_NULL && --port_rights[port] < 0) {
		fake_panic("a send right given back once too often");
	}
	return kIOReturnSuccess;
}

IOReturn
IOUserClient::releaseAsyncReference64(OSAsyncReference64 reference)
{
	return releaseNotificationPort((mach_port_t) reference[0]);
}

IOReturn
IOUserClient::sendAsyncResult64(OSAsyncReference64 reference, IOReturn result, io_user_reference_t args[], UInt32 count)
{
	const mach_port_t port = (mach_port_t) reference[0];
	held lock;

	if (port_rights[port] <= 0) {
		fake_panic("a message to a port nobody holds a right to");
	}
	fake_messages.push_back(fake_message { port, result, std::vector<uint64_t>(args, args + count) });
	return kIOReturnSuccess;
}

IOReturn
IOUserClient::sendAsyncResult64WithOptions(OSAsyncReference64 reference, IOReturn result, io_user_reference_t args[], UInt32 count,
    IOOptionBits)
{
	return sendAsyncResult64(reference, result, args, count);
}

void
IOUserClient::setAsyncReference64(OSAsyncReference64 reference, mach_port_t port, mach_vm_address_t callback, io_user_reference_t refcon,
    task_t task)
{
	if (task->id == 0) {
		fake_panic("an answer made for a task that is gone");
	}
	reference[0] = port;
	reference[1] = callback;
	reference[2] = refcon;
}

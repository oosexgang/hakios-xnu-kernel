/*
 * The surfaces programs share their pictures in (drivers/iokit/MiniIOSurface*.cpp), compiled as they are over a stand-in for
 * IOKit (fakeiokit/), with the programs that call them played by the test. Any application may make these calls, so what is
 * looked for is what one could do to the kernel or to another program: a request changed while it is read, sizes that wrap,
 * memory of one program's shown to another; and that nothing is left behind by a call that was refused.
 *
 *   iosurface_test SCENARIO        one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakeiokit.h"
#include <sys/board/loader.h>
#include <sys/board/gpu.h>

/* the program that calls: of what name, for the frames of the window server's */
static const char *caller = "SpringBoard";
static void
test_selfname(char *name, int size)
{
	snprintf(name, (size_t) size, "%s", caller);
}
#define proc_selfname test_selfname

#if !defined(__aarch64__)
/* (the cache's upkeep, of which no processor but the phone's has the instructions: `__asm__ volatile (...)') */
#define __asm__
#define volatile(...)
#endif
#include "MiniIOSurface.cpp"
#include "MiniIOSurfaceUserClient.cpp"
#include "MiniIOSurfaceEvent.cpp"
#undef volatile
#undef __asm__

/* ---- what stands around the driver ---- */

extern "C" void
darwin_tl(const char * format, ...)
{
	char line[1024];
	va_list arguments;

	va_start(arguments, format);
	vsnprintf(line, sizeof(line), format, arguments);
	va_end(arguments);
	for (const char * c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
}
extern "C" uint64_t darwin_gpu_trim_all(void) { return 0; }
extern "C" { uint64_t darwin_normal_nc_lo, darwin_normal_nc_hi; }       /* (no memory is kept below 4 GB here) */
static unsigned gpu_waits;
bool MiniIOSurfaceDrawn(MiniIOSurface *, uint64_t) { gpu_waits++; return true; }

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- a program and its connection ---- */

struct program {
	task_t                          task;
	IOSurfaceRootUserClient *       client;
};
static IOService * root;

static struct program
opened(task_t task)
{
	struct program p = { task, OSTypeAlloc(IOSurfaceRootUserClient) };

	fake_current_task = task;
	if (!p.client->initWithTask(task, NULL, 0, NULL) || !p.client->attach(root) || !p.client->start(root)) {
		fake_panic("the client does not start");
	}
	return p;
}

/* it lets go of its connection, and of itself where it is the program's end */
static void
closed(struct program & p, bool ends)
{
	fake_current_task = p.task;
	p.client->clientClose();
	p.client->detach(root);
	if (ends) {
		fake_program_gone(p.task);
	}
	p.client->release();
	p.client = NULL;
	fake_current_task = kernel_task;
}

struct call {
	IOExternalMethodArguments       a;
	uint64_t                        in[16], out[16];
	uint8_t                         reply[4096];
};

/* selector SELECTOR of P's connection; the scalars and the structures as `c' has them */
static IOReturn
make(struct program & p, uint32_t selector, struct call & c)
{
	fake_current_task = p.task;
	c.a.selector = selector;
	c.a.scalarInput = c.in;
	c.a.scalarOutput = c.out;
	c.a.structureOutput = c.a.structureOutputSize != 0 ? c.reply : NULL;
	return p.client->externalMethod(selector, &c.a, NULL, NULL, NULL);
}

/* the same with REQUEST for its structure: in the message up to 4 KB, else as a descriptor of the program's memory */
static void (*on_read)(IOMemoryDescriptor *);
static unsigned descriptors_mapped;

static IOReturn
request(struct program & p, uint32_t selector, struct call & c, const std::string & bytes)
{
	IOReturn ret;

	if (bytes.size() <= 4096) {
		c.a.structureInput = bytes.data();
		c.a.structureInputSize = (uint32_t) bytes.size();
		return make(p, selector, c);
	}
	uint8_t * own = fake_program_memory(p.task, bytes.size(), true);

	memcpy(own, bytes.data(), bytes.size());
	c.a.structureInputDescriptor = IOMemoryDescriptor::withAddressRange((uint64_t) (uintptr_t) own, bytes.size(), kIODirectionOut, p.task);
	c.a.structureInputDescriptor->afterRead = on_read;
	ret = make(p, selector, c);
	descriptors_mapped += c.a.structureInputDescriptor->mapped;
	CHECK(c.a.structureInputDescriptor->prepared == 0, "the request's memory is held %d times still", c.a.structureInputDescriptor->prepared);
	CHECK(c.a.structureInputDescriptor->getRetainCount() == 1, "the request is held still");
	c.a.structureInputDescriptor->release();
	return ret;
}

static IOReturn
trap(struct program & p, uint32_t index, uint64_t a, uint64_t b = 0, uint64_t c = 0)
{
	IOService * target = NULL;
	IOExternalTrap * t;

	fake_current_task = p.task;
	t = p.client->getTargetAndTrapForIndex(&target, index);
	return t == NULL ? kIOReturnBadArgument : (target->*t->func)((void *) a, (void *) b, (void *) c, NULL, NULL, NULL);
}

static void
number(OSDictionary * props, const char * key, uint64_t value)
{
	OSNumber * n = OSNumber::withNumber(value, 64);

	props->setObject(key, n);
	n->release();
}

static OSDictionary *
picture(uint32_t width, uint32_t height)
{
	OSDictionary * props = OSDictionary::withCapacity(4);

	number(props, "IOSurfaceWidth", width);
	number(props, "IOSurfaceHeight", height);
	number(props, "IOSurfacePixelFormat", 'BGRA');
	return props;
}

/* what a program learns of a surface: Darwin 16.5's layout */
struct seen {
	IOReturn                ret;
	struct minisurf_result  is;
	struct minisurf_plane   plane;
};

static struct seen
answered(IOReturn ret, const struct call & c)
{
	struct seen s;

	memset(&s, 0, sizeof(s));
	s.ret = ret;
	if (ret == kIOReturnSuccess) {
		memcpy(&s.is, c.reply, sizeof(s.is));
		memcpy(&s.plane, c.reply + sizeof(s.is), sizeof(s.plane));
	}
	return s;
}

/* PROPS made a surface of, and let go */
static struct seen
create(struct program & p, OSDictionary * props)
{
	struct call c = {};
	const std::string bytes = fake_serialized(props);

	props->release();
	c.a.structureOutputSize = MINISURF_RESULT_MAX;
	const IOReturn ret = request(p, kSurfaceMethodCreate, c, bytes);

	return answered(ret, c);
}

static struct seen
look_up(struct program & p, uint32_t sid, uint32_t room = MINISURF_RESULT_MAX)
{
	struct call c = {};

	c.a.scalarInputCount = 1;
	c.in[0] = sid;
	c.a.structureOutputSize = room;
	const IOReturn ret = make(p, kSurfaceMethodLookup, c);

	return answered(ret, c);
}

/* a send right for surface SID of A's, given to B: its name there */
static mach_port_name_t
hand_over(struct program & a, uint32_t sid, struct program & b)
{
	struct call c = {};
	OSObject * right = NULL;
	mach_port_name_t name = 0;

	c.a.scalarInputCount = c.a.scalarOutputCount = 1;
	c.in[0] = sid;
	CHECK(make(a, kSurfaceMethodCreatePort, c) == kIOReturnSuccess, "a port for surface %u", sid);
	if (IOUserClient::copyObjectForPortNameInTask(a.task, (mach_port_name_t) c.out[0], &right) == kIOReturnSuccess) {
		IOUserClient::copyPortNameForObjectInTask(b.task, right, &name);
		right->release();
	}
	return name;
}

static struct seen
look_up_port(struct program & p, mach_port_name_t name, uint32_t room = MINISURF_RESULT_MAX)
{
	struct call c = {};

	c.a.scalarInputCount = 1;
	c.in[0] = name;
	c.a.structureOutputSize = room;
	const IOReturn ret = make(p, kSurfaceMethodLookupFromPort, c);

	return answered(ret, c);
}

/* what there is, to be compared with later */
struct left {
	int             objects, pieces;
	uint64_t        memory;
	uint32_t        surfaces;
};
static struct left
now(void)
{
	return { fake_objects, fake_pieces, fake_memory_left, gSurfaceCount };
}
#define SAME_AS(before) do { const struct left n = now(); \
	CHECK(n.objects == (before).objects, "%d objects, %d before", n.objects, (before).objects); \
	CHECK(n.pieces == (before).pieces, "%d pieces of memory, %d before", n.pieces, (before).pieces); \
	CHECK(n.memory == (before).memory, "%lld bytes of memory not given back", (long long) ((before).memory - n.memory)); \
	CHECK(n.surfaces == (before).surfaces, "%u surfaces, %u before", n.surfaces, (before).surfaces); } while (0)

/* ---- the scenarios ---- */

/* a surface made by one program and found by another, by number and by port: the same bytes; and nothing left after both */
static void
shared_picture(void)
{
	const struct left before = now();
	struct program a = opened(fake_program()), b = opened(fake_program());
	const struct seen made = create(a, picture(100, 50));

	CHECK(made.ret == kIOReturnSuccess, "made: %#x", made.ret);
	CHECK(made.is.width == 100 && made.is.height == 50 && made.is.bytesPerRow == 448 && made.is.pixelFormat == 'BGRA',
	    "%ux%u, %u a row", made.is.width, made.is.height, made.is.bytesPerRow);
	CHECK(made.is.allocSize == round_page_64(448 * 50) && made.is.planeCount == 0, "%u bytes, %u planes", made.is.allocSize, made.is.planeCount);
	CHECK(made.plane.componentCount == 4 && made.plane.componentName[0] == 4, "blue first");
	uint8_t * pixels = fake_at(a.task, made.is.base, made.is.allocSize, true);
	CHECK(pixels != NULL, "its maker cannot write it");
	pixels[made.is.allocSize - 1] = 0x5a;

	const struct seen found = look_up(b, made.is.sid);
	CHECK(found.ret == kIOReturnSuccess && fake_at(b.task, found.is.base, found.is.allocSize, true) != NULL, "found by number: %#x", found.ret);
	CHECK(((uint8_t *) (uintptr_t) found.is.base)[made.is.allocSize - 1] == 0x5a, "other bytes");
	const struct seen again = look_up_port(b, hand_over(a, made.is.sid, b));
	CHECK(again.ret == kIOReturnSuccess && again.is.sid == made.is.sid && again.is.base == ~0ull,
	    "found by port, known already: %#x, base %#llx", again.ret, (unsigned long long) again.is.base);
	CHECK(look_up(b, made.is.sid + 1).ret == kIOReturnNotFound && look_up(b, 0).ret == kIOReturnNotFound &&
	    look_up(b, 0xffffffffu).ret == kIOReturnNotFound, "a surface that is not there");

	/* Darwin 26's layout of the same */
	struct call c = {};
	c.a.scalarInputCount = 1;
	c.in[0] = made.is.sid;
	c.a.structureOutputSize = MINISURF_RESULT26_MAX;
	CHECK(make(b, kSurfaceMethodLookup, c) == kIOReturnSuccess, "looked up as Darwin 26 does");
	uint64_t wide[8];
	memcpy(wide, c.reply, sizeof(wide));
	CHECK(wide[0] == found.is.base && wide[4] == made.is.allocSize && wide[5] == 100 && wide[6] == 50 && wide[7] == 448, "Darwin 26's layout");

	closed(a, true);
	((uint8_t *) (uintptr_t) found.is.base)[0] = 1;
	CHECK(fake_at(b.task, found.is.base, found.is.allocSize, true) != NULL, "gone with its maker, while another has it");
	closed(b, true);
	SAME_AS(before);
}

/* a request longer than a message is read once: whatever its program writes there meanwhile changes nothing */
static void
scribble(IOMemoryDescriptor * memory)
{
	memset(memory->bytes, 'S', (size_t) memory->length);
}

static std::string
about(uint32_t sid, const std::string & rest)
{
	uint32_t header[VALUE_HEADER / 4] = { sid, 0, 0 };

	return std::string((const char *) header, sizeof(header)) + rest;
}

static void
request_read_once(void)
{
	const struct left before = now();
	struct program a = opened(fake_program());
	OSDictionary * props = picture(64, 64);
	OSString * note = OSString::withCString(std::string(9000, 'n').c_str());

	on_read = scribble;
	props->setObject("Note", note);
	const struct seen made = create(a, props);
	CHECK(made.ret == kIOReturnSuccess && made.is.width == 64 && made.is.height == 64, "made: %#x, %ux%u", made.ret, made.is.width, made.is.height);

	/* a key, whose terminating zero is there as it is read and not a moment later */
	const std::string key(5000, 'k');
	OSArray * pair = OSArray::withCapacity(2);
	OSString * name = OSString::withCString(key.c_str());
	struct call set = {}, copy = {}, away = {}, open = {};
	pair->setObject(note);
	pair->setObject(name);
	set.a.structureOutputSize = 4;
	CHECK(request(a, kSurfaceMethodSetValue, set, about(made.is.sid, fake_serialized(pair))) == kIOReturnSuccess, "a value set");
	copy.a.structureOutputSize = 16;
	CHECK(request(a, kSurfaceMethodCopyValue, copy, about(made.is.sid, key + '\0')) == kIOReturnNoSpace, "the value found: no room for it");
	CHECK(request(a, kSurfaceMethodRemoveValue, open, about(made.is.sid, key)) == kIOReturnBadArgument, "a key without an end");
	CHECK(request(a, kSurfaceMethodRemoveValue, away, about(made.is.sid, key + '\0')) == kIOReturnSuccess, "the value removed");
	CHECK(gSurfaceTable[made.is.sid]->values->getCount() == 0, "%u values left", gSurfaceTable[made.is.sid]->values->getCount());
	CHECK(descriptors_mapped == 0, "a request was mapped, %u times: the program can change it under the kernel", descriptors_mapped);
	pair->release();
	name->release();
	note->release();
	on_read = NULL;
	closed(a, true);
	SAME_AS(before);
}

/* requests that cannot be read, or are nothing: refused, and nothing kept */
static void
bad_requests(void)
{
	struct program a = opened(fake_program());
	const struct left before = now();
	const uint32_t selectors[] = { kSurfaceMethodCreate, kSurfaceMethodSetValue, kSurfaceMethodCopyValue, kSurfaceMethodRemoveValue,
		kSurfaceMethodSetBulkAttachments, kSurfaceMethodSetCoreVideoBridgedKeys };

	for (uint32_t selector : selectors) {
		struct call none = {}, empty = {}, nowhere = {}, huge = {}, noise = {};

		CHECK(make(a, selector, none) != kIOReturnSuccess, "%u with no structure", selector);
		empty.a.structureInputDescriptor = IOMemoryDescriptor::withAddressRange(0x4000, 0, kIODirectionOut, a.task);
		CHECK(make(a, selector, empty) == kIOReturnBadArgument, "%u with an empty one", selector);
		empty.a.structureInputDescriptor->release();
		nowhere.a.structureInputDescriptor = IOMemoryDescriptor::withAddressRange(0x4000, 8192, kIODirectionOut, a.task);
		CHECK(make(a, selector, nowhere) == kIOReturnVMError, "%u with one that is not in its memory", selector);
		nowhere.a.structureInputDescriptor->release();
		huge.a.structureInputDescriptor = IOMemoryDescriptor::withAddressRange(0x4000, (4ull << 30) + 100, kIODirectionOut, a.task);
		CHECK(make(a, selector, huge) == kIOReturnBadArgument, "%u with one of 4 GB", selector);
		huge.a.structureInputDescriptor->release();
		CHECK(request(a, selector, noise, std::string(6000, 'x')) != kIOReturnSuccess, "%u with noise", selector);
	}
	SAME_AS(before);
	closed(a, true);
}

/* a lookup the program is not told the answer of leaves it no reference, by number and by port */
static void
refused_lookup(void)
{
	struct program a = opened(fake_program()), b = opened(fake_program());
	const struct seen made = create(a, picture(32, 32));
	const mach_port_name_t port = hand_over(a, made.is.sid, b);
	const struct left before = now();

	for (int i = 0; i < 40; i++) {
		CHECK(look_up(b, made.is.sid, 16).ret == kIOReturnBadArgument, "a reply too small");
		CHECK(look_up_port(b, port, 16).ret == kIOReturnBadArgument, "a reply too small, by port");
	}
	CHECK(gSurfaceTable[made.is.sid]->holders == 2, "%u hold it: its maker and the port", gSurfaceTable[made.is.sid]->holders);
	const struct left after = now();
	CHECK(after.objects == before.objects, "%d mappings left", after.objects - before.objects);
	/* one it has already stays, whatever a later lookup does */
	CHECK(look_up(b, made.is.sid).ret == kIOReturnSuccess, "looked up");
	CHECK(look_up(b, made.is.sid, 16).ret == kIOReturnBadArgument && look_up_port(b, port, 16).ret == kIOReturnBadArgument, "and refused");
	CHECK(gSurfaceTable[made.is.sid]->holders == 3, "%u hold it", gSurfaceTable[made.is.sid]->holders);
	closed(b, true);
	closed(a, true);
	CHECK(gSurfaceCount == 0, "%u surfaces left", gSurfaceCount);
}

/* a surface around its maker's own memory: the maker has it where it was, another program a mapping, and neither may write
 * what the maker may only read */
static OSDictionary *
around(const uint8_t * memory, uint32_t width, uint32_t height)
{
	OSDictionary * props = picture(width, height);

	number(props, "IOSurfaceAddress", (uint64_t) (uintptr_t) memory);
	number(props, "IOSurfaceBytesPerRow", width * 4);
	number(props, "IOSurfaceAllocSize", width * 4 * height);
	return props;
}

static void
makers_memory(void)
{
	const struct left before = now();

	for (int writable = 0; writable < 2; writable++) {
		struct program a = opened(fake_program()), b = opened(fake_program());
		uint8_t * memory = fake_program_memory(a.task, 64 * 4 * 64, writable != 0);

		memory[5] = 0x77;
		const struct seen made = create(a, around(memory, 64, 64));
		CHECK(made.ret == kIOReturnSuccess && made.is.base == (uint64_t) (uintptr_t) memory, "%s: its maker's own address", writable ? "written" : "read");
		const struct seen found = look_up(b, made.is.sid);
		const uint8_t * there = fake_at(b.task, found.is.base, found.is.allocSize, false);

		CHECK(found.ret == kIOReturnSuccess && there != NULL, "%s: %#x, and nothing at the address it was given", writable ? "written" : "read", found.ret);
		CHECK(there == NULL || there[5] == 0x77, "other bytes");
		CHECK((fake_at(b.task, found.is.base, found.is.allocSize, true) != NULL) == (writable != 0),
		    "%s", writable ? "it cannot be written" : "another program may write what its maker may not");
		closed(b, true);
		closed(a, true);
	}
	/* memory it has not got, or not enough of */
	struct program a = opened(fake_program());
	uint8_t * memory = fake_program_memory(a.task, PAGE_SIZE, true);
	CHECK(create(a, around(memory, 128, 64)).ret == kIOReturnVMError, "more than it has");
	CHECK(create(a, around((uint8_t *) 0x10000, 16, 16)).ret == kIOReturnVMError, "what it has not");
	closed(a, true);
	SAME_AS(before);
}

/* a task's place in the kernel's memory is given to the next: the new program is not taken for the old */
static void
next_program_at_its_place(void)
{
	struct program a = opened(fake_program()), b = opened(fake_program());
	uint8_t * memory = fake_program_memory(a.task, 32 * 4 * 32, true);
	const struct seen made = create(a, around(memory, 32, 32));
	const void * place = a.task;

	CHECK(made.ret == kIOReturnSuccess && look_up_port(b, hand_over(a, made.is.sid, b)).ret == kIOReturnSuccess, "made and handed over");
	closed(a, true);
	struct program c = opened(fake_program());
	CHECK(c.task == place, "the test wants the same place");
	const struct seen found = look_up(c, made.is.sid);
	CHECK(found.ret == kIOReturnSuccess && fake_at(c.task, found.is.base, found.is.allocSize, false) != NULL,
	    "%#x: given the address the program before it had the memory at", found.ret);
	closed(c, true);
	closed(b, true);
	CHECK(gSurfaceCount == 0, "%u surfaces left", gSurfaceCount);
}

/* values with a surface: set by one, read by another, taken off by CoreVideo's keys; the seed says when they changed */
static void
values(void)
{
	const struct left before = now();
	struct program a = opened(fake_program()), b = opened(fake_program());
	const struct seen made = create(a, picture(16, 16));
	const uint32_t sid = made.is.sid;
	OSArray * pair = OSArray::withCapacity(2), * keys = OSArray::withCapacity(1);
	OSString * value = OSString::withCString("sRGB"), * key = OSString::withCString("ColorSpace");
	struct call set = {}, copy = {}, copied = {}, bridged = {}, gone = {};
	uint32_t seed = 0, header[3];

	CHECK(look_up(b, sid).ret == kIOReturnSuccess, "looked up");
	const struct minisurf_shared * sh = gSurfaceTable[sid]->shared();
	const uint32_t first = sh->valuesSeed;
	pair->setObject(value);
	pair->setObject(key);
	set.a.structureOutputSize = 4;
	CHECK(request(a, kSurfaceMethodSetValue, set, about(sid, fake_serialized(pair))) == kIOReturnSuccess, "set");
	memcpy(&seed, set.reply, 4);
	CHECK(seed == sh->valuesSeed && seed != first && (seed & 1) != 0, "the seed: %u, %u before", seed, first);
	copy.a.structureOutputSize = 256;
	CHECK(request(b, kSurfaceMethodCopyValue, copy, about(sid, std::string("ColorSpace") + '\0')) == kIOReturnSuccess, "copied");
	memcpy(header, copy.reply, sizeof(header));
	CHECK(header[1] == seed && std::string((char *) copy.reply + 12, copy.a.structureOutputSize - 12) == "S4:sRGB", "\"%.*s\"",
	    (int) copy.a.structureOutputSize - 12, (char *) copy.reply + 12);
	/* all of them, into memory of the program's */
	uint8_t * room = fake_program_memory(b.task, 8192, true);
	copied.a.structureOutputDescriptor = IOMemoryDescriptor::withAddressRange((uint64_t) (uintptr_t) room, 8192, kIODirectionIn, b.task);
	CHECK(request(b, kSurfaceMethodCopyValue, copied, about(sid, std::string(1, '\0'))) == kIOReturnSuccess, "all copied");
	CHECK(copied.a.structureOutputDescriptorSize == sh->valuesSize && memcmp(room + 12, "M1:S10:ColorSpaceS4:sRGB", 24) == 0,
	    "%u bytes, %u said", copied.a.structureOutputDescriptorSize, sh->valuesSize);
	CHECK(copied.a.structureOutputDescriptor->prepared == 0, "the reply's memory is held still");
	copied.a.structureOutputDescriptor->release();

	keys->setObject(key);
	CHECK(request(a, kSurfaceMethodSetCoreVideoBridgedKeys, bridged, about(0, fake_serialized(keys))) == kIOReturnSuccess, "CoreVideo's keys");
	CHECK(trap(b, kSurfaceTrapRemoveCoreVideoBridgedValues, sid, (uint64_t) (uintptr_t) &seed) == kIOReturnSuccess, "taken off");
	CHECK(seed == sh->valuesSeed && sh->valuesSize == 0, "the seed %u, %u bytes of values", seed, sh->valuesSize);
	gone.a.structureOutputSize = 256;
	CHECK(request(b, kSurfaceMethodCopyValue, gone, about(sid, std::string("ColorSpace") + '\0')) == kIOReturnSuccess &&
	    gone.a.structureOutputSize == 12, "a value that is not there: %u bytes", gone.a.structureOutputSize);
	/* only of a surface it has */
	struct call other = {};
	CHECK(trap(b, kSurfaceTrapRelease, sid) == kIOReturnSuccess, "let go");
	CHECK(request(b, kSurfaceMethodSetValue, other, about(sid, fake_serialized(pair))) == kIOReturnNotFound, "set on a surface it has not got");
	pair->release();
	keys->release();
	value->release();
	key->release();
	closed(b, true);
	closed(a, true);
	OSSafeReleaseNULL(gBridgedKeys);
	SAME_AS(before);
}

/* a program ends with a surface locked, used and half let go: what it had added is taken back */
static void
program_ends(void)
{
	struct program a = opened(fake_program()), b = opened(fake_program());
	const struct seen made = create(a, around(fake_program_memory(a.task, 32 * 4 * 32, true), 32, 32));
	const uint32_t sid = made.is.sid;
	uint32_t seed = 0;

	CHECK(look_up(b, sid).ret == kIOReturnSuccess, "looked up");
	MiniIOSurface * s = gSurfaceTable[sid];
	const uint32_t first = s->shared()->seed;
	CHECK(trap(b, kSurfaceTrapLock, sid, 0, (uint64_t) (uintptr_t) &seed) == kIOReturnSuccess && seed == first + 1, "locked: seed %u", seed);
	CHECK(trap(b, kSurfaceTrapLock, sid, 0) == kIOReturnSuccess && trap(b, kSurfaceTrapIncrementUseCount, sid, 1) == kIOReturnSuccess, "and used");
	CHECK(trap(b, kSurfaceTrapDecrementUseCount, sid, 0) == kIOReturnSuccess && s->useCount[0] == 0, "a use that was not its own taken back");
	CHECK(trap(b, kSurfaceTrapIncrementUseCount, sid, 2) == kIOReturnBadArgument, "a third use count");
	CHECK(s->writers == 2 && s->useCount[1] == 1 && !s->refreshSnapshot(), "%u writers, %u uses", s->writers, s->useCount[1]);
	CHECK(trap(b, kSurfaceTrapDetach, sid) == kIOReturnSuccess, "half let go");
	CHECK(trap(b, kSurfaceTrapLock, sid, 0) == kIOReturnNotFound, "locked, half let go");
	closed(b, true);
	CHECK(s->writers == 0 && s->useCount[1] == 0 && s->shared()->useCount == 0, "%u writers, %u uses after its end", s->writers, s->useCount[1]);
	CHECK(s->refreshSnapshot() && !s->refreshSnapshot(), "the copy for the GPU made once");

	/* a connection closed serves nobody */
	fake_current_task = a.task;
	a.client->clientClose();
	CHECK(look_up(a, sid).ret == kIOReturnNotOpen && trap(a, kSurfaceTrapLock, sid) == kIOReturnBadArgument, "served once closed");
	closed(a, true);
	CHECK(gSurfaceCount == 0, "%u surfaces left", gSurfaceCount);
}

/* no memory: said, and nothing kept */
static void
no_memory(void)
{
	struct program a = opened(fake_program());
	const struct left before = now();
	const uint64_t all = fake_memory_left;

	fake_memory_left = 10000;
	CHECK(create(a, picture(640, 480)).ret == kIOReturnNoMemory, "made without memory");
	fake_memory_left = all;
	SAME_AS(before);
	closed(a, true);
}

/* the memory of a big surface kept for the next of its size is not the last picture's any more */
static void
kept_memory(void)
{
	struct program a = opened(fake_program());

	for (int i = 0; i < 8; i++) {
		const struct seen made = create(a, picture(1080, 2400));
		uint8_t * pixels = (uint8_t *) (uintptr_t) made.is.base;

		CHECK(made.ret == kIOReturnSuccess, "made: %#x", made.ret);
		for (uint32_t at = 0; at < made.is.allocSize; at += 4096) {
			if (pixels[at] != 0 || pixels[at + 4095] != 0) {
				CHECK(false, "surface %d begins with an old picture at %u", i, at);
				break;
			}
		}
		memset(pixels, 0xff, made.is.allocSize);
		CHECK(trap(a, kSurfaceTrapRelease, made.is.sid) == kIOReturnSuccess, "let go");
		if (i & 1) {
			MiniIOSurfaceClearKept();
		}
	}
	uint32_t made, freed, again;
	uint64_t making, freeing;
	MiniIOSurfaceCost(&made, &making, &freed, &freeing, &again);
	CHECK(made == 8 && freed == 8 && again == 7, "%u made, %u freed, %u of memory kept", made, freed, again);
	closed(a, true);
}

/*
 * Whatever numbers a program gives, what comes of them is held together: no more than the limits, every row the planes say
 * they have asked of holds() is in the memory there is, the last byte is the program's to write, and a refusal leaves nothing.
 */
static uint32_t
strange(unsigned * state)
{
	static const uint32_t liked[] = { 0, 1, 2, 3, 63, 64, 255, 256, 4096, 16383, 16384, 16385, 65535, 0x10000, 1u << 29, (1u << 29) + 1,
		0x7fffffff, 0x80000000, 0xfffffff0, 0xffffffff };
	*state = *state * 1103515245u + 12345u;
	const unsigned pick = *state >> 16;

	return pick % 3 == 0 ? liked[pick / 3 % (sizeof(liked) / sizeof(liked[0]))] : pick % 3 == 1 ? pick % 700 : pick * 77777u;
}

static void
strange_numbers(void)
{
	static const uint32_t formats[] = { 'BGRA', 'w30r', 'b3a8', '&BGA', '&w3r', '420v', '420f', 'x422', 'xf44', 'L008', 'RGhA', 0 };
	static const char * const keys[] = { "IOSurfaceWidth", "IOSurfaceHeight", "IOSurfaceBytesPerRow", "IOSurfaceBytesPerElement",
		"IOSurfaceElementWidth", "IOSurfaceElementHeight", "IOSurfaceOffset", "IOSurfaceAllocSize" };
	static const char * const planeKeys[] = { "IOSurfacePlaneWidth", "IOSurfacePlaneHeight", "IOSurfacePlaneBytesPerRow", "IOSurfacePlaneSize",
		"IOSurfacePlaneOffset", "IOSurfacePlaneBytesPerElement", "IOSurfacePlaneElementWidth", "IOSurfacePlaneElementHeight" };
	struct program a = opened(fake_program());

	/* (its connection's list of surfaces is made with the first) */
	CHECK(trap(a, kSurfaceTrapRelease, create(a, picture(16, 16)).is.sid) == kIOReturnSuccess, "one before");
	const struct left before = now();
	unsigned state = 20261223, taken = 0;

	for (int i = 0; i < 6000; i++) {
		OSDictionary * props = OSDictionary::withCapacity(8);

		number(props, "IOSurfacePixelFormat", formats[strange(&state) % (sizeof(formats) / sizeof(formats[0]))]);
		for (unsigned k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
			if (k < 2 || strange(&state) % 3 == 0) {
				number(props, keys[k], k < 2 && strange(&state) % 4 != 0 ? strange(&state) % 700 : strange(&state));
			}
		}
		if (strange(&state) % 3 == 0) {
			OSArray * planes = OSArray::withCapacity(4);

			for (uint32_t p = strange(&state) % 6; p > 0; p--) {
				OSDictionary * plane = OSDictionary::withCapacity(4);

				for (const char * key : planeKeys) {
					if (strange(&state) % 3 == 0) {
						number(plane, key, strange(&state) % 2 ? strange(&state) % 700 : strange(&state));
					}
				}
				planes->setObject(plane);
				plane->release();
			}
			props->setObject("IOSurfacePlaneInfo", planes);
			planes->release();
		}
		const std::string asked = fake_serialized(props);
		const struct seen made = create(a, props);

		if (made.ret != kIOReturnSuccess) {
			continue;
		}
		taken++;
		const MiniIOSurface * s = gSurfaceTable[made.is.sid];
		const uint32_t planes = made.is.planeCount ? made.is.planeCount : 1;

		CHECK(made.is.allocSize != 0 && made.is.allocSize <= MINISURF_MAX_ALLOC && made.is.width <= MINISURF_MAX_DIMENSION &&
		    made.is.height <= MINISURF_MAX_DIMENSION && planes <= MINISURF_MAX_PLANES, "past the limits: %s", asked.c_str());
		CHECK(fake_at(a.task, made.is.base, made.is.allocSize, true) != NULL, "%u bytes are not all there: %s", made.is.allocSize, asked.c_str());
		CHECK(s->memory->getLength() == (uint64_t) PAGE_SIZE + made.is.allocSize, "the memory is %llu bytes: %s",
		    (unsigned long long) s->memory->getLength(), asked.c_str());
		for (uint32_t p = 0; p < planes; p++) {
			CHECK(s->holds(s->planes[p].offset, s->planes[p].size), "plane %u, %u bytes from %u, is not in %u bytes: %s", p,
			    s->planes[p].size, s->planes[p].offset, made.is.allocSize, asked.c_str());
		}
		CHECK(trap(a, kSurfaceTrapRelease, made.is.sid) == kIOReturnSuccess, "let go");
		if (failures > 5) {
			break;
		}
	}
	CHECK(taken > 1000, "only %u of 6000 were made: the test asks nothing", taken);
	for (unsigned i = 0; i < SURFACE_KEPT; i++) {
		OSSafeReleaseNULL(gSurfaceKept[i].memory);
	}
	SAME_AS(before);
	closed(a, true);
}

/* ---- the shared events ---- */

static struct program waiter;
static mach_port_name_t waiter_port;
static IOReturn waited;

static void *
wait_for_seven(void *)
{
	IOService * target = NULL;
	IOExternalTrap * t = waiter.client->getTargetAndTrapForIndex(&target, kSurfaceTrapEventWait);

	waited = (target->*t->func)((void *) (uintptr_t) waiter_port, (void *) 7, (void *) 5000, NULL, NULL, NULL);
	return NULL;
}

static IOReturn
listen(struct program & p, uint64_t key, mach_port_t port)
{
	struct call c = {};
	OSAsyncReference64 reference = { port, 0, key };

	c.a.asyncWakePort = port;
	c.a.asyncReference = reference;
	c.a.asyncReferenceCount = 8;
	return make(p, kSurfaceMethodEventAddListener, c);
}

static IOReturn
notify(struct program & p, mach_port_name_t event, uint64_t key, uint64_t block, uint64_t value)
{
	struct call c = {};

	c.a.scalarInputCount = 5;
	c.in[0] = event;
	c.in[1] = key;
	c.in[2] = 0xe0e0;
	c.in[3] = block;
	c.in[4] = value;
	return make(p, kSurfaceMethodEventNotify, c);
}

static void
events(void)
{
	const struct left before = now();
	struct program a = opened(fake_program()), b = opened(fake_program());
	struct call made = {}, mapped = {}, wrong = {};
	OSObject * right = NULL;
	mach_port_name_t there = 0;
	pthread_t thread;

	made.a.scalarOutputCount = 4;
	CHECK(make(a, kSurfaceMethodEventCreate, made) == kIOReturnSuccess, "an event made");
	const mach_port_name_t event = (mach_port_name_t) made.out[0];
	CHECK(fake_at(a.task, made.out[1], 8, false) != NULL && fake_at(a.task, made.out[1], 8, true) == NULL, "its value is there to be read, and not written");
	IOUserClient::copyObjectForPortNameInTask(a.task, event, &right);
	IOUserClient::copyPortNameForObjectInTask(b.task, right, &there);
	right->release();
	mapped.a.scalarInputCount = 1;
	mapped.a.scalarOutputCount = 4;
	mapped.in[0] = there;
	CHECK(make(b, kSurfaceMethodEventMap, mapped) == kIOReturnSuccess, "mapped by another");
	const volatile uint64_t * value = (const volatile uint64_t *) fake_at(b.task, mapped.out[1], 8, false);
	CHECK(value != NULL && *value == 0, "its value there");
	/* an event is no surface, and a surface no event */
	CHECK(look_up_port(b, there).ret == kIOReturnBadArgument, "a surface looked up from an event");
	const struct seen surface = create(a, picture(16, 16));
	CHECK(trap(b, kSurfaceTrapEventSignal, hand_over(a, surface.is.sid, b), 1) == kIOReturnBadArgument, "a surface signalled");
	wrong.a.scalarInputCount = 1;
	wrong.a.scalarOutputCount = 3;
	wrong.in[0] = there;
	CHECK(make(b, kSurfaceMethodEventMap, wrong) == kIOReturnBadArgument, "mapped with nowhere to say where");

	/* waited for, by a thread */
	waiter = b;
	waiter_port = there;
	pthread_create(&thread, NULL, wait_for_seven, NULL);
	usleep(20000);
	CHECK(trap(a, kSurfaceTrapEventSignal, event, 3) == kIOReturnSuccess, "signalled, not yet far enough");
	usleep(20000);
	CHECK(trap(a, kSurfaceTrapEventSignal, event, 7) == kIOReturnSuccess, "signalled");
	pthread_join(thread, NULL);
	CHECK(waited == kIOReturnSuccess && *value == 7, "waited: %#x, the value %llu", waited, (unsigned long long) *value);
	CHECK(trap(b, kSurfaceTrapEventWait, there, 8, 10) == kIOReturnTimeout, "a wait for what does not come");

	/* listeners: told once their value is there, each through a right of its own */
	const mach_port_t port = fake_port(), second = fake_port();
	CHECK(listen(b, 0, port) == kIOReturnBadArgument && notify(b, there, 0x111, 1, 9) == kIOReturnNotFound, "no listener");
	CHECK(listen(b, 0x111, port) == kIOReturnSuccess, "a listener");
	CHECK(notify(b, there, 0x111, 0xb1, 9) == kIOReturnSuccess && notify(b, there, 0x111, 0xb2, 7) == kIOReturnSuccess, "two asked for");
	CHECK(fake_messages.size() == 1 && fake_messages[0].args[0] == 0xb2 && fake_messages[0].args[1] == 0xe0e0 && fake_messages[0].args[2] == 7,
	    "the one that was reached already: %zu told", fake_messages.size());
	CHECK(listen(b, 0x111, second) == kIOReturnSuccess && fake_port_rights(port) == 1, "replaced, with one still to be told: %d rights", fake_port_rights(port));
	CHECK(trap(a, kSurfaceTrapEventSignal, event, 9) == kIOReturnSuccess, "signalled");
	CHECK(fake_messages.size() == 2 && fake_messages[1].args[0] == 0xb1 && fake_messages[1].port == port, "the other told, where it had asked");
	CHECK(fake_port_rights(port) == 0 && fake_port_rights(second) == 1, "%d and %d rights left", fake_port_rights(port), fake_port_rights(second));
	/* more waits than there are places: refused, and all given back at the program's end */
	unsigned asked = 0;
	while (asked < 2 * MINI_EVENT_WAITS && notify(b, there, 0x111, asked, 1000) == kIOReturnSuccess) {
		asked++;
	}
	CHECK(asked == MINI_EVENT_WAITS && fake_port_rights(second) == 1 + MINI_EVENT_WAITS, "%u waits, %d rights", asked, fake_port_rights(second));
	closed(b, true);
	CHECK(fake_port_rights(second) == 0, "%d rights to a port of a program that is gone", fake_port_rights(second));
	CHECK(trap(a, kSurfaceTrapEventSignal, event, 1000) == kIOReturnSuccess && fake_messages.size() == 2, "nobody left to tell");
	closed(a, true);
	SAME_AS(before);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "shared_picture", shared_picture }, { "request_read_once", request_read_once }, { "bad_requests", bad_requests },
		{ "refused_lookup", refused_lookup }, { "makers_memory", makers_memory }, { "next_program_at_its_place", next_program_at_its_place },
		{ "values", values }, { "program_ends", program_ends }, { "no_memory", no_memory }, { "kept_memory", kept_memory },
		{ "strange_numbers", strange_numbers }, { "events", events },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	MiniIOSurfaceStart(IOService::getResourceService());
	root = IOService::getResourceService()->clients.at(0);
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}

/*
 * The virtual HID devices programs make (iokit/Kernel/MiniIOHIDResource.cpp), compiled as it is over the stand-in for IOKit
 * (fakeiokit/): what a program says of its device and each of its reports reach the queue behind it (bsd/dev/board/input/hid.c,
 * played here), whole and once; a request that cannot be read is refused; and nothing is left behind.
 *
 *   hid_resource_test SCENARIO     one scenario a process
 */
#include "fakeiokit.h"
#include <sys/board/hid.h>
#include <sys/board/loader.h>

#include "MiniIOHIDResource.cpp"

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

struct posted {
	uint32_t        type, device;
	uint64_t        time;
	std::string     data;
};
static std::vector<struct posted> posts;

extern "C" void
darwin_hid_post(uint32_t type, uint32_t device, uint64_t time, const void * data, uint32_t length)
{
	posts.push_back(posted { type, device, time, std::string(length != 0 ? (const char *) data : "", length) });
}

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static IOService * root;
static task_t program;

static IOHIDResourceDeviceUserClient *
opened(void)
{
	IOHIDResourceDeviceUserClient * client = OSTypeAlloc(IOHIDResourceDeviceUserClient);

	if (!client->initWithTask(program, NULL, 0) || !client->attach(root) || !client->start(root)) {
		fake_panic("the client does not start");
	}
	return client;
}

static void
closed(IOHIDResourceDeviceUserClient * client)
{
	client->clientClose();
	client->detach(root);
	client->release();
}

/* the call SELECTOR with BYTES, in the message up to 4 KB, else in the program's memory (SAID bytes of it, if not 0) */
static IOReturn
call(IOHIDResourceDeviceUserClient * client, uint32_t selector, const std::string & bytes, uint64_t time = 0, uint64_t said = 0)
{
	IOExternalMethodArguments a = {};
	IOReturn ret;

	a.scalarInput = &time;
	a.scalarInputCount = 1;
	if (bytes.size() <= 4096 && said == 0) {
		a.structureInput = bytes.data();
		a.structureInputSize = (uint32_t) bytes.size();
		return client->externalMethod(selector, &a, NULL, NULL, NULL);
	}
	uint8_t * own = fake_program_memory(program, bytes.size(), true);

	memcpy(own, bytes.data(), bytes.size());
	if (said >> 32 != 0) {
		/* (it does have as much there, for all the driver can tell) */
		program->ranges.push_back(fake_range { own, round_page_64(said), true });
	}
	a.structureInputDescriptor = IOMemoryDescriptor::withAddressRange((uint64_t) (uintptr_t) own, said != 0 ? said : bytes.size(), kIODirectionOut, program);
	ret = client->externalMethod(selector, &a, NULL, NULL, NULL);
	CHECK(a.structureInputDescriptor->prepared == 0 && a.structureInputDescriptor->getRetainCount() == 1, "the request's memory is held still");
	a.structureInputDescriptor->release();
	if (said >> 32 != 0) {
		program->ranges.pop_back();
	}
	return ret;
}

static std::string
keyboard(size_t descriptor)
{
	OSDictionary * all = OSDictionary::withCapacity(2);
	OSString * name = OSString::withCString("a keyboard");
	OSData * reports = new OSData(std::string(descriptor, '\5').data(), descriptor);

	all->setObject("Product", name);
	all->setObject("ReportDescriptor", reports);
	const std::string text = fake_serialized(all);
	name->release();
	reports->release();
	all->release();
	return text;
}

/* a device made, its reports, and its end: each told to the reader once, in order, whichever way it was sent */
static void
a_device(void)
{
	const int objects = fake_objects, pieces = fake_pieces;

	for (size_t size : { (size_t) 60, (size_t) 9000 }) {            /* (in the message; in the program's memory) */
		IOHIDResourceDeviceUserClient * client = opened();
		const std::string made = keyboard(size), report(size, '\x21');

		posts.clear();
		CHECK(call(client, kMethodHandleReport, report) == kIOReturnNotReady && posts.empty(), "a report of no device");
		CHECK(client->getService() == root, "its service, before there is a device");
		CHECK(call(client, kMethodCreate, made) == kIOReturnSuccess, "made");
		CHECK(posts.size() == 1 && posts[0].type == DARWIN_HID_ADD && posts[0].data == made + '\0', "its properties, and a zero for a C string's end");
		CHECK(OSDynamicCast(IOHIDUserDevice, client->getService()) != NULL && client->getService()->getProperty("Product") != NULL, "in the registry");
		CHECK(call(client, kMethodCreate, made) == kIOReturnBusy && posts.size() == 1, "a second of one connection's");
		CHECK(call(client, kMethodHandleReport, report, 1234) == kIOReturnSuccess, "a report");
		CHECK(posts.size() == 2 && posts[1].type == DARWIN_HID_REPORT && posts[1].data == report && posts[1].time == 1234 &&
		    posts[1].device == posts[0].device, "%zu bytes of report, at %llu", posts[1].data.size(), (unsigned long long) posts[1].time);
		if (size == 60) {
			CHECK(call(client, kMethodTerminate, "") == kIOReturnSuccess && posts.size() == 3, "taken away");
		}
		closed(client);
		CHECK(posts.size() == 3 && posts[2].type == DARWIN_HID_REMOVE && posts[2].device == posts[0].device, "gone, said %zu times", posts.size() - 2);
	}
	CHECK(fake_objects == objects && fake_pieces == pieces, "%d objects and %d pieces of memory left", fake_objects - objects, fake_pieces - pieces);
}

/* a size that is a small one in 32 bits, memory that is not there, a report of nothing or of too much, no dictionary: refused */
static void
refused(void)
{
	IOHIDResourceDeviceUserClient * client = opened();
	const int objects = fake_objects, pieces = fake_pieces;
	const std::string made = keyboard(5000);

	CHECK(call(client, kMethodCreate, made, 0, (4ull << 30) + 100) == kIOReturnBadArgument, "properties of 4 GB and 100 bytes");
	CHECK(call(client, kMethodCreate, made, 0, 60000) == kIOReturnBadArgument, "more than the program has there");
	CHECK(call(client, kMethodCreate, made, 0, 64 * 1024 + 1) == kIOReturnBadArgument, "more than 64 KB");
	CHECK(call(client, kMethodCreate, "") == kIOReturnBadArgument, "no properties");
	CHECK(call(client, kMethodCreate, std::string(5000, 'x')) == kIOReturnBadArgument && call(client, kMethodCreate, "A0:") == kIOReturnBadArgument,
	    "properties that are none");
	CHECK(posts.empty() && fake_objects == objects && fake_pieces == pieces, "%zu told, %d objects and %d pieces of memory left", posts.size(),
	    fake_objects - objects, fake_pieces - pieces);
	CHECK(call(client, kMethodCreate, made) == kIOReturnSuccess && posts.size() == 1, "and one that is right, after them");
	CHECK(call(client, kMethodHandleReport, made, 0, (4ull << 30) + 100) == kIOReturnBadArgument && posts.size() == 1, "a report of 4 GB and 100 bytes");
	CHECK(call(client, 77, "") == kIOReturnUnsupported, "a method there is not");
	closed(client);
}

/* calls are one at a time, which IOUserClient sees to if it is told */
static void
one_at_a_time(void)
{
	IOHIDResourceDeviceUserClient * client = opened();

	for (const char * key : { kIOUserClientDefaultLockingKey, kIOUserClientDefaultLockingSetPropertiesKey,
	    kIOUserClientDefaultLockingSingleThreadExternalMethodKey }) {
		CHECK(client->getProperty(key) == kOSBooleanTrue, "%s", key);
	}
	/* and the page of requests there never are: empty, the same for whoever maps it again */
	IOMemoryDescriptor * page = NULL, * again = NULL;
	IOOptionBits options = 1;
	CHECK(client->clientMemoryForType(0, &options, &page) == kIOReturnSuccess && client->clientMemoryForType(0, &options, &again) == kIOReturnSuccess &&
	    page == again && options == 0, "the queue's page");
	const uint32_t * queue = (const uint32_t *) (const void *) page->bytes;
	CHECK(queue[0] == QUEUE_BYTES - QUEUE_HEADER - QUEUE_APPENDIX && queue[1] == 0 && queue[2] == 0, "%u bytes, %u to %u", queue[0], queue[1], queue[2]);
	CHECK(client->clientMemoryForType(1, &options, &page) == kIOReturnUnsupported, "another page");
	page->release();
	again->release();
	const mach_port_t port = fake_port();
	CHECK(client->registerNotificationPort(port, 0, 0) == kIOReturnSuccess && fake_port_rights(port) == 0, "the port to be told at, given back");
	closed(client);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "a_device", a_device }, { "refused", refused }, { "one_at_a_time", one_at_a_time },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	MiniIOHIDResourceStart();
	root = IOService::getResourceService()->clients.at(0);
	program = fake_program();
	fake_current_task = program;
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

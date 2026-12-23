/*
 * The service the drivers' reports are read through (drivers/iokit/MiniIOReport.cpp), compiled as it is over the stand-in for
 * IOKit (fakeiokit/), with the drivers and the program that reads them (libIOReport's calls) played by the test.
 *
 *   ioreport_test SCENARIO         one scenario a process
 */
#include "fakeiokit.h"
#include <sys/board/loader.h>

#include "MiniIOReport.cpp"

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

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* a driver with as many channels as it is asked for: each one element, whose values count from VALUE on */
class Reporter : public IOService
{
public:
	uint64_t        id;
	int64_t         value;
	int             enabled, elements;      /* (elements: what it says a channel has) */

	IOReturn
	configureReport(IOReportChannelList * list, uint32_t action, void * result, void *) override
	{
		if (action == kIOReportGetDimensions) {
			*(int *) result += (int) list->nchannels * elements;
		} else {
			enabled += action == kIOReportEnable ? 1 : -1;
		}
		return kIOReturnSuccess;
	}
	IOReturn
	updateReport(IOReportChannelList * list, uint32_t, void * result, void * destination) override
	{
		for (uint32_t i = 0; i < list->nchannels; i++) {
			IOReportElement e = {};

			e.provider_id = id;
			e.channel_id = list->channels[i].channel_id;
			e.channel_type = list->channels[i].channel_type;
			e.values.v[0] = (uint64_t) value;
			e.values.v[1] = (uint64_t) value + 100;
			((IOBufferMemoryDescriptor *) destination)->appendBytes(&e, sizeof(e));
			(*(int *) result)++;
		}
		return kIOReturnSuccess;
	}
};

static Reporter *
reporter(int64_t value)
{
	Reporter * r = new Reporter();

	r->init();
	r->value = value;
	r->elements = 1;
	r->id = fake_publish(r);
	return r;
}

static IOService * root;
static task_t program;

static IOReportUserClient *
opened(void)
{
	IOReportUserClient * client = OSTypeAlloc(IOReportUserClient);

	if (!client->initWithTask(program, NULL, 0) || !client->attach(root) || !client->start(root)) {
		fake_panic("the client does not start");
	}
	return client;
}

static void
closed(IOReportUserClient * client)
{
	client->clientClose();
	client->detach(root);
	client->release();
}

/* the channels asked for, as libIOReport writes them */
struct interests {
	std::vector<uint64_t> words;

	void
	add(uint64_t driver, uint64_t channel, uint8_t format)
	{
		IOReportChannelType type = {};
		uint64_t packed;

		type.report_format = format;
		type.nelements = 1;
		memcpy(&packed, &type, sizeof(packed));
		words.insert(words.end(), { driver, channel, packed });
	}
};

static IOReturn
subscribe(IOReportUserClient * client, const struct interests & wanted, uint64_t * token, uint32_t count = 0)
{
	std::vector<uint64_t> all(1, count != 0 ? count : wanted.words.size() / 3);
	IOExternalMethodArguments a = {};
	IOReturn ret;

	all.insert(all.end(), wanted.words.begin(), wanted.words.end());
	a.scalarOutput = token;
	a.scalarOutputCount = 1;
	const size_t size = all.size() * 8;
	if (size <= 4096) {
		a.structureInput = all.data();
		a.structureInputSize = (uint32_t) size;
		return client->externalMethod(kMiniReportConfigureInterests, &a, NULL, NULL, NULL);
	}
	uint8_t * own = fake_program_memory(program, size, true);
	memcpy(own, all.data(), size);
	a.structureInputDescriptor = IOMemoryDescriptor::withAddressRange((uint64_t) (uintptr_t) own, size, kIODirectionOut, program);
	ret = client->externalMethod(kMiniReportConfigureInterests, &a, NULL, NULL, NULL);
	CHECK(a.structureInputDescriptor->prepared == 0, "the request's memory is held still");
	a.structureInputDescriptor->release();
	return ret;
}

static IOReturn
update(IOReportUserClient * client, uint64_t token, uint64_t tag = 0)
{
	const uint64_t in[2] = { token, tag };
	IOExternalMethodArguments a = {};

	a.scalarInput = in;
	a.scalarInputCount = tag != 0 ? 2 : 1;
	return client->externalMethod(tag != 0 ? kMiniReportUpdateWithDeltas : kMiniReportUpdate, &a, NULL, NULL, NULL);
}

/* the buffer of a subscription, as its program maps it (given back by the caller) */
static IOMemoryDescriptor *
buffer(IOReportUserClient * client, uint64_t token)
{
	IOMemoryDescriptor * memory = NULL;
	IOOptionBits options = 0;

	if (client->clientMemoryForType((UInt32) token, &options, &memory) != kIOReturnSuccess) {
		return NULL;
	}
	CHECK(options == kIOMapReadOnly, "the buffer may be written");
	return memory;
}

/* two drivers' channels mixed in one subscription: every one there, by its driver and number; the drivers let go at the end */
static void
two_drivers(void)
{
	Reporter * a = reporter(5), * b = reporter(1000);
	const int objects = fake_objects, pieces = fake_pieces;
	IOReportUserClient * client = opened();
	struct interests wanted;
	uint64_t token = 0;

	for (uint64_t i = 0; i < 6; i++) {
		wanted.add(i % 2 ? b->id : a->id, i, kIOReportFormatSimple);
	}
	CHECK(update(client, 1) == kIOReturnBadArgument && buffer(client, 1) == NULL && buffer(client, 0) == NULL, "a subscription there is not");
	CHECK(subscribe(client, wanted, &token) == kIOReturnSuccess && token != 0, "subscribed");
	CHECK(a->enabled == 1 && b->enabled == 1, "told to count, once each: %d, %d", a->enabled, b->enabled);
	IOMemoryDescriptor * memory = buffer(client, token);
	const IOReportElement * e = (const IOReportElement *) (void *) memory->bytes;
	CHECK(memory->getLength() == 6 * sizeof(*e) && update(client, token) == kIOReturnSuccess, "%llu bytes", (unsigned long long) memory->getLength());
	unsigned seen = 0;
	for (int i = 0; i < 6; i++) {
		CHECK(e[i].provider_id == (e[i].channel_id % 2 ? b->id : a->id) && e[i].values.v[0] == (e[i].channel_id % 2 ? 1000u : 5u), "element %d", i);
		seen |= 1u << e[i].channel_id;
	}
	CHECK(seen == 0x3f, "channels %#x", seen);
	/* its program has the buffer mapped still when the subscription goes */
	closed(client);
	CHECK(a->enabled == 0 && b->enabled == 0 && a->getRetainCount() == 1, "counting still: %d, %d", a->enabled, b->enabled);
	CHECK(e[0].provider_id != 0, "the buffer is gone");
	memory->release();
	CHECK(fake_objects == objects && fake_pieces == pieces, "%d objects, %d pieces of memory left", fake_objects - objects, fake_pieces - pieces);
}

/* what changed since the last time, for each who asks, and nothing made up where a value went back or was not there */
static void
changes(void)
{
	Reporter * a = reporter(50);
	IOReportUserClient * client = opened();
	struct interests wanted;
	uint64_t token = 0;

	wanted.add(a->id, 1, kIOReportFormatSimple);
	wanted.add(a->id, 2, kIOReportFormatSimpleArray);
	wanted.add(a->id, 3, kIOReportFormatState);
	CHECK(subscribe(client, wanted, &token) == kIOReturnSuccess, "subscribed");
	IOMemoryDescriptor * memory = buffer(client, token);
	const IOReportElement * e = (const IOReportElement *) (void *) memory->bytes;
#define VALUES(first, second, third, fourth, what) CHECK((int64_t) e[0].values.v[0] == (first) && (int64_t) e[0].values.v[1] == (second) && \
	(int64_t) e[1].values.v[1] == (third) && (int64_t) e[2].values.v[0] == (fourth), what ": %lld %lld %lld %lld", (long long) e[0].values.v[0], \
	(long long) e[0].values.v[1], (long long) e[1].values.v[1], (long long) e[2].values.v[0])
	CHECK(update(client, token, 'A') == kIOReturnSuccess, "updated");
	VALUES(50, 150, 150, 50, "the first time, all of it");
	a->value = 57;
	update(client, token, 'A');
	VALUES(7, 157, 7, 57, "what a simple one changed by, a state as it is");
	update(client, token, 'B');
	VALUES(57, 157, 157, 57, "another's first time");
	update(client, token);
	VALUES(57, 157, 157, 57, "without changes");
	a->value = 60;
	update(client, token, 'B');
	VALUES(3, 160, 3, 60, "since the last with this mark");
	a->value = 2;
	update(client, token, 'A');
	VALUES(2, 102, 102, 2, "gone back: the newest");
	a->value = kIOReportInvalidIntValue;
	update(client, token, 'A');
	CHECK((int64_t) e[0].values.v[0] == kIOReportInvalidIntValue, "none now: %lld", (long long) e[0].values.v[0]);
	a->value = 8;
	update(client, token, 'A');
	CHECK((int64_t) e[0].values.v[0] == 8, "there again: %lld", (long long) e[0].values.v[0]);
	/* more marks than are kept: the oldest is forgotten, and none of the kept memory with it */
	for (uint64_t mark = 100; mark < 130; mark++) {
		CHECK(update(client, token, mark) == kIOReturnSuccess && e[0].values.v[0] == 8, "mark %llu", (unsigned long long) mark);
	}
	memory->release();
	closed(client);
	CHECK(fake_pieces == 1, "%d pieces of memory left", fake_pieces - 1);
}

/* requests past 4 KB, which come as memory of the program's; more channels than are said; drivers that are not there */
static void
requests(void)
{
	Reporter * a = reporter(1), * liar = reporter(1);
	const int objects = fake_objects;
	IOReportUserClient * client = opened();
	const int pieces = fake_pieces;
	struct interests many, none, crowd, lies;
	uint64_t token = 0;

	for (uint64_t i = 0; i < 5000; i++) {
		many.add(a->id, i, kIOReportFormatSimple);
		crowd.add(0x700000000ull + i, i, kIOReportFormatSimple);
	}
	CHECK(subscribe(client, many, &token) == kIOReturnSuccess && update(client, token) == kIOReturnSuccess, "5000 channels");
	IOMemoryDescriptor * memory = buffer(client, token);
	CHECK(memory->getLength() == 5000 * sizeof(IOReportElement) && ((IOReportElement *) (void *) memory->bytes)[4999].channel_id == 4999, "all there");
	memory->release();
	const int one = fake_pieces;

	none.add(0x700000000ull, 1, kIOReportFormatSimple);
	CHECK(subscribe(client, none, &token) == kIOReturnBadArgument && token == 0, "a driver that is not there");
	CHECK(subscribe(client, crowd, &token) == kIOReturnBadArgument, "5000 of them");
	CHECK(subscribe(client, none, &token, 2) == kIOReturnBadArgument && subscribe(client, none, &token, 0x10000001) == kIOReturnBadArgument,
	    "more channels said than sent");
	lies.add(liar->id, 1, kIOReportFormatSimple);
	liar->elements = -5;
	CHECK(subscribe(client, lies, &token) == kIOReturnBadArgument, "less than no elements");
	liar->elements = REPORT_MAX_ELEMENTS + 1;
	CHECK(subscribe(client, lies, &token) == kIOReturnBadArgument && liar->enabled == 0, "too many");
	CHECK(fake_pieces == one, "%d pieces of memory left by what was refused", fake_pieces - one);

	/* a driver that writes less than it said: the rest is empty; and no more subscriptions than there are places */
	liar->elements = 3;
	unsigned taken = 1;
	while (taken < 100 && subscribe(client, lies, &token) == kIOReturnSuccess) {
		taken++;
	}
	CHECK(taken == REPORT_SUBSCRIPTIONS, "%u subscriptions", taken);
	memory = buffer(client, 2);
	memset(memory->bytes, 0xff, (size_t) memory->getLength());
	CHECK(update(client, 2) == kIOReturnSuccess, "updated");
	const IOReportElement * e = (const IOReportElement *) (void *) memory->bytes;
	CHECK(e[0].provider_id == liar->id && e[1].provider_id == 0 && e[2].channel_id == 0, "one written, two empty");
	memory->release();
	client->clientClose();
	CHECK(fake_pieces == pieces && liar->enabled == 0, "%d pieces of memory left", fake_pieces - pieces);
	closed(client);
	CHECK(fake_objects == objects, "%d objects left", fake_objects - objects);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "two_drivers", two_drivers }, { "changes", changes }, { "requests", requests },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	fake_alloc(1);                  /* (so that "none left" is not 0: a count that was never kept would be that too) */
	MiniIOReportStart();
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

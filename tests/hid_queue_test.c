/*
 * The queue between the HID devices programs make (iokit/Kernel/MiniIOHIDResource.cpp) and their reader in
 * backboardd (bsd/dev/board/input/hid.c, /dev/darwin-hid), run as a host program: records reach the reader whole, in order
 * and padded to 8; nothing is kept while nobody reads; a reader that opens the node is told first of the devices
 * there are, with their properties; a full queue drops reports before it drops a device's coming or going; and a
 * buffer too small for one record is refused, not given half of one.
 *
 *   hid_queue_test SCENARIO        one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include <stdarg.h>

#include "fakekernel.h"
#include <sys/board/hid.h>

extern char log_text[];

/* what the driver prints, kept where logged() looks */
static void
said(const char *format, ...)
{
	char line[768];
	va_list arguments;

	va_start(arguments, format);
	vsnprintf(line, sizeof(line), format, arguments);
	va_end(arguments);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
}

/* (log.h's say() is a printf of the kernel's, whose format attribute names the kernel's printf, not this one) */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wignored-attributes"
#pragma GCC diagnostic ignored "-Wformat"
#define printf said
#include "board/hid.c"
#undef printf
#pragma GCC diagnostic pop

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define NODE            "darwin-hid"
#define HEADER          sizeof(struct darwin_hid_record)

/* one read of up to SIZE bytes into BUFFER: its errno, and how many bytes came in *done */
static int
take(void *buffer, size_t size, size_t *done)
{
	*done = 0;
	return fake_dev_pread(NODE, buffer, size, 0, done);
}

/* the record at P of a read, and where the next one starts */
static const struct darwin_hid_record *
record_at(const uint8_t *p, const uint8_t **next)
{
	const struct darwin_hid_record *r = (const struct darwin_hid_record *)(const void *)p;

	*next = p + HEADER + ((r->length + 7u) & ~7u);
	return r;
}

/* ---- scenarios ------------------------------------------------------------------------------------ */

/* a device, two reports and its end reach a reader in order, each record's bytes after it, padded to 8 */
static void
in_order(void)
{
	static const char props[] = "<dict><key>Product</key><string>kbd</string></dict>";
	static const uint8_t report1[3] = { 1, 2, 3 }, report2[9] = { 9, 8, 7, 6, 5, 4, 3, 2, 1 };
	_Alignas(8) uint8_t got[1024];
	const uint8_t *p = got, *next;
	const struct darwin_hid_record *r;
	size_t done;

	darwin_hid_init();
	CHECK(!logged("cannot create the device"), "the node is made: %s", log_text);
	CHECK(fake_dev_open(NODE, FREAD) == 0, "the reader opens it");
	darwin_hid_post(DARWIN_HID_ADD, 1, 10, props, sizeof(props));
	darwin_hid_post(DARWIN_HID_REPORT, 1, 11, report1, sizeof(report1));
	darwin_hid_post(DARWIN_HID_REPORT, 1, 12, report2, sizeof(report2));
	darwin_hid_post(DARWIN_HID_REMOVE, 1, 13, NULL, 0);
	CHECK(take(got, sizeof(got), &done) == 0, "a read");
	CHECK(done == 4 * HEADER + 56 + 8 + 16 + 0, "all four records in one read, padded: %zu bytes", done);
	r = record_at(p, &next);
	CHECK(r->type == DARWIN_HID_ADD && r->device == 1 && r->time == 10 && r->length == sizeof(props) &&
	    memcmp(r + 1, props, sizeof(props)) == 0, "the device, with its properties");
	r = record_at(p = next, &next);
	CHECK(r->type == DARWIN_HID_REPORT && r->time == 11 && r->length == 3 && memcmp(r + 1, report1, 3) == 0, "the first report");
	r = record_at(p = next, &next);
	CHECK(r->type == DARWIN_HID_REPORT && r->time == 12 && r->length == 9 && memcmp(r + 1, report2, 9) == 0, "the second");
	r = record_at(p = next, &next);
	CHECK(r->type == DARWIN_HID_REMOVE && r->device == 1 && r->length == 0, "its end");
	CHECK(next == got + done, "and nothing after it");
}

/* a read takes only whole records: what does not fit waits for the next; a buffer too small for one is refused */
static void
whole_records(void)
{
	static const uint8_t report[16] = { 0 };
	_Alignas(8) uint8_t got[256];
	size_t done;

	darwin_hid_init();
	CHECK(fake_dev_open(NODE, FREAD) == 0, "the reader opens it");
	darwin_hid_post(DARWIN_HID_REPORT, 2, 1, report, sizeof(report));
	darwin_hid_post(DARWIN_HID_REPORT, 2, 2, report, sizeof(report));
	CHECK(take(got, HEADER + 16 + 8, &done) == 0 && done == HEADER + 16, "one record and a half's room: one record, %zu", done);
	CHECK(take(got, HEADER, &done) == EMSGSIZE && done == 0, "room for less than one: refused, nothing taken");
	CHECK(take(got, sizeof(got), &done) == 0 && done == HEADER + 16 &&
	    ((struct darwin_hid_record *)(void *)got)->time == 2, "the second is still there, whole");
}

/* while nobody reads, nothing is queued; a reader that opens the node is told of the devices there are first */
static void
nobody_reads(void)
{
	static const char kbd[] = "keyboard", pad[] = "game controller";
	static const uint8_t report[4] = { 1, 1, 1, 1 };
	_Alignas(8) uint8_t got[1024];
	const uint8_t *next;
	const struct darwin_hid_record *r;
	size_t done;

	darwin_hid_init();
	darwin_hid_post(DARWIN_HID_ADD, 1, 1, kbd, sizeof(kbd));
	darwin_hid_post(DARWIN_HID_ADD, 2, 2, pad, sizeof(pad));
	darwin_hid_post(DARWIN_HID_REPORT, 1, 3, report, sizeof(report));
	darwin_hid_post(DARWIN_HID_REMOVE, 1, 4, NULL, 0);
	CHECK(fake_dev_open(NODE, FREAD) == 0, "the reader comes");
	CHECK(take(got, sizeof(got), &done) == 0, "a read");
	r = record_at(got, &next);
	CHECK(done == HEADER + 16, "one record: the device still there, not the report or the one gone: %zu bytes", done);
	CHECK(r->type == DARWIN_HID_ADD && r->device == 2 && r->length == sizeof(pad) && memcmp(r + 1, pad, sizeof(pad)) == 0,
	    "the game controller, with its properties");
}

/* a reader gone and another come (backboardd starting again): the queue thrown away, the devices told again */
static void
reader_again(void)
{
	static const char kbd[] = "keyboard";
	static const uint8_t report[4] = { 0 };
	_Alignas(8) uint8_t got[512];
	size_t done;

	darwin_hid_init();
	CHECK(fake_dev_open(NODE, FREAD) == 0, "the first reader");
	darwin_hid_post(DARWIN_HID_ADD, 5, 1, kbd, sizeof(kbd));
	darwin_hid_post(DARWIN_HID_REPORT, 5, 2, report, sizeof(report));
	CHECK(fake_dev_close(NODE) == 0, "it goes, two records unread");
	darwin_hid_post(DARWIN_HID_REPORT, 5, 3, report, sizeof(report));
	CHECK(fake_dev_open(NODE, FREAD) == 0, "the next reader");
	CHECK(take(got, sizeof(got), &done) == 0 && done == HEADER + 16, "one record: %zu bytes", done);
	CHECK(((struct darwin_hid_record *)(void *)got)->type == DARWIN_HID_ADD &&
	    ((struct darwin_hid_record *)(void *)got)->device == 5, "the keyboard, told again; no report of before");
}

/* a full queue: reports dropped, a device's coming or going kept at the cost of the oldest record */
static void
full_queue(void)
{
	static const uint8_t report[1] = { 0 };
	static uint8_t got[QUEUE * (HEADER + 8)];
	const uint8_t *p = got, *next;
	const struct darwin_hid_record *r = NULL;
	size_t done;

	darwin_hid_init();
	CHECK(fake_dev_open(NODE, FREAD) == 0, "the reader opens it");
	for (uint32_t i = 0; i < QUEUE + 10; i++) {
		darwin_hid_post(DARWIN_HID_REPORT, 1, i, report, sizeof(report));
	}
	CHECK(dropped == 10, "ten reports past the queue's %u dropped: %u", QUEUE, dropped);
	darwin_hid_post(DARWIN_HID_REMOVE, 1, 999, NULL, 0);
	CHECK(dropped == 11, "the device's end kept, the oldest report pushed out: %u", dropped);
	CHECK(take(got, sizeof(got), &done) == 0 && done == QUEUE * (HEADER + 8) - 8, "the whole queue: %zu bytes", done);
	CHECK(((struct darwin_hid_record *)(void *)got)->time == 1, "from the second report: %llu",
	    (unsigned long long)((struct darwin_hid_record *)(void *)got)->time);
	while (p < got + done) {
		r = record_at(p, &next);
		p = next;
	}
	CHECK(r != NULL && r->type == DARWIN_HID_REMOVE && r->time == 999, "the end last");
}

/* more devices than the table holds: those past it are not told to a reader that comes later */
static void
devices_past_the_table(void)
{
	static const char name[] = "dev";
	_Alignas(8) uint8_t got[2048];
	const uint8_t *p = got, *next;
	unsigned adds = 0;
	size_t done;

	darwin_hid_init();
	for (uint32_t d = 1; d <= DEVICES + 2; d++) {
		darwin_hid_post(DARWIN_HID_ADD, d, d, name, sizeof(name));
	}
	CHECK(fake_dev_open(NODE, FREAD) == 0, "a reader comes");
	CHECK(take(got, sizeof(got), &done) == 0, "a read");
	while (p < got + done) {
		const struct darwin_hid_record *r = record_at(p, &next);

		adds += r->type == DARWIN_HID_ADD && r->device <= DEVICES;
		p = next;
	}
	CHECK(adds == DEVICES && done == DEVICES * (HEADER + 8), "the %u the table holds: %u, %zu bytes", DEVICES, adds, done);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "in_order", in_order }, { "whole_records", whole_records }, { "nobody_reads", nobody_reads },
		{ "reader_again", reader_again }, { "full_queue", full_queue }, { "devices_past_the_table", devices_past_the_table },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}

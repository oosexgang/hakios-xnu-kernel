/*
 * The transport of an emulator's virtio devices and the network device on it (bsd/dev/board/virtio/virtio.c, virtio_net.c), against a model of the
 * registers that reads and writes the rings as the device does (fakekernel/virtio_model.h).
 *
 *   virtio_net_test SCENARIO
 */
#include "fakekernel.h"
#include "virtio_model.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)


#define ETHER_ADDR_LEN          6
struct fake_mbuf { const uint8_t *bytes; size_t length; };
errno_t
mbuf_copydata(mbuf_t packet, size_t offset, size_t length, void *out)
{
	if (offset + length > packet->length) {
		return EINVAL;
	}
	memcpy(out, packet->bytes + offset, length);
	return 0;
}

/* what reaches the interface */
static uint8_t received[2048];
static size_t received_length;
static unsigned received_count;
void darwin_net_input(const uint8_t *frame, size_t length);
void
darwin_net_input(const uint8_t *frame, size_t length)
{
	memcpy(received, frame, length);
	received_length = length;
	received_count++;
}

#pragma GCC diagnostic ignored "-Wformat"
#define DARWIN_MMIO_TEST 1
#include "board/board.c"
#undef printf
#undef say
static char kernel_said[4096];
static int
kernel_printf(const char *format, ...)
{
	va_list list;
	const size_t at = strlen(kernel_said);
	int length;

	va_start(list, format);
	length = vsnprintf(kernel_said + at, sizeof(kernel_said) - at, format, list);
	va_end(list);
	return length;
}
#define printf kernel_printf
#include "board/virtio.c"
#include "board/virtio_net.c"
#undef printf

static const struct darwin_net_link *attached;
bool darwin_net_attach(const struct darwin_net_link *link) { attached = link; return true; }

#define RECEIVE 0
#define TRANSMIT 1

/* the device: what is sent to it is kept, and given back at once unless it is slow */
static uint8_t sent[2048];
static uint32_t sent_length;
static unsigned sent_count;
static bool slow;
static void
model_notified(uint32_t queue)
{
	uint16_t first;

	while (queue == TRANSMIT && model_take(TRANSMIT, &first)) {
		const struct model_descriptor *piece = model_piece(TRANSMIT, first);

		CHECK(piece->flags == 0, "a frame to send is one piece the device reads: flags %#x", piece->flags);
		sent_length = piece->length;
		memcpy(sent, (const void *)(uintptr_t)piece->address, piece->length);
		sent_count++;
		if (!slow) {
			model_return(TRANSMIT, first, 0);
		}
	}
}

/* a frame from the world, put into the next buffer the driver has given */
static bool
arrives(const uint8_t *frame, uint32_t length)
{
	const struct model_descriptor *piece;
	uint16_t first;

	if (!model_take(RECEIVE, &first)) {
		return false;
	}
	piece = model_piece(RECEIVE, first);
	CHECK(piece->flags == 2 && piece->length >= length + 12, "a buffer to write into: flags %#x, %u bytes", piece->flags, piece->length);
	memset((void *)(uintptr_t)piece->address, 0, 12);
	memcpy((uint8_t *)(uintptr_t)piece->address + 12, frame, length);
	model_return(RECEIVE, first, length + 12);
	return true;
}

static void
start(void)
{
	board = "qemu-virt";
	boot_args = "virtio_net=1";
	model.kind = 1;
	model.features = 1u << 5 | 1u << 0 | 1u << 15;         /* an address, checksums, merged buffers */
	model.config[0] = 0x12005452;                           /* 52:54:00:12:34:56 */
	model.config[1] = 0x5634;
	darwin_virtio_net_init();
}

static bool
send(const uint8_t *bytes, size_t length)
{
	struct fake_mbuf packet = { bytes, length };

	return attached->transmit(&packet, length);
}

/* what is agreed with the device, its address, a frame each way, and the end */
static void
both_ways(void)
{
	static const uint8_t address[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
	uint8_t frame[1514];

	for (unsigned i = 0; i < sizeof(frame); i++) {
		frame[i] = (uint8_t)(i * 7);
	}
	start();
	CHECK(attached != NULL && memcmp(attached->address, address, 6) == 0, "the interface has the device's address: %s", kernel_said);
	CHECK(model.status == 15 && model.taken_features[0] == 1u << 5 && model.taken_features[1] == 1, "status %#x, features %#x %#x",
	    model.status, model.taken_features[0], model.taken_features[1]);
	CHECK(send(frame, sizeof(frame)) && sent_count == 1 && sent_length == sizeof(frame) + 12, "%u bytes sent", sent_length);
	CHECK(memcmp(sent + 12, frame, sizeof(frame)) == 0 && sent[0] == 0 && sent[1] == 0, "as it was, behind a header of nothing");
	CHECK(arrives(frame, 60) && attached->poll() == 1 && received_length == 60 && memcmp(received, frame, 60) == 0, "and one received");
	CHECK(attached->poll() == 0, "once");
	darwin_virtio_net_quiesce();
	CHECK(model.status == 0 && model.resets == 2, "reset at the end: status %#x", model.status);
	darwin_virtio_net_quiesce();
	CHECK(model.resets == 2 && model_faults == 0, "and once, %u faults", model_faults);
}

/* a thousand each way: every buffer comes round again, the rings' counts wrap (65536 of them) */
static void
round_and_round(void)
{
	uint8_t frame[64] = { 0 };
	unsigned lost = 0;

	start();
	for (uint32_t i = 0; i < 70000; i++) {
		memcpy(frame, &i, 4);
		lost += !send(frame, sizeof(frame)) || memcmp(sent + 12, &i, 4) != 0;
		lost += !arrives(frame, sizeof(frame)) || attached->poll() != 1 || memcmp(received, &i, 4) != 0;
	}
	CHECK(lost == 0 && sent_count == 70000 && received_count == 70000, "%u lost, %u sent, %u received", lost, sent_count, received_count);
	CHECK(model_faults == 0, "%u faults", model_faults);
}

/* a device that takes its time: when it has all the buffers a frame is dropped, not written over one it is reading */
static void
all_taken(void)
{
	uint8_t frame[64] = { 0 };
	unsigned went = 0;

	start();
	slow = true;
	while (went < 100 && send(frame, sizeof(frame))) {
		went++;
	}
	CHECK(went == 64, "%u frames went", went);
	model_return(TRANSMIT, 5, 0);
	CHECK(send(frame, sizeof(frame)) && !send(frame, sizeof(frame)), "one given back, one more sent");
}

/* what a device should not do: buffers it was not given, one twice, lengths past a buffer */
static void
nonsense(void)
{
	uint8_t frame[2100] = { 0 };
	unsigned went = 0;

	start();
	slow = true;
	CHECK(send(frame, 60), "one sent");
	model_return(TRANSMIT, 64, 0);                  /* (past the ring) */
	model_return(TRANSMIT, 0xfffffff0, 0);
	model_return(TRANSMIT, 7, 0);                   /* (never sent) */
	model_return(TRANSMIT, 63, 0);                  /* (the one that was, twice) */
	model_return(TRANSMIT, 63, 0);
	while (went < 100 && send(frame, 60)) {
		went++;
	}
	CHECK(went == 64, "64 buffers, not one more: %u", went);
	CHECK(strstr(kernel_said, "request 4294967280, and there are 64") != NULL, "said: %s", kernel_said);
	CHECK(!send(frame, 2040), "a frame larger than a buffer is dropped");
	{
		uint16_t first = 0;

		CHECK(model_take(RECEIVE, &first), "a buffer");
		model_return(RECEIVE, first, 5);                /* (less than the header) */
		CHECK(model_take(RECEIVE, &first), "a buffer");
		model_return(RECEIVE, first, 0xffffffff);
		CHECK(attached->poll() == 2 && received_count == 0, "neither is a frame: %u", received_count);
	}
	CHECK(arrives(frame, 60) && attached->poll() == 1 && received_count == 1, "the next one is");
}

/* no device, an old one, one that refuses, one whose queues are too small: no interface, and why */
static void
none(void)
{
	start();
	attached = NULL;
	device.slot = 0;
	model.version = 1;
	darwin_virtio_net_init();
	CHECK(attached == NULL && strstr(kernel_said, "slot 3 is a legacy transport") != NULL, "%s", kernel_said);
	device.slot = 0;
	model.version = 2;
	model.refuse = true;
	darwin_virtio_net_init();
	CHECK(attached == NULL && strstr(kernel_said, "features refused") != NULL, "%s", kernel_said);
	device.slot = 0;
	model.refuse = false;
	model.number_max = 32;
	darwin_virtio_net_init();
	CHECK(attached == NULL && strstr(kernel_said, "its queue 0 holds only 32") != NULL, "%s", kernel_said);
	device.slot = 0;
	model.kind = 2;
	darwin_virtio_net_init();
	CHECK(attached == NULL && strstr(kernel_said, "no virtio network device") != NULL, "%s", kernel_said);
	boot_args = "";
	kernel_said[0] = 0;
	darwin_virtio_net_init();
	CHECK(kernel_said[0] == 0, "not asked for: not a word");
}

int
main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*run)(void);
	} scenarios[] = { { "both-ways", both_ways }, { "round-and-round", round_and_round }, { "all-taken", all_taken },
			  { "nonsense", nonsense }, { "none", none } };

	for (unsigned i = 0; argc == 2 && i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			return failures != 0;
		}
	}
	for (unsigned i = 0; argc == 1 && i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		puts(scenarios[i].name);
	}
	return argc != 1;
}

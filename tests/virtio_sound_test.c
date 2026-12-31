/*
 * An emulator's sound device (bsd/dev/board/sound/virtio_sound.c, on bsd/dev/board/virtio/virtio.c): set to the one format of /dev/darwin-audio,
 * started, and given what is played a hundredth of a second at a time, as fast as it plays; what finds no room is the player's to keep.
 *
 *   virtio_sound_test SCENARIO
 */
#include "fakekernel.h"
#include "virtio_model.h"
#include <unistd.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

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
#include "board/virtio_sound.c"
#undef printf

static darwin_audio_sink_t sink;
void darwin_audio_set_sink(const char *name __unused, darwin_audio_sink_t play) { sink = play; }

/* ---- the device: its second stream plays; what it is asked is kept ------------------------------------------------------------ */

static uint32_t asked[16], asked_count, refuse, streams = 2;
static bool silent, slow;
static struct { uint32_t code, stream, buffer, period, features; uint8_t channels, format, rate, padding; } set_to;
static int16_t played[2 * 48000 * 2];
static unsigned played_frames, buffers;
static uint16_t held[64];
static unsigned held_count;

static void
answer(uint16_t first)
{
	const struct model_descriptor *in = model_piece(0, first), *out = model_piece(0, in->next);
	const uint32_t *request = (const uint32_t *)(uintptr_t)in->address;
	uint32_t *reply = (uint32_t *)(uintptr_t)out->address;

	CHECK(in->flags == 1 && out->flags == 2, "a request, then room for its answer: %#x, %#x", in->flags, out->flags);
	asked[asked_count++ % 16] = request[0];
	reply[0] = request[0] == refuse ? 0x8001 : 0x8000;
	if (request[0] == 0x0100) {                     /* which streams there are: the first records, the second plays */
		CHECK(request[2] == streams && request[3] == 32 && out->length == 4 + 32 * streams, "asked of %u streams", request[2]);
		memset(reply + 1, 0, 32 * streams);
		for (uint32_t s = 0; s < streams; s++) {
			((uint8_t *)(reply + 1))[32 * s + 24] = s != 1;
		}
	} else if (request[0] == 0x0101) {
		memcpy(&set_to, request, sizeof(set_to));
	} else {
		CHECK(request[1] == 1, "the stream that plays: %u", request[1]);
	}
	model_return(0, first, out->length);
}

static void
model_notified(uint32_t queue)
{
	uint16_t first;

	while (!silent && queue == 0 && model_take(0, &first)) {
		answer(first);
	}
	while (queue == 2 && model_take(2, &first)) {
		const struct model_descriptor *piece = model_piece(2, first);
		const uint32_t bytes = piece->length - 4;

		CHECK(*(const uint32_t *)(uintptr_t)piece->address == 1 && bytes == 1920, "for stream 1, a hundredth of a second: %u", bytes);
		if (played_frames + bytes / 4 <= sizeof(played) / 4) {
			memcpy(played + 2 * played_frames, (const uint8_t *)(uintptr_t)piece->address + 4, bytes);
		}
		played_frames += bytes / 4;
		buffers++;
		if (slow) {
			held[held_count++] = first;
		} else {
			model_return(2, first, 8);
		}
	}
}

static void
start(void)
{
	boot_args = "virtio_sound=1";
	model.kind = 25;
	model.config[1] = streams;
	darwin_virtio_sound_init();
}

static int16_t tone[2 * 48000];

/* the stream that plays is found, set and started; then every frame comes out once and in order */
static void
plays(void)
{
	uint32_t gone = 0;

	start();
	CHECK(sink != NULL && asked_count == 4 && asked[0] == 0x100 && asked[1] == 0x101 && asked[2] == 0x102 && asked[3] == 0x104, "%u asked: %s",
	    asked_count, kernel_said);
	CHECK(set_to.stream == 1 && set_to.channels == 2 && set_to.format == 5 && set_to.rate == 7 && set_to.period == 1920 &&
	    set_to.buffer == 32 * 1920, "%u %u %u %u", set_to.stream, set_to.channels, set_to.format, set_to.rate);
	for (unsigned i = 0; i < 48000; i++) {
		tone[2 * i] = (int16_t)i;
		tone[2 * i + 1] = (int16_t)-i;
	}
	for (unsigned tries = 0; gone < 48000 && tries < 2000; tries++) {
		gone += sink(tone + 2 * gone, 48000 - gone > 1000 ? 1000 : 48000 - gone);
	}
	usleep(50000);
	CHECK(gone == 48000 && played_frames == 48000 && memcmp(played, tone, sizeof(tone)) == 0, "%u frames taken, %u played", gone, played_frames);
	CHECK(model_faults == 0, "%u faults", model_faults);
	darwin_virtio_sound_quiesce();
	CHECK(model.status == 0, "reset at the end");
}

/* a device that plays at its own pace: 32 buffers with it, the ring full, the rest is not taken */
static void
at_its_pace(void)
{
	uint32_t first, second;

	start();
	slow = true;
	first = sink(tone, 48000);
	CHECK(first == 16384, "what the ring takes: %u", first);
	second = sink(tone, 48000);
	CHECK(buffers == 32 && first + second == 32 * 480 + 16384, "%u buffers with the device, %u frames taken", buffers, first + second);
	CHECK(sink(tone, 480) == 0, "no room for more");
	model_return(2, held[0], 8);
	CHECK(sink(tone, 480) == 0 && sink(tone, 480) == 480, "one played: one more");
}

/* buffers the device does not have are not taken back */
static void
nonsense(void)
{
	start();
	slow = true;
	model_return(2, 3, 8);                          /* (the middle of a chain) */
	model_return(2, 4, 8);                          /* (one it was not given) */
	model_return(2, 70, 8);
	sink(tone, 480);
	sink(tone, 48000);
	sink(tone, 48000);
	CHECK(buffers == 32, "32 of them, not one more: %u", buffers);
}

/* one that says nothing, that refuses, that only records: no sink, and the device is let go of */
static void
does_not(void)
{
	refuse = 0x0101;
	start();
	CHECK(sink == NULL && strstr(kernel_said, "request 0x101 refused") != NULL && model.status == 0, "%s", kernel_said);
	refuse = 0;
	device.slot = 0;
	streams = 1;
	start();
	CHECK(sink == NULL && strstr(kernel_said, "no output stream among 1") != NULL, "%s", kernel_said);
	device.slot = 0;
	silent = true;
	fake_delay_divisor = 1000;
	start();
	CHECK(sink == NULL && strstr(kernel_said, "no answer to request 0x100") != NULL && model.status == 0, "%s", kernel_said);
}

int
main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*run)(void);
	} scenarios[] = { { "plays", plays },
			  { "at-its-pace", at_its_pace },
			  { "nonsense", nonsense },
			  { "does-not", does_not } };

	board = "qemu-virt";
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

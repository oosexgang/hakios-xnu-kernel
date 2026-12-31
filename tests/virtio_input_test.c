/*
 * An emulator's pointer and keyboard (bsd/dev/board/input/virtio_input.c, on bsd/dev/board/virtio/virtio.c): what the devices say as Linux's input
 * events arrives as touches and buttons (<sys/board/input.h>), in its order, and every buffer goes back to the device.
 *
 *   virtio_input_test SCENARIO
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
#include "board/virtio_input.c"
#undef printf

/* what reaches /dev/darwin-touch */
static char posted[4096];
void
darwin_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	const size_t at = strlen(posted);

	snprintf(posted + at, sizeof(posted) - at, "%s%u:%u,%u,%u", at ? " " : "", type, finger, x, y);
}
static char stacks_of[64];
void ustacks_now(const char *name) { snprintf(stacks_of, sizeof(stacks_of), "%s", name); }

static void model_notified(uint32_t queue __unused) {}

static void
says(uint16_t type, uint16_t code, uint32_t value)
{
	const struct { uint16_t type, code; uint32_t value; } event = { type, code, value };
	uint16_t first;

	CHECK(model_take(0, &first), "a buffer for an event");
	CHECK(model_piece(0, first)->flags == 2 && model_piece(0, first)->length == 8, "to write one into");
	memcpy((void *)(uintptr_t)model_piece(0, first)->address, &event, 8);
	model_return(0, first, 8);
}

static void
key(uint16_t code)
{
	says(1, code, 1);
	says(0, 0, 0);
	says(1, code, 0);
	says(0, 0, 0);
}

/* (the poll is a timer's, 125 times a second) */
static const char *
heard(void)
{
	usleep(60000);
	return posted;
}

static void
start(void)
{
	boot_args = "virtio_input=1";
	model.kind = 18;
	darwin_virtio_input_init();
	CHECK(strstr(kernel_said, "device in slot 3") != NULL && model.status == 15, "%s", kernel_said);
}

/* the pointer with its button held is a finger: down where it is, moved, lifted; moved with the button up it is nothing */
static void
a_finger(void)
{
	char wanted[200];

	start();
	says(3, 0, 0x7fff);
	says(3, 1, 0);
	says(0, 0, 0);
	says(1, 0x110, 1);
	says(0, 0, 0);
	says(3, 1, 0x7fff);
	says(0, 0, 0);
	says(0, 0, 0);
	says(1, 0x110, 0);
	says(0, 0, 0);
	snprintf(wanted, sizeof(wanted), "%u:0,65535,0 %u:0,65535,65535 %u:0,65535,65535", DARWIN_TOUCH_DOWN, DARWIN_TOUCH_MOVE, DARWIN_TOUCH_UP);
	CHECK(strcmp(heard(), wanted) == 0, "%s for %s", posted, wanted);
	CHECK(model_faults == 0, "%u faults", model_faults);
}

/* keys are the phone's buttons, a key held is one press */
static void
buttons(void)
{
	char wanted[200];

	start();
	key(116);
	says(1, 115, 1);
	says(1, 115, 2);
	says(1, 115, 2);
	says(1, 115, 0);
	key(30);                                        /* (A: none of them) */
	snprintf(wanted, sizeof(wanted), "%u:%u,0,0 %u:%u,0,0 %u:%u,0,0 %u:%u,0,0", DARWIN_BUTTON_DOWN, DARWIN_BUTTON_LOCK, DARWIN_BUTTON_UP,
	    DARWIN_BUTTON_LOCK, DARWIN_BUTTON_DOWN, DARWIN_BUTTON_VOLUME_UP, DARWIN_BUTTON_UP, DARWIN_BUTTON_VOLUME_UP);
	CHECK(strcmp(heard(), wanted) == 0, "%s for %s", posted, wanted);
}

/* F12, a name, Enter: the name, with its capitals; of one too long the beginning; and the keys are no buttons meanwhile */
static void
stacks(void)
{
	start();
	key(88);
	says(1, 42, 1);
	key(31);
	says(1, 42, 0);
	key(38);
	key(2);
	key(28);
	CHECK(heard()[0] == 0 && strcmp(stacks_of, "Sl1") == 0, "\"%s\", and %s", stacks_of, posted);
	key(88);
	for (unsigned i = 0; i < 12; i++) {
		key(30);
		heard();
	}
	for (unsigned i = 0; i < 40; i++) {
		key(30);
		if (i % 8 == 0) {
			heard();
		}
	}
	key(28);
	heard();
	CHECK(strlen(stacks_of) == 31, "31 letters of it: %zu", strlen(stacks_of));
}

/* the buffers come round: many more events than there are, none lost; and what is no event is not read as one */
static void
many(void)
{
	start();
	for (unsigned i = 0; i < 500; i++) {
		says(3, 0, i);
		if (i % 32 == 31) {
			usleep(20000);
		}
	}
	says(1, 0x110, 1);
	says(0, 0, 0);
	CHECK(strstr(heard(), "65535") == NULL && posted[0] != 0, "%s", posted);
	posted[0] = 0;
	{
		uint16_t first;

		CHECK(model_take(0, &first), "a buffer");
		memcpy((void *)(uintptr_t)model_piece(0, first)->address, "\1\0\x74\0\1\0\0\0", 8);
		model_return(0, first, 4);                      /* (half an event) */
		CHECK(heard()[0] == 0, "%s", posted);
	}
	darwin_virtio_input_quiesce();
	CHECK(model.status == 0, "reset at the end");
}

static void
none(void)
{
	boot_args = "virtio_input=1";
	model.kind = 1;
	darwin_virtio_input_init();
	CHECK(strstr(kernel_said, "no input devices") != NULL, "%s", kernel_said);
}

int
main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*run)(void);
	} scenarios[] = { { "a-finger", a_finger },
			  { "buttons", buttons },
			  { "stacks", stacks },
			  { "many", many },
			  { "none", none } };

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

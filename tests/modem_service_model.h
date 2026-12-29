/*
 * What the modem's services (bsd/dev/board/modem/mpss.h: files over TFTP, the registry, its file systems, the IPA's) stand on in their
 * tests: a router that is four calls which note what is sent, the driver's log as a text, and memory counted with the sizes it was
 * taken with, which the kernel's kfree_data() wants back.
 *
 * Include it after fakekernel.h and CHECK(), and the service after it.
 */
#ifndef WORKBENCH_MODEM_SERVICE_MODEL_H
#define WORKBENCH_MODEM_SERVICE_MODEL_H

/* ---- memory, each piece with its size ---------------------------------------------------------------------- */

static struct { void *at; size_t size; } pieces[64];
static unsigned held;
static int memory_left = -1;                    /* so many pieces more are given, then none; -1: as many as are asked for */

static void *
memory_take(size_t size)
{
	if (memory_left == 0) {
		return NULL;
	}
	memory_left -= memory_left > 0;
	for (unsigned i = 0; i < 64; i++) {
		if (pieces[i].at == NULL) {
			pieces[i].at = calloc(1, size);
			pieces[i].size = size;
			held++;
			return pieces[i].at;
		}
	}
	abort();
}

static void
memory_give(void *at, size_t size)
{
	for (unsigned i = 0; i < 64; i++) {
		if (at != NULL && pieces[i].at == at) {
			CHECK(pieces[i].size == size, "taken as %zu bytes, given back as %zu", pieces[i].size, size);
			free(at);
			pieces[i].at = NULL;
			held--;
			return;
		}
	}
	CHECK(0, "memory given back that is not held");
}

#undef kalloc_data
#undef kfree_data
#define kalloc_data(size, flags)        memory_take(size)
#define kfree_data(pointer, size)       memory_give((pointer), (size))
#define scnprintf                       snprintf

static char *
host_strnstr(const char *s, const char *find, size_t length)
{
	size_t n = strlen(find);

	for (size_t i = 0; i + n <= length && s[i] != 0; i++) {
		if (strncmp(s + i, find, n) == 0) {
			return (char *)(uintptr_t)(s + i);
		}
	}
	return NULL;
}
#define strnstr host_strnstr
#define KERNEL 1
#include "board/mpss.h"

/* ---- the router ---------------------------------------------------------------------------------------------- */

#define NODE            0u
#define MODEM_PORT      0x77u
static struct darwin_qrtr_router router;
static void (*when_sent)(uint32_t to, const void *data, size_t length);         /* the modem's word on a datagram, if it has one */
static struct sent { uint32_t from, to; size_t length; uint8_t data[8200]; } sent[32];
static unsigned sent_count;
static uint32_t offered_service, offered_instance, looked_up;
static bool no_ports;

struct darwin_qrtr_port *
darwin_qrtr_open(const struct darwin_qrtr_ops *ops, darwin_qrtr_receive_t receive, darwin_qrtr_server_t server, void *context)
{
	CHECK(ops == &router.ops, "opened on the router that was given");
	for (unsigned i = 0; i < 16 && !no_ports; i++) {
		if (router.ports[i].number == 0) {
			router.ports[i] = (struct darwin_qrtr_port){ .number = 0x4000 + i, .receive = receive, .server = server, .context = context };
			return &router.ports[i];
		}
	}
	return NULL;
}

int
darwin_qrtr_send(struct darwin_qrtr_port *port, uint32_t node, uint32_t to, const void *data, size_t length)
{
	struct sent *s = &sent[sent_count++ % 32];

	CHECK(port->number != 0 && node == NODE && length <= DARWIN_QRTR_MAX, "a datagram of %zu bytes", length);
	s->from = port->number;
	s->to = to;
	s->length = length;
	memcpy(s->data, data, length);
	if (when_sent != NULL) {
		when_sent(to, data, length);
	}
	return 0;
}

void
darwin_qrtr_close(struct darwin_qrtr_port *port)
{
	CHECK(port->number != 0, "a port closed twice");
	port->number = 0;
}

int
darwin_qrtr_lookup(struct darwin_qrtr_port *port, uint32_t service, uint32_t version __unused, uint32_t instance __unused)
{
	CHECK(port->server != NULL, "asked for without somebody to tell");
	looked_up = service;
	return 0;
}

bool
darwin_qrtr_offer(const struct darwin_qrtr_port *port __unused, uint32_t service, uint32_t instance)
{
	offered_service = service;
	offered_instance = instance;
	return true;
}

static unsigned
ports_open(void)
{
	unsigned n = 0;

	for (unsigned i = 0; i < 16; i++) {
		n += router.ports[i].number != 0;
	}
	return n;
}

/* ---- the driver's side --------------------------------------------------------------------------------------- */

/* (a test with files or a TrustZone of its own says so before it includes this) */
void
darwin_firmware_release(struct darwin_firmware *file)
{
	if (file->data != NULL) {
		void *data = (void *)(uintptr_t)file->data;

		kfree_data(data, file->size);
	}
	*file = (struct darwin_firmware){ 0 };
}
#ifndef MODEM_HAS_FILES
bool
darwin_firmware_read(struct darwin_firmware *file, const char *root __unused, const char *name __unused, uint64_t most __unused)
{
	*file = (struct darwin_firmware){ 0 };
	return false;
}
#endif
#ifndef MODEM_HAS_TRUSTZONE
int32_t darwin_mpss_trustzone(const char *what __unused, uint64_t function __unused, uint64_t arguments __unused,
    uint64_t first __unused, uint64_t second __unused, uint64_t third __unused, uint64_t fourth __unused, uint64_t *answer __unused)
{
	return -1;
}
#endif

static char told[8192];
static unsigned aloud;                          /* lines for both logs (darwin_mpss_tell()) */
int
darwin_mpss_tell(const char *format, ...)
{
	size_t at = strlen(told);
	va_list list;
	int length;

	aloud++;
	va_start(list, format);
	length = vsnprintf(told + at, sizeof(told) - at, format, list);
	va_end(list);
	return length;
}

int
darwin_mpss_say(const char *format, ...)
{
	size_t at = strlen(told);
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(told + at, sizeof(told) - at, format, list);
	va_end(list);
	return length;
}

#endif /* WORKBENCH_MODEM_SERVICE_MODEL_H */

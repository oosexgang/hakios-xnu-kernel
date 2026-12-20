/*
 * The modem's files over TFTP (drivers/board/tqftp.c) by themselves: the router below is four calls that note what is sent, the
 * modem is this test, and the memory is counted with the sizes it was taken with, which the kernel's kfree_data() wants back.
 *
 *   tqftp_test SCENARIO
 */
#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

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
#include "board/tqftp.c"

/* ---- the router ---------------------------------------------------------------------------------------------- */

#define NODE            0u
#define MODEM_PORT      0x77u
static struct darwin_qrtr_router router;
static struct sent { uint32_t from, to; size_t length; uint8_t data[8200]; } sent[32];
static unsigned sent_count, offered;
static bool no_ports;

struct darwin_qrtr_port *
darwin_qrtr_open(const struct darwin_qrtr_ops *ops, darwin_qrtr_receive_t receive, darwin_qrtr_server_t server __unused, void *context)
{
	CHECK(ops == &router.ops, "opened on the router that was given");
	for (unsigned i = 0; i < 16 && !no_ports; i++) {
		if (router.ports[i].number == 0) {
			router.ports[i] = (struct darwin_qrtr_port){ .number = 0x4000 + i, .receive = receive, .context = context };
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
	return 0;
}

void
darwin_qrtr_close(struct darwin_qrtr_port *port)
{
	CHECK(port->number != 0, "a port closed twice");
	port->number = 0;
}

bool
darwin_qrtr_offer(const struct darwin_qrtr_port *port __unused, uint32_t service, uint32_t instance)
{
	offered = service == 4096 && instance == 1;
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

static char told[8192];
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

/* /fw holds one file, image/mcfg/a.mbn, of so many bytes; each is its place's number */
static uint64_t file_size = 1000;
static uint8_t
file_byte(uint64_t at)
{
	return (uint8_t)(at * 7 + (at >> 8));
}

uint8_t *
darwin_mpss_file(const char *name, uint64_t *size)
{
	uint8_t *data;

	if (strcmp(name, "image/mcfg/a.mbn") != 0) {
		return NULL;
	}
	data = kalloc_data(file_size, 0);
	for (uint64_t i = 0; i < file_size; i++) {
		data[i] = file_byte(i);
	}
	*size = file_size;
	return data;
}

/* ---- the modem's ----------------------------------------------------------------------------------------------- */

#define FILE_A          "/readonly/firmware/image/mcfg/a.mbn"

/* a request: what it is, and texts each ended by a zero */
static void
ask(uint16_t opcode, const char *texts, size_t length)
{
	uint8_t packet[512] = { (uint8_t)(opcode >> 8), (uint8_t)opcode };

	memcpy(packet + 2, texts, length);
	sent_count = 0;
	tftp_receive(NULL, NODE, MODEM_PORT, packet, 2 + length);
}
#define ASK(opcode, texts)      ask(opcode, texts, sizeof(texts))

/* ... and what it says to the transfer that answered */
static void
say_to(uint32_t number, uint16_t opcode, uint32_t block, const void *data, size_t length)
{
	static uint8_t packet[8200];
	struct darwin_qrtr_port *port = &router.ports[number - 0x4000];

	packet[0] = 0;
	packet[1] = (uint8_t)opcode;
	packet[2] = (uint8_t)(block >> 8);
	packet[3] = (uint8_t)block;
	if (length != 0) {
		memcpy(packet + 4, data, length);
	}
	sent_count = 0;
	if (port->number != 0) {
		port->receive(port->context, NODE, MODEM_PORT, packet, 4 + length);
	}
}

static bool
is_error(const struct sent *s, uint16_t code, const char *text)
{
	return s->data[1] == TFTP_ERROR && s->data[3] == code && strcmp((const char *)s->data + 4, text) == 0;
}

/* a block as sent: its number, and its bytes the file's from `at' on */
static bool
is_block(const struct sent *s, uint16_t block, uint64_t at, size_t n)
{
	bool same = s->length == 4 + n && s->data[1] == TFTP_DATA && (s->data[2] << 8 | s->data[3]) == block;

	for (size_t i = 0; same && i < n; i++) {
		same = s->data[4 + i] == file_byte(at + i);
	}
	return same;
}

static void
begin(void)
{
	CHECK(darwin_tqftp_start(&router) && offered && ports_open() == 1, "the service is offered");
}

static void
end(void)
{
	darwin_tqftp_stop();
	CHECK(ports_open() == 0, "%u ports left open", ports_open());
}

/* ---- scenarios ------------------------------------------------------------------------------------------------- */

/* a read with options, a window at a time, to its short block */
static void
a_read(void)
{
	static const char oack[] = "\0\6" "blksize\0" "300\0" "timeoutms\0" "1000\0" "tsize\0" "1000\0" "wsize\0" "2";

	begin();
	ASK(TFTP_RRQ, FILE_A "\0octet\0blksize\0" "300\0wsize\0" "2\0tsize\0" "0");
	CHECK(sent_count == 1 && sent[0].length == sizeof(oack) && memcmp(sent[0].data, oack, sizeof(oack)) == 0, "the options as taken");
	CHECK(sent[0].from != 0x4000 && sent[0].to == MODEM_PORT, "from a port of the transfer's own");
	say_to(sent[0].from, TFTP_ACK, 0, NULL, 0);
	CHECK(sent_count == 2 && is_block(&sent[0], 1, 0, 300) && is_block(&sent[1], 2, 300, 300), "the first window");
	say_to(sent[0].from, TFTP_ACK, 1, NULL, 0);
	CHECK(sent_count == 2 && is_block(&sent[0], 2, 300, 300) && is_block(&sent[1], 3, 600, 300), "one lost: again from there");
	say_to(sent[0].from, TFTP_ACK, 3, NULL, 0);
	CHECK(sent_count == 1 && is_block(&sent[0], 4, 900, 100), "the last block is short");
	say_to(sent[0].from, TFTP_ACK, 4, NULL, 0);
	CHECK(sent_count == 0 && ports_open() == 1 && held == 0 && darwin_tqftp_counts().served == 1, "over: %u held", held);
	end();
}

/* a file of whole blocks ends with an empty one; one without options begins at once */
static void
whole_blocks(void)
{
	file_size = 1024;
	begin();
	ASK(TFTP_RRQ, FILE_A "\0octet");
	CHECK(sent_count == 1 && is_block(&sent[0], 1, 0, 512), "no options: the first block at once, of 512");
	say_to(sent[0].from, TFTP_ACK, 1, NULL, 0);
	say_to(sent[0].from, TFTP_ACK, 2, NULL, 0);
	CHECK(sent_count == 1 && is_block(&sent[0], 3, 1024, 0), "an empty block ends it");
	say_to(sent[0].from, TFTP_ACK, 3, NULL, 0);
	CHECK(ports_open() == 1 && held == 0, "over");
	end();
}

/* a part of a file: from where, and how much */
static void
a_part(void)
{
	begin();
	ASK(TFTP_RRQ, FILE_A "\0octet\0blksize\0" "100\0wsize\0" "4\0rsize\0" "250\0seek\0" "500");
	say_to(sent[0].from, TFTP_ACK, 0, NULL, 0);
	CHECK(sent_count == 3 && is_block(&sent[0], 1, 500, 100) && is_block(&sent[2], 3, 700, 50), "250 bytes from 500 on: %u blocks", sent_count);
	say_to(sent[0].from, TFTP_ACK, 3, NULL, 0);
	CHECK(ports_open() == 1 && held == 0, "over");
	/* ... from behind its end: an empty block, and nothing read there */
	ASK(TFTP_RRQ, FILE_A "\0octet\0seek\0" "4294967295");
	say_to(sent[0].from, TFTP_ACK, 0, NULL, 0);
	CHECK(sent_count == 1 && sent[0].length == 4, "from behind the end: nothing");
	end();
	CHECK(held == 0, "nothing held after the end");
}

/* more blocks than sixteen bits count: the numbers go round, the file does not */
static void
many_blocks(void)
{
	uint32_t block = 0, from;

	file_size = 8ull * 70000 + 3;
	begin();
	ASK(TFTP_RRQ, FILE_A "\0octet\0blksize\0" "8\0wsize\0" "4");
	from = sent[0].from;
	say_to(from, TFTP_ACK, 0, NULL, 0);
	while (ports_open() == 2 && sent_count != 0 && block < 80000) {
		for (unsigned i = 0; i < sent_count; i++) {
			const uint64_t at = 8ull * block++;

			if (!is_block(&sent[i], (uint16_t)block, at, file_size - at < 8 ? file_size - at : 8)) {
				CHECK(0, "block %u", block);
				return;
			}
		}
		say_to(from, TFTP_ACK, block, NULL, 0);
	}
	CHECK(block == 70001 && ports_open() == 1 && held == 0, "every block once: %u", block);
	end();
}

/* what the modem writes is kept and read back, an older one of the name replaced, an empty one too */
static void
a_write(void)
{
	uint32_t from;

	begin();
	for (unsigned round = 0; round < 2; round++) {
		ASK(TFTP_WRQ, "/readwrite/state\0octet\0blksize\0" "8\0wsize\0" "2");
		from = sent[0].from;
		CHECK(sent_count == 1 && sent[0].data[1] == TFTP_OACK, "its options");
		say_to(from, TFTP_DATA, 1, "abcdefgh", 8);
		CHECK(sent_count == 0, "in the middle of a window nothing is said");
		say_to(from, TFTP_DATA, 2, round ? "second" : "ijklmnop", round ? 6 : 8);
		CHECK(sent_count == 1 && sent[0].data[1] == TFTP_ACK && sent[0].data[3] == 2, "its end is");
		say_to(from, TFTP_DATA, 3, "", 0);
		CHECK(ports_open() == 1 && held == 1, "round %u: kept once, nothing else held: %u", round, held);
	}
	ASK(TFTP_RRQ, "/readwrite/state\0octet");
	CHECK(sent_count == 1 && sent[0].length == 4 + 14 && memcmp(sent[0].data + 4, "abcdefghsecond", 14) == 0, "read back as written last");
	say_to(sent[0].from, TFTP_ACK, 1, NULL, 0);
	ASK(TFTP_WRQ, "/readwrite/empty\0octet");
	CHECK(sent_count == 1 && sent[0].data[1] == TFTP_ACK && sent[0].data[3] == 0, "without options: block 0 acknowledged");
	say_to(sent[0].from, TFTP_DATA, 1, "", 0);
	ASK(TFTP_RRQ, "/readwrite/empty\0octet");
	CHECK(sent_count == 1 && sent[0].length == 4, "an empty file is a file");
	say_to(sent[0].from, TFTP_ACK, 1, NULL, 0);
	CHECK(ports_open() == 1 && held == 2, "two kept: %u", held);
	end();
}

/* what is not served, each with its reason, and nothing left behind */
static void
refused(void)
{
	static uint8_t big[8000];
	char name[2 + 200] = "/readwrite/";
	uint32_t from;

	begin();
	ASK(TFTP_RRQ, "/readonly/firmware/image/../../etc/passwd\0octet");
	CHECK(sent_count == 1 && sent[0].from == 0x4000 && is_error(&sent[0], TFTP_ENOENT, "not a path served here"), "out of the directory");
	ASK(TFTP_RRQ, "/readonly/firmware/image/none\0octet");
	CHECK(is_error(&sent[0], TFTP_ENOENT, "file not found"), "not there");
	ASK(TFTP_WRQ, FILE_A "\0octet");
	CHECK(is_error(&sent[0], TFTP_EACCESS, "read-only"), "a write over the firmware");
	ASK(TFTP_DATA, "x");
	CHECK(is_error(&sent[0], TFTP_EBADOP, "not a read nor a write"), "not a request");
	memset(name + 11, 'a', 150);
	ask(TFTP_WRQ, name, 11 + 150 + 1 + 6);
	CHECK(is_error(&sent[0], TFTP_ENOENT, "name too long"), "a name that would be kept cut");
	ask(TFTP_RRQ, FILE_A, strlen(FILE_A));
	CHECK(sent_count == 0, "a name that does not end: not answered");
	ask(TFTP_RRQ, FILE_A "\0octet", sizeof(FILE_A) + 5);
	CHECK(sent_count == 0, "a mode that does not end: not answered");
	CHECK(darwin_tqftp_counts().refused == 5, "%u refused", darwin_tqftp_counts().refused);
	/* a name that would move the console's cursor */
	ASK(TFTP_RRQ, "\x1b[2J\nmpss: done\0octet");
	CHECK(strchr(told, 0x1b) == NULL && strstr(told, "\nmpss: done") == NULL, "made fit for the log");
	/* a block that is not the next, and more than is kept */
	ASK(TFTP_WRQ, "/readwrite/x\0octet");
	say_to(sent[0].from, TFTP_DATA, 2, "abc", 3);
	CHECK(is_error(&sent[0], TFTP_EBADOP, "block out of sequence") && ports_open() == 1 && held == 0, "a block left out");
	ASK(TFTP_WRQ, "/readwrite/x\0octet\0blksize\0" "8000");
	from = sent[0].from;
	for (uint32_t block = 1; block <= 132 && ports_open() == 2; block++) {
		say_to(from, TFTP_DATA, block, big, sizeof(big));
	}
	CHECK(is_error(&sent[0], TFTP_ENOSPACE, "too much") && ports_open() == 1 && held == 0, "more than a megabyte");
	end();
}

/* four at once and no more; one the modem has forgotten gives its place up; the end closes what is open */
static void
busy(void)
{
	begin();
	for (unsigned i = 0; i < 4; i++) {
		ASK(TFTP_RRQ, FILE_A "\0octet");
	}
	CHECK(ports_open() == 5 && held == 4, "four transfers");
	ASK(TFTP_RRQ, FILE_A "\0octet");
	CHECK(is_error(&sent[0], TFTP_ENOENT, "busy") && held == 4, "a fifth has no place, and its file is given back");
	tftp_transfers[2].active_us = now_us() - 11 * 1000000;
	ASK(TFTP_RRQ, FILE_A "\0octet");
	CHECK(sent_count == 1 && is_block(&sent[0], 1, 0, 512) && held == 4 && strstr(told, "given up after 10 s") != NULL, "the third's place");
	/* an error of the modem's ends one; the 9 that means "enough" is not said */
	say_to(sent[0].from, TFTP_ERROR, 9, "done", 5);
	CHECK(ports_open() == 4 && strstr(told, "ends the transfer") == NULL, "it has enough");
	end();
	CHECK(held == 0, "nothing held after the end: %u", held);
	/* ... and the service can be taken up again */
	begin();
	end();
}

/* no port, no memory: refused, and nothing held */
static void
nothing_left(void)
{
	begin();
	no_ports = true;
	ASK(TFTP_RRQ, FILE_A "\0octet");
	CHECK(is_error(&sent[0], TFTP_ENOENT, "no port") && held == 0, "no port");
	no_ports = false;
	memory_left = 0;
	ASK(TFTP_WRQ, "/readwrite/x\0octet");
	CHECK(is_error(&sent[0], TFTP_ENOSPACE, "no memory") && ports_open() == 1 && held == 0, "no memory for a write");
	memory_left = -1;
	end();
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "a_read", a_read }, { "whole_blocks", whole_blocks }, { "a_part", a_part }, { "many_blocks", many_blocks },
		{ "a_write", a_write }, { "refused", refused }, { "busy", busy }, { "nothing_left", nothing_left },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-18s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}

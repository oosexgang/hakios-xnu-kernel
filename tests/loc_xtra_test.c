/*
 * XTRA in the QMI LOC client (bsd/dev/board/modem/loc.c), compiled as it is: what the receiver says of the predicted orbits it
 * has (Get Predicted Orbits Data Validity 0x37), where it would get more (Source 0x36, and its own request 0x29), its word
 * on each part (Inject XTRA Data 0xa7, and the older 0x35), a request it refuses outright, and a part's request as it
 * goes to the modem.
 *
 *   loc_xtra_test SCENARIO
 */
#include "fakekernel.h"
#include "board/loc.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static uint8_t frame[512], tlvs[400];
static struct darwin_loc_state state;

static void
fresh(void)
{
	memset(&state, 0, sizeof(state));
	state.xtra.version = 1;
	state.xtra.validity_status = state.xtra.part_status = -1;
}

/* an indication (4) or a response (2) of MESSAGE with the TLVs laid out in tlvs[0..n) */
static size_t
message(uint8_t kind, uint16_t id, size_t n)
{
	frame[0] = kind;
	frame[1] = 1;
	frame[2] = 0;
	frame[3] = (uint8_t)id;
	frame[4] = (uint8_t)(id >> 8);
	frame[5] = (uint8_t)n;
	frame[6] = (uint8_t)(n >> 8);
	memcpy(frame + 7, tlvs, n);
	return 7 + n;
}

static size_t
tlv(size_t at, uint8_t type, const void *value, uint16_t size)
{
	tlvs[at] = type;
	tlvs[at + 1] = (uint8_t)size;
	tlvs[at + 2] = (uint8_t)(size >> 8);
	memcpy(tlvs + at + 3, value, size);
	return at + 3 + size;
}

static size_t
status(size_t at, uint32_t value)
{
	return tlv(at, 1, &value, 4);
}

static void
validity(void)
{
	uint8_t v[10];
	uint64_t from = 1796295600ull;
	size_t n;

	fresh();
	memcpy(v, &from, 8);
	v[8] = 168;
	v[9] = 0;
	n = status(0, 0);
	n = tlv(n, 0x10, v, sizeof(v));
	CHECK(darwin_loc_apply(&state, frame, message(4, 0x37, n)) == 1, "a change");
	CHECK(state.xtra.validity_status == 0 && state.xtra.valid_from == from && state.xtra.valid_hours == 168,
	    "status %d, from %llu, %u hours", state.xtra.validity_status, (unsigned long long)state.xtra.valid_from,
	    state.xtra.valid_hours);
}

/* a Server List: the count, then each URL as a length byte and its characters */
static size_t
servers(size_t at, uint8_t type, const char *const *urls, unsigned count, int cut)
{
	uint8_t list[300];
	size_t n = 0;

	list[n++] = (uint8_t)count;
	for (unsigned i = 0; i < count; i++) {
		size_t length = strlen(urls[i]);

		list[n++] = (uint8_t)(cut && i == count - 1 ? 200 : length);
		memcpy(list + n, urls[i], length);
		n += length;
	}
	return tlv(at, type, list, (uint16_t)n);
}

static const char *const urls[] = {
	"https://path1.xtracloud.net/xtra3Mgrbeji.bin", "https://path2.xtracloud.net/xtra3Mgrbeji.bin",
	"https://path1.xtracloud.net/xtra3grcej.bin",
};

static void
source(void)
{
	uint32_t sizes[2] = { 133120, 10240 };
	size_t n;

	fresh();
	n = status(0, 0);
	n = tlv(n, 0x10, sizes, sizeof(sizes));
	n = servers(n, 0x11, urls, 3, 0);
	CHECK(darwin_loc_apply(&state, frame, message(4, 0x36, n)) == 1, "a change");
	CHECK(state.xtra.max_file == 133120 && state.xtra.max_part == 10240, "sizes %u, %u", state.xtra.max_file,
	    state.xtra.max_part);
	CHECK(state.xtra.servers == 3 && strcmp(state.xtra.server[0], urls[0]) == 0 && strcmp(state.xtra.server[2], urls[2]) == 0,
	    "%u servers, the first %s", state.xtra.servers, state.xtra.server[0]);
	/* a list whose last URL runs past the TLV: the servers already known are kept */
	n = servers(0, 0x11, urls, 2, 1);
	darwin_loc_apply(&state, frame, message(4, 0x36, n));
	CHECK(state.xtra.servers == 3, "kept (%u)", state.xtra.servers);
}

static void
request(void)
{
	uint32_t sizes[2] = { 80000, 512 };
	size_t n;

	fresh();
	n = tlv(0, 1, sizes, sizeof(sizes));
	n = servers(n, 0x10, urls, 1, 0);
	CHECK(darwin_loc_apply(&state, frame, message(4, 0x29, n)) == 1, "a change");
	CHECK(state.xtra.requests == 1 && state.xtra.max_part == 512 && state.xtra.servers == 1, "request %u, part %u, %u servers",
	    state.xtra.requests, state.xtra.max_part, state.xtra.servers);
}

static void
parts(void)
{
	uint16_t part = 1;
	size_t n;

	fresh();
	n = status(0, 0);
	n = tlv(n, 0x10, &part, 2);
	CHECK(darwin_loc_apply(&state, frame, message(4, 0xa7, n)) == 1, "a change");
	CHECK(state.xtra.parts_taken == 1 && state.xtra.part_number == 1 && state.xtra.part_status == 0, "taken");
	part = 2;
	n = status(0, 10);                      /* a format it does not read */
	n = tlv(n, 0x10, &part, 2);
	darwin_loc_apply(&state, frame, message(4, 0x35, n));
	CHECK(state.xtra.parts_taken == 1 && state.xtra.part_number == 2 && state.xtra.part_status == 10, "refused");
}

static void
refused(void)
{
	uint16_t result[2] = { 1, 94 };         /* failure, not supported */
	size_t n;

	fresh();
	n = tlv(0, 2, result, sizeof(result));
	CHECK(darwin_loc_apply(&state, frame, message(2, 0xa7, n)) == 1, "a change");
	CHECK(state.xtra.refused == 1 && state.xtra.refused_error == 94, "refused %u, error %d", state.xtra.refused,
	    state.xtra.refused_error);
	result[0] = 0;
	result[1] = 0;
	n = tlv(0, 2, result, sizeof(result));
	darwin_loc_apply(&state, frame, message(2, 0xa7, n));
	CHECK(state.xtra.refused == 1, "a success is no refusal");
}

static uint8_t sent[2048];
static size_t sent_length;

static struct darwin_qrtr_port *
fake_open(const struct darwin_qrtr_ops *transport, darwin_qrtr_receive_t receive, darwin_qrtr_server_t server, void *context)
{
	(void)transport;
	(void)receive;
	(void)server;
	(void)context;
	return (struct darwin_qrtr_port *)sent;
}

static int
fake_send(struct darwin_qrtr_port *port, uint32_t node, uint32_t to, const void *data, size_t length)
{
	(void)port;
	(void)node;
	(void)to;
	memcpy(sent, data, length);
	sent_length = length;
	return 0;
}

static int
fake_lookup(struct darwin_qrtr_port *port, uint32_t service, uint32_t version, uint32_t instance)
{
	(void)port;
	(void)service;
	(void)version;
	(void)instance;
	return 0;
}

static void
fake_close(struct darwin_qrtr_port *port)
{
	(void)port;
}

static void
wire(void)
{
	static const struct darwin_qrtr_ops ops = { .open = fake_open, .send = fake_send, .lookup = fake_lookup, .close = fake_close };
	struct darwin_loc_client client;
	uint8_t data[1024];
	const uint8_t *q;

	for (unsigned i = 0; i < sizeof(data); i++) data[i] = (uint8_t)i;
	CHECK(darwin_loc_client_open(&client, &ops, NULL, NULL) == 0, "open");
	client.connected = true;
	CHECK(darwin_loc_client_xtra_part(&client, 64145, 63, 5, data, sizeof(data)) == 0, "sent");
	CHECK(sent[0] == 0 && sent[3] == 0xa7 && sent[4] == 0, "Inject XTRA Data");
	CHECK((size_t)(sent[5] | sent[6] << 8) == sent_length - 7, "the length");
	q = sent + 7;
	CHECK(q[0] == 1 && q[1] == 4 && (q[3] | q[4] << 8 | q[5] << 16) == 64145, "the total size");
	q += 7;
	CHECK(q[0] == 2 && q[1] == 2 && q[3] == 63, "the parts");
	q += 5;
	CHECK(q[0] == 3 && q[1] == 2 && q[3] == 5, "the part's number");
	q += 5;
	CHECK(q[0] == 4 && (q[1] | q[2] << 8) == 1026 && (q[3] | q[4] << 8) == 1024 && memcmp(q + 5, data, 1024) == 0, "the part");
	q += 3 + 1026;
	CHECK(q[0] == 0x10 && q[1] == 4, "the format");
	q += 7;
	CHECK((size_t)(q - sent) == sent_length, "nothing more");
	CHECK(darwin_loc_client_xtra_part(&client, 64145, 63, 0, data, 10) != 0, "no part 0");
	CHECK(darwin_loc_client_xtra_part(&client, 2000, 2, 1, data, 1025) != 0, "no part over 1024 bytes");
	CHECK(darwin_loc_client_xtra_query(&client) == 0 && sent[3] == 0x36 && sent_length == 7, "the questions, Source last");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "validity", validity }, { "source", source }, { "request", request }, { "parts", parts },
		{ "refused", refused }, { "wire", wire },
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
			fprintf(stderr, "%-16s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}

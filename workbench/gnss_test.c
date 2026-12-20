/*
 * The modem's satellite receiver for the GPS daemon (drivers/board/gnss.c) over its QMI client (loc.c), both as they are: the modem's
 * location service, gpsd's device and xtra_fetch are this test.
 *
 *   gnss_test SCENARIO
 */
#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#include "modem_service_model.h"
uint8_t *darwin_mpss_file(const char *name __unused, uint64_t *size __unused) { return NULL; }
int32_t darwin_mpss_trustzone(const char *what __unused, uint64_t function __unused, uint64_t arguments __unused, uint64_t first __unused,
    uint64_t second __unused, uint64_t third __unused, uint64_t fourth __unused, uint64_t *answer __unused) { return -1; }
#include "board/qmi_message.h"
#include "board/loc.c"
#include "board/gnss.c"

#define LAT     0x4048e06a1b2c3d4eull           /* the bits of a place, for the log not to have them */

/* ---- the modem ------------------------------------------------------------------------------------------------------------ */

/* an indication with a TLV 1 of four bytes and a TLV 0x10 of `size' */
static void
says(uint16_t id, uint32_t status, uint64_t value, unsigned size)
{
	uint8_t packet[128];
	struct qmi_writer w;

	qmi_write_begin(&w, packet, sizeof(packet), QMI_INDICATION, 0, id);
	qmi_write_tlv(&w, 1, status, 4);
	if (size != 0) {
		qmi_write_tlv(&w, 0x10, value, size);
	}
	loc_receive(&loc, NODE, MODEM_PORT, packet, qmi_write_end(&w));
}

static void
refuses(uint16_t id, uint16_t error)
{
	uint8_t packet[32];
	struct qmi_writer w;

	qmi_write_begin(&w, packet, sizeof(packet), QMI_RESPONSE, 1, id);
	qmi_write_result(&w, QMI_RESULT_FAILURE, error);
	loc_receive(&loc, NODE, MODEM_PORT, packet, qmi_write_end(&w));
}

static void
reports_a_place(void)
{
	uint8_t packet[128];
	struct qmi_writer w;

	qmi_write_begin(&w, packet, sizeof(packet), QMI_INDICATION, 0, LOC_POSITION_REPORT);
	qmi_write_tlv(&w, 0x01, 0, 4);
	qmi_write_tlv(&w, 0x10, LAT, 8);
	qmi_write_tlv(&w, 0x11, LAT + 1, 8);
	qmi_write_tlv(&w, 0x12, 0x40a00000, 4);
	qmi_write_tlv(&w, 0x23, 1, 4);
	loc_receive(&loc, NODE, MODEM_PORT, packet, qmi_write_end(&w));
}

/* so many requests of a kind since the last look */
static unsigned
asked(uint16_t id)
{
	struct qmi_message m;
	unsigned n = 0;

	CHECK(sent_count <= 32, "%u requests", sent_count);
	for (unsigned i = 0; i < sent_count && i < 32; i++) {
		n += qmi_message_read(&m, sent[i].data, sent[i].length) && m.kind == QMI_REQUEST && m.id == id;
	}
	return n;
}

static void
advance(void)
{
	sent_count = 0;
	darwin_gnss_advance();
}

/* ---- the programs ----------------------------------------------------------------------------------------------------------- */

static int
gives(int (*handler) SYSCTL_HANDLER_ARGS, const void *data, size_t size)
{
	struct sysctl_req req = { data, size, NULL, 0, 0 };

	return handler(NULL, NULL, 0, &req);
}

static int
reads(int (*handler) SYSCTL_HANDLER_ARGS, void *data, size_t size)
{
	struct sysctl_req req = { NULL, 0, data, size, 0 };
	const int error = handler(NULL, NULL, 0, &req);

	CHECK(error != 0 || req.oldidx <= size, "%zu bytes, of %zu", req.oldidx, size);
	return error;
}

static void
begin(void)
{
	struct darwin_gnss_fix fix;

	router.ops = (struct darwin_qrtr_ops)DARWIN_QRTR_OPS;
	CHECK(reads(sysctl_gnss, &fix, sizeof(fix)) == ENODEV, "before the modem");
	CHECK(darwin_gnss_start(&router) && looked_up == 16, "its service is looked up");
	CHECK(reads(sysctl_gnss, &fix, sizeof(fix)) == ENODEV, "... and is not there yet");
	advance();
	CHECK(sent_count == 0, "nobody to ask");
	loc_server(&loc, true, 16, 2, 0, NODE, MODEM_PORT);
	advance();
	CHECK(sent_count == 2 && asked(LOC_GET_XTRA_VALIDITY) == 1 && asked(LOC_GET_XTRA_SOURCE) == 1, "what it has is asked once");
	advance();
	CHECK(sent_count == 0, "once");
	(void)darwin_gnss_hurry();
}

static void
end(void)
{
	darwin_gnss_stop();
	darwin_gnss_stop();
	CHECK(ports_open() == 0 && held == 0, "everything is given back: %u pieces", held);
	CHECK(strstr(told, "4048e06a") == NULL && strstr(told, "4631") == NULL, "no place in the log");
}

static void
sessions(void)
{
	struct darwin_gnss_fix fix;
	char line[700];

	begin();
	memset(line, 'x', sizeof(line));
	CHECK(reads(sysctl_gnss_state, line, sizeof(line)) == 0 && strstr(line, "service there, session stopped (wanted 0)") != NULL &&
	    strstr(line, "mode -1, position given 0 (status -1)") != NULL, "%.200s", line);
	set("gnss_run", 1);
	CHECK(darwin_gnss_hurry() && !darwin_gnss_hurry(), "at once, and once");
	advance();
	CHECK(asked(LOC_REGISTER_EVENTS) == 1 && asked(LOC_SET_OPERATION_MODE) == 1 && asked(LOC_START) == 1 && loc.running, "started");
	says(LOC_SET_OPERATION_MODE, 0, 0, 0);
	says(LOC_ENGINE_STATE, 1, 0, 0);
	reports_a_place();
	CHECK(reads(sysctl_gnss, &fix, sizeof(fix)) == 0 && fix.version == 2 && fix.valid == 1 && fix.lat == LAT, "the place, to gpsd");
	CHECK(strstr(told, "standalone operation: set") && strstr(told, "engine is ON") && strstr(told, "report 1: session status 0, A POSITION"),
	    "%s", told);
	/* gpsd stops, and starts again: the receiver has been on all the while */
	set("gnss_run", 0);
	advance();
	CHECK(sent_count == 0 && loc.running, "kept on");
	set("gnss_run", 1);
	advance();
	CHECK(sent_count == 0, "nothing to start");
	set("gnss_run", 0);
	CHECK(gnss_linger_until > now_us() + 50000000ull && gnss_linger_until <= now_us() + GNSS_LINGER_US, "for a minute");
	gnss_linger_until = now_us();
	advance();
	CHECK(asked(LOC_STOP) == 1 && !loc.running, "over");
	/* the modem's service goes */
	loc_server(&loc, false, 16, 2, 0, NODE, MODEM_PORT);
	CHECK(reads(sysctl_gnss, &fix, sizeof(fix)) == ENODEV, "gone");
	end();
}

/* numbers as large as they get: the line for people stays in its room, and what is read is the line */
static void
long_line(void)
{
	char line[2000];

	begin();
	lck_mtx_lock(&gnss_lock);
	memset(&gnss_seen, 0xff, sizeof(gnss_seen));
	lck_mtx_unlock(&gnss_lock);
	memset(line, 'x', sizeof(line));
	CHECK(reads(sysctl_gnss_state, line, sizeof(line)) == 0 && strlen(line) < 640 && line[strlen(line) + 1] == 'x', "%zu", strlen(line));
	end();
}

static void
help(void)
{
	struct darwin_gnss_hint place = { .version = 1, .kind = DARWIN_GNSS_HINT_POSITION, .lat = LAT, .lon = LAT, .hacc = 0x42480000,
		.source = DARWIN_GNSS_HINT_FROM_WIFI }, time = { .version = 1, .kind = DARWIN_GNSS_HINT_TIME, .utc_ms = 1700000000000, .unc_ms = 500 };
	struct qmi_message m;
	uint64_t lat = 0;

	begin();
	CHECK(gives(sysctl_gnss_inject, &place, sizeof(place) - 1) == EINVAL && gives(sysctl_gnss_inject, NULL, 0) == EINVAL, "not its size");
	place.version = 2;
	CHECK(gives(sysctl_gnss_inject, &place, sizeof(place)) == EINVAL, "another version");
	place.version = 1;
	place.kind = 3;
	CHECK(gives(sysctl_gnss_inject, &place, sizeof(place)) == EINVAL && !darwin_gnss_hurry(), "another kind");
	place.kind = DARWIN_GNSS_HINT_POSITION;
	CHECK(gives(sysctl_gnss_inject, &place, sizeof(place)) == 0 && darwin_gnss_hurry(), "a place");
	place.lat++;
	CHECK(gives(sysctl_gnss_inject, &place, sizeof(place)) == 0 && gives(sysctl_gnss_inject, &time, sizeof(time)) == 0, "a later one");
	advance();
	CHECK(sent_count == 2 && asked(LOC_INJECT_UTC_TIME) == 1 && asked(LOC_INJECT_POSITION) == 1, "each once");
	CHECK(qmi_message_read(&m, sent[1].data, sent[1].length) && qmi_message_number(&m, 0x10, 8, &lat) && lat == LAT + 1, "the latest");
	CHECK(strstr(told, "from Wi-Fi, to 50 m): sent") != NULL, "%s", told);
	advance();
	CHECK(sent_count == 0, "and not again");
	end();
}

/* the part that goes now: its number; 0: none */
static unsigned
part_sent(const uint8_t *file, size_t total, unsigned part_size)
{
	struct qmi_message m;
	const uint8_t *data;
	uint64_t number = 0, parts = 0;
	uint32_t size = 0;
	uint16_t length = 0;

	advance();
	if (asked(LOC_INJECT_XTRA) == 0) {
		return 0;
	}
	CHECK(qmi_message_read(&m, sent[0].data, sent[0].length) && qmi_message_u32(&m, 1, &size) && size == total &&
	    qmi_message_number(&m, 2, 2, &parts) && qmi_message_number(&m, 3, 2, &number), "a part");
	data = qmi_message_tlv(&m, 4, &length);
	CHECK(parts == howmany(total, part_size) && number >= 1 && number <= parts, "%llu of %llu", (unsigned long long)number,
	    (unsigned long long)parts);
	CHECK(data != NULL && length - 2u == MIN(part_size, total - (number - 1) * part_size) &&
	    memcmp(data + 2, file + (number - 1) * part_size, length - 2u) == 0, "its bytes, %u", length);
	return (unsigned)number;
}

static void
orbits(void)
{
	static uint8_t file[2500], large[GNSS_XTRA_MAX + 1];
	struct darwin_loc_xtra x;

	for (unsigned i = 0; i < sizeof(file); i++) {
		file[i] = (uint8_t)(i * 7 + (i >> 8));
	}
	CHECK(gives(sysctl_gnss_xtra, file, sizeof(file)) == ENODEV, "no receiver");
	begin();
	CHECK(reads(sysctl_gnss_xtra_info, &x, sizeof(x)) == 0 && x.version == 1 && x.validity_status == -1, "not answered yet");
	CHECK(gives(sysctl_gnss_xtra, large, sizeof(large)) == EINVAL && gives(sysctl_gnss_xtra, file, 0) == EINVAL, "too large, and none");
	CHECK(gives(sysctl_gnss_xtra, file, sizeof(file)) == 0 && gives(sysctl_gnss_xtra, file, 10) == EBUSY && held == 1, "one at a time");
	(void)darwin_gnss_hurry();
	CHECK(part_sent(file, 2500, 1024) == 1 && part_sent(file, 2500, 1024) == 0, "the first, and no other before it is answered");
	says(LOC_INJECT_XTRA, 0, 1, 2);
	CHECK(darwin_gnss_hurry() && part_sent(file, 2500, 1024) == 2, "the second");
	reports_a_place();
	CHECK(part_sent(file, 2500, 1024) == 0, "another word is none on it");
	says(LOC_INJECT_XTRA, 0, 2, 2);
	CHECK(part_sent(file, 2500, 1024) == 3, "the third");
	says(LOC_INJECT_XTRA, 0, 3, 2);
	advance();
	CHECK(strstr(told, "in 3 parts of 1024: the receiver took every part") != NULL && held == 0 && asked(LOC_GET_XTRA_VALIDITY) == 1, "%s", told);

	/* the receiver names a smaller part, and refuses the first; what it said of that is not taken for an answer to the next file's */
	says(LOC_GET_XTRA_SOURCE, 0, 1000ull << 32 | 100000, 8);
	CHECK(gives(sysctl_gnss_xtra, file, 1500) == 0 && part_sent(file, 1500, 1000) == 1, "parts of 1000");
	says(LOC_INJECT_XTRA, 3, 1, 2);
	advance();
	CHECK(strstr(told, "in 2 parts of 1000: the receiver REFUSED a part (part 1, status 3") != NULL && held == 0, "%s", told);
	CHECK(gives(sysctl_gnss_xtra, file, 1500) == 0 && part_sent(file, 1500, 1000) == 1, "the next file");
	CHECK(part_sent(file, 1500, 1000) == 0 && held == 1, "waits for its own answer");
	refuses(LOC_INJECT_XTRA, 94);
	advance();
	CHECK(strstr(told, "REFUSED the request") != NULL && held == 0, "%s", told);

	/* no word at all */
	CHECK(gives(sysctl_gnss_xtra, file, 1500) == 0 && part_sent(file, 1500, 1000) == 1, "a file");
	xtra.sent_us = now_us() - GNSS_XTRA_WAIT_US - 1;
	advance();
	CHECK(strstr(told, "said NOTHING of a part") != NULL && held == 0, "%s", told);
	/* the modem is stopped in the middle of one, and started again */
	CHECK(gives(sysctl_gnss_xtra, file, 1500) == 0 && part_sent(file, 1500, 1000) == 1 && held == 1, "a file");
	end();
	begin();
	CHECK(gives(sysctl_gnss_xtra, file, 100) == 0 && part_sent(file, 100, 1024) == 1, "and one more");
	end();
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "sessions", sessions }, { "long_line", long_line }, { "help", help }, { "orbits", orbits },
	};

	boot_args = "";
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

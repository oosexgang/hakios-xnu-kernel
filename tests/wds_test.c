/*
 * The modem's data session (bsd/dev/board/modem/wds.c): its three services, the network and en1 are this test.
 *
 *   wds_test SCENARIO
 */
#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#include "modem_service_model.h"
#include "board/qmi_client.c"
#include "board/time.h"
static uint64_t clock_us = 1000000;             /* the driver's time is the test's */
#define now_us() clock_us
static size_t
host_strlcat(char *to, const char *from, size_t size)
{
	const size_t n = strlen(to);

	snprintf(to + n, size - n, "%s", from);
	return n + strlen(from);
}
#undef strlcat
#define strlcat host_strlcat
#include "board/wds.c"

#define WDS_PORT        0x70u
#define WDA_PORT        0x71u
#define DPM_PORT        0x72u

/* ---- en1, and the IPA ------------------------------------------------------------------------------------------------------- */

static unsigned ups, downs;
static uint32_t address;
void
darwin_cell_session(bool up, uint32_t a, uint32_t mask __unused, uint32_t gateway __unused, uint32_t dns1 __unused, uint32_t dns2 __unused,
    uint32_t mtu __unused)
{
	ups += up;
	downs += !up;
	address = a;
}
void darwin_ipa_modem_endpoints(uint32_t *to, uint32_t *from) { *to = 5; *from = 17; }

/* ---- the modem: what has been asked for, as a line of letters --------------------------------------------------------------- */

static char asked[64];                          /* p port, f format, b bind, i IP family, s start, g settings */
static unsigned refusals;                       /* so many starts are refused first */
static bool no_address, mute;
static char apn[32];

static void
answer(struct darwin_qmi_client *client, const struct qmi_message *m, uint16_t error)
{
	uint8_t packet[200];
	struct qmi_writer w;

	qmi_write_begin(&w, packet, sizeof(packet), QMI_RESPONSE, m->transaction, m->id);
	qmi_write_result(&w, error != 0, error);
	if (client == &wds && m->id == WDS_START_NETWORK && error == 0) {
		qmi_write_tlv(&w, 1, 0x1234, 4);
	} else if (client == &wds && m->id == WDS_GET_SETTINGS && !no_address) {
		qmi_write_tlv(&w, 0x1e, 0x0a141e28, 4);
		qmi_write_tlv(&w, 0x20, 0x0a141e29, 4);
		qmi_write_tlv(&w, 0x21, 0xfffffffc, 4);
		qmi_write_tlv(&w, 0x15, 0x01010101, 4);
		qmi_write_tlv(&w, 0x16, 0x08080404, 4);
		qmi_write_tlv(&w, 0x29, 1430, 4);
	}
	qmi_client_receive(client, NODE, client->number, packet, qmi_write_end(&w));
}

static void
modem(uint32_t to, const void *packet, size_t length)
{
	struct darwin_qmi_client *const client = to == WDS_PORT ? &wds : to == WDA_PORT ? &wda : &dpm;
	struct qmi_message m;
	uint16_t error = 0, size;
	uint32_t number = 0;
	const uint8_t *v;
	char what = '?';

	CHECK(qmi_message_read(&m, packet, length) && m.kind == QMI_REQUEST, "a request");
	if (client == &dpm && m.id == DPM_OPEN_PORT) {
		static const uint8_t port[17] = { 1, 4, 0, 0, 0, 1, 0, 0, 0, 5, 0, 0, 0, 17, 0, 0, 0 };

		what = 'p';
		v = qmi_message_tlv(&m, 0x11, &size);
		CHECK(v != NULL && size == sizeof(port) && memcmp(v, port, size) == 0, "the port, and the IPA's endpoints");
	} else if (client == &wda && m.id == WDA_SET_DATA_FORMAT) {
		what = 'f';
		CHECK(qmi_message_u32(&m, 0x11, &number) && number == 2 && qmi_message_u32(&m, 0x16, &number) && number == 14336, "the format");
	} else if (client == &wds && m.id == WDS_BIND_MUX_DATA_PORT) {
		what = 'b';
	} else if (client == &wds && m.id == WDS_SET_IP_FAMILY) {
		what = 'i';
	} else if (client == &wds && m.id == WDS_START_NETWORK) {
		what = 's';
		error = refusals != 0 ? DATA_NOT_ATTACHED : 0;
		refusals -= refusals != 0;
		v = qmi_message_tlv(&m, 0x14, &size);
		apn[0] = 0;
		if (v != NULL) {
			snprintf(apn, sizeof(apn), "%.*s", size, v);
		}
	} else if (client == &wds && m.id == WDS_GET_SETTINGS) {
		what = 'g';
		CHECK(qmi_message_u32(&m, 0x10, &number) && number == 0xa310, "which of them");
	}
	CHECK(strlen(asked) < sizeof(asked) - 1, "no end of requests");
	asked[strlen(asked)] = what;
	if (!mute) {
		answer(client, &m, error);
	}
}

static void come(struct darwin_qmi_client *c, uint32_t port) { qmi_client_server(c, true, c->service, 1, 0, NODE, port); }
static void go(struct darwin_qmi_client *c) { qmi_client_server(c, false, c->service, 1, 0, NODE, c->number); }

static void
seconds(unsigned n)
{
	for (; n > 0; n--) {
		clock_us += 1000000;
		darwin_wds_advance();
	}
}

static void
begin(unsigned services)
{
	router.ops = (struct darwin_qrtr_ops)DARWIN_QRTR_OPS;
	when_sent = modem;
	CHECK(darwin_wds_start(&router) && ports_open() == services, "%u services", services);
}

static void
end(void)
{
	darwin_wds_stop();
	CHECK(ports_open() == 0 && !darwin_wds_up() && ups == downs && get_string("cellular_ip")[0] == 0, "over, en1 down");
}

#define ASKED(line) do { CHECK(strcmp(asked, line) == 0, "asked \"%s\", not \"%s\"", asked, line); memset(asked, 0, sizeof(asked)); } while (0)

/* as the modem comes up: the session service first, registration late, the packet domain later */
static void
usual(void)
{
	begin(3);
	come(&wds, WDS_PORT);
	seconds(3);
	ASKED("");
	come(&wda, WDA_PORT);
	ASKED("");
	come(&dpm, DPM_PORT);
	ASKED("pfbi");
	seconds(20);
	ASKED("");
	refusals = 2;
	darwin_wds_registered(true);
	ASKED("s");
	seconds(5);
	ASKED("");
	seconds(8);
	ASKED("ssg");
	CHECK(darwin_wds_up() && ups == 1 && address == 0x0a141e28 && get("cellular_data") == 1 && get("cellular_mtu") == 1430, "en1 is up");
	CHECK(strcmp(get_string("cellular_ip"), "10.20.30.40") == 0 && strcmp(get_string("cellular_dns"), "1.1.1.1 8.8.4.4") == 0, "its settings");
	seconds(60);
	darwin_wds_registered(true);
	ASKED("");
	end();
}

/* the port's and the format's services come first, or never */
static void
other_orders(void)
{
	begin(3);
	come(&dpm, DPM_PORT);
	ASKED("p");
	come(&wda, WDA_PORT);
	ASKED("f");
	darwin_wds_registered(true);
	come(&wds, WDS_PORT);
	ASKED("bi");
	seconds(6);
	ASKED("sg");
	end();
	begin(3);
	come(&wds, WDS_PORT);
	darwin_wds_registered(true);
	seconds(19);
	ASKED("");
	seconds(10);
	ASKED("bisg");
	end();
}

static void
endings(void)
{
	uint8_t packet[32];
	struct qmi_writer w;

	begin(3);
	come(&dpm, DPM_PORT);
	come(&wda, WDA_PORT);
	come(&wds, WDS_PORT);
	no_address = true;
	darwin_wds_registered(true);
	seconds(6);
	ASKED("pfbisg");
	CHECK(!darwin_wds_up() && ups == 0, "no address, no session");
	no_address = false;
	seconds(6);
	ASKED("g");
	CHECK(darwin_wds_up(), "now");
	/* the network: "disconnected", and then "connected" of nothing */
	for (unsigned status = WDS_DISCONNECTED; status <= 2; status++) {
		qmi_write_begin(&w, packet, sizeof(packet), QMI_INDICATION, 0, WDS_PACKET_STATUS);
		qmi_write_tlv(&w, 1, status, 2);
		qmi_client_receive(&wds, NODE, WDS_PORT, packet, qmi_write_end(&w));
		CHECK(!darwin_wds_up() && downs == 1 && get("cellular_data") == 0, "ended, once");
	}
	seconds(6);
	ASKED("sg");
	CHECK(darwin_wds_up() && ups == 2, "and up again");
	/* the modem's service goes, and comes again elsewhere */
	go(&wds);
	CHECK(!darwin_wds_up() && downs == 2, "gone");
	seconds(30);
	ASKED("");
	come(&wds, WDS_PORT);
	ASKED("bi");
	seconds(6);
	ASKED("sg");
	/* a modem that answers nothing is not asked without end */
	mute = true;
	go(&wds);
	come(&wds, WDS_PORT);
	seconds(119);
	ASKED("bs");
	seconds(10);
	ASKED("s");
	mute = false;
	end();
}

static void
switches(void)
{
	boot_args = "modem_data_off=1";
	begin(0);
	darwin_wds_registered(true);
	ASKED("");
	end();
	boot_args = "modem_dpm_off=1 modem_wda_off=1 modem_apn=internet.example";
	begin(1);
	come(&wds, WDS_PORT);
	darwin_wds_registered(true);
	seconds(6);
	ASKED("bisg");
	CHECK(strcmp(apn, "internet.example") == 0, "\"%s\"", apn);
	end();
	boot_args = "modem_dpm_off=1 modem_data_nobind=1";
	begin(2);
	come(&wda, WDA_PORT);
	darwin_wds_registered(true);
	come(&wds, WDS_PORT);
	seconds(6);
	ASKED("fsg");
	end();
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "usual", usual }, { "other_orders", other_orders }, { "endings", endings }, { "switches", switches },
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

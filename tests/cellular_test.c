/*
 * The phone on its network (bsd/dev/board/modem/cellular.c) over the network service's client (nas.c): the modem, its other parts, and the time
 * are this test.
 *
 *   cellular_test SCENARIO
 */
#include <unistd.h>
#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#include "modem_service_model.h"
#include "board/qmi_message.h"
#include "board/nas.c"
#include "board/time.h"
static volatile uint64_t clock_us = 1000000;    /* the driver's time is the test's, and its sleep takes none */
static void (*while_asleep)(void);
static void
nap(unsigned ms)
{
	clock_us += ms * 1000ull;
	if (while_asleep != NULL) {
		while_asleep();
	}
	usleep(50);                             /* (the other thread's turn) */
}
#define now_us() clock_us
#define sleep_ms(ms) nap(ms)
#include "board/cellular.c"
#undef sleep_ms

/* ---- the other parts of the modem's driver ------------------------------------------------------------------------------------ */

static bool no_dms, no_gnss, mode_there, data_up, hurried;
static unsigned online_asked, agrees_after, uim_online, sims, datas, gnsses, registered_told, data_steps, gnss_steps, messages, message_steps, voices, voice_steps;

bool darwin_dms_start(struct darwin_qrtr_router *r) { CHECK(r == &router, "ours"); return !no_dms; }
void darwin_dms_stop(void) { mode_there = false; }
bool darwin_dms_there(void) { return mode_there; }
bool darwin_dms_online(void) { return ++online_asked > agrees_after; }
bool darwin_uim_start(struct darwin_qrtr_router *r __unused) { sims++; return true; }
void darwin_uim_stop(void) { sims = 0; }
void darwin_uim_advance(bool online) { CHECK(sims == 1, "open"); uim_online += online; }
bool darwin_wds_start(struct darwin_qrtr_router *r __unused) { datas++; return true; }
void darwin_wds_stop(void) { datas = 0; data_up = false; }
void darwin_wds_registered(bool registered) { registered_told += registered; }
void darwin_wds_advance(void) { data_steps++; }
bool darwin_wds_up(void) { return data_up; }
bool darwin_wms_start(struct darwin_qrtr_router *r __unused) { messages++; return true; }
void darwin_wms_stop(void) { messages = 0; }
void darwin_wms_advance(void) { message_steps++; }
bool darwin_voice_start(struct darwin_qrtr_router *r __unused) { voices++; return true; }
void darwin_voice_stop(void) { voices = 0; }
void darwin_voice_advance(void) { voice_steps++; }
bool darwin_gnss_start(struct darwin_qrtr_router *r __unused) { gnsses++; return !no_gnss; }
void darwin_gnss_stop(void) { gnsses = 0; }
void darwin_gnss_advance(void) { gnss_steps++; }
bool darwin_gnss_hurry(void) { const bool was = hurried; hurried = false; return was; }

/* ---- the network service ---------------------------------------------------------------------------------------------------------- */

static bool network;                            /* it has the phone */

static void
modem(uint32_t to __unused, const void *data, size_t length)
{
	uint8_t packet[128];
	struct qmi_message m;
	struct qmi_writer w;

	CHECK(qmi_message_read(&m, data, length) && (m.id == 0x24 || m.id == 0x4f), "a question");
	qmi_write_begin(&w, packet, sizeof(packet), QMI_RESPONSE, m.transaction, m.id);
	qmi_write_result(&w, 0, 0);
	if (m.id == 0x24) {
		const uint8_t serving[] = { network ? 1 : 2, 1, 1, 1, 1, 8 }, plmn[] = { 262 & 0xff, 262 >> 8, 2, 0, 4, 'T', 'e', 's', 't' };

		qmi_write_open(&w, 0x01);
		qmi_write_bytes(&w, serving, sizeof(serving));
		qmi_write_close(&w);
		if (network) {
			qmi_write_open(&w, 0x12);
			qmi_write_bytes(&w, plmn, sizeof(plmn));
			qmi_write_close(&w);
		}
	} else if (network) {
		qmi_write_open(&w, 0x14);       /* LTE: RSSI, RSRQ, RSRP, SNR */
		qmi_write_number(&w, 0xb0, 1);
		qmi_write_number(&w, 0xf6, 1);
		qmi_write_number(&w, (uint16_t)-104, 2);
		qmi_write_number(&w, 0, 2);
		qmi_write_close(&w);
	}
	nas_receive(&nas, NODE, MODEM_PORT, packet, qmi_write_end(&w));
}

/* the life of the modem, by its clock: its services after 3 s, the network after 20, the data after 25 */
static uint64_t services_at = 4000000, network_at = 21000000, data_at = 26000000;
static void
life(void)
{
	if (clock_us >= services_at && !nas.connected && nas_opened) {
		mode_there = true;
		nas_server(&nas, true, 3, 1, 0, NODE, MODEM_PORT);
	}
	network = clock_us >= network_at;
	data_up = datas != 0 && clock_us >= data_at;
}

static void
begin(void)
{
	router.ops = (struct darwin_qrtr_ops)DARWIN_QRTR_OPS;
	when_sent = modem;
	while_asleep = life;
}

static void
end(void)
{
	darwin_cellular_stop();
	CHECK(ports_open() == 0 && sims == 0 && datas == 0 && gnsses == 0 && !mode_there, "all of it is over");
	CHECK(get("cellular_up") == 0 && get("cellular_registered") == 0 && get_string("cellular_operator")[0] == 0, "and said so");
}

static void
usual(void)
{
	char words[100];

	begin();
	agrees_after = 1;
	CHECK(darwin_cellular_start(&router, true), "%s", told);
	CHECK(online_asked == 2 && uim_online > 10 && registered_told >= 1 && clock_us >= data_at && clock_us < data_at + 2000000,
	    "asked %u times, over at %llu", online_asked, (unsigned long long)clock_us);
	CHECK(sims == 0 && datas == 1 && gnsses == 1, "the SIM is done with, the others stay");
	CHECK(get("cellular_up") == 1 && get("cellular_registered") == 1 && get("cellular_bars") == 3 && get("cellular_radio") == 8 &&
	    (int)get("cellular_dbm") == -104 && strcmp(get_string("cellular_operator"), "Test") == 0, "%u bars", get("cellular_bars"));
	CHECK(strcmp(darwin_cellular_words(words, sizeof(words)), "NAS there, REGISTERED, 3 bars (-104 dBm, LTE)") == 0, "%s", words);
	end();
}

static void
no_network(void)
{
	begin();
	network_at = ~0ull;
	CHECK(darwin_cellular_start(&router, false), "the service is there");
	CHECK(clock_us >= 91000000 && clock_us < 93000000 && datas == 0 && get("cellular_bars") == 0, "90 s, and no session kept: %llu",
	    (unsigned long long)clock_us);
	end();
}

static void
no_data(void)
{
	begin();
	data_at = ~0ull;
	boot_args = "modem_data_wait=10";
	CHECK(darwin_cellular_start(&router, true) && clock_us > 31000000 && clock_us < 34000000, "10 s more: %llu", (unsigned long long)clock_us);
	end();
	boot_args = "modem_data_off=1 modem_online=0";
	online_asked = 0;
	CHECK(darwin_cellular_start(&router, true) && online_asked == 0, "not waited for, and not asked to go online");
	end();
}

static void
no_service(void)
{
	begin();
	services_at = ~0ull;
	CHECK(!darwin_cellular_start(&router, true) && online_asked == 0 && get("cellular_up") == 0, "no network service");
	end();
	no_dms = true;
	CHECK(!darwin_cellular_start(&router, true) && strstr(told, "no port for DMS") != NULL, "%s", told);
	end();
	no_dms = false;
	no_ports = true;
	CHECK(!darwin_cellular_start(&router, true) && strstr(told, "no port for NAS") != NULL, "%s", told);
	no_ports = false;
	no_gnss = true;
	services_at = clock_us;
	network_at = data_at = 0;
	CHECK(darwin_cellular_start(&router, true) && strstr(told, "no port for LOC") != NULL, "less, but it goes: %s", told);
	end();
}

static void
wait_for(volatile unsigned *what, unsigned number)
{
	for (unsigned i = 0; i < 20000 && __atomic_load_n(what, __ATOMIC_SEQ_CST) < number; i++) {
		usleep(100);
	}
	CHECK(*what >= number, "in time: %u", *what);
}

static void
watch(void)
{
	unsigned before;

	begin();
	CHECK(darwin_cellular_start(&router, true), "up");
	before = nas_polls;
	gnss_steps = 0;
	darwin_cellular_watch();
	wait_for(&nas_polls, before + 3);
	hurried = true;
	wait_for(&gnss_steps, 4);
	end();
	before = nas_polls;
	usleep(20000);
	CHECK(nas_polls == before && !watch_runs, "nobody asks any more");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "usual", usual }, { "no_network", no_network }, { "no_data", no_data }, { "no_service", no_service }, { "watch", watch },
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

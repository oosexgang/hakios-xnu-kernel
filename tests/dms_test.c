/*
 * The modem put online (bsd/dev/board/modem/dms.c): its device management service is this test, with a mode of its own.
 *
 *   dms_test SCENARIO
 */
#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#include "modem_service_model.h"
#include "board/qmi_client.c"
/* the driver's waits are as long as it asks for, and take no time */
static unsigned slept;
static void (*while_asleep)(void);
static void
nap(unsigned ms)
{
	slept += ms;
	if (while_asleep != NULL) {
		while_asleep();
	}
}
#include "board/time.h"
#define sleep_ms(ms) nap(ms)
#include "board/dms.c"

static unsigned mode = 3;                       /* offline */
static bool deaf, stubborn;
static uint16_t last_set;                       /* the transaction of the last request for a mode */

static void
answer(uint16_t transaction, uint16_t id, uint16_t error)
{
	uint8_t packet[64];
	struct qmi_writer w;

	qmi_write_begin(&w, packet, sizeof(packet), QMI_RESPONSE, transaction, id);
	qmi_write_result(&w, error != 0, error);
	if (id == DMS_GET_OPERATING_MODE) {
		qmi_write_tlv(&w, 1, mode, 1);
	}
	qmi_client_receive(&dms, NODE, MODEM_PORT, packet, qmi_write_end(&w));
}

static void
service(uint32_t to, const void *data, size_t length)
{
	struct qmi_message m;
	uint64_t wanted = 99;

	CHECK(to == MODEM_PORT && qmi_message_read(&m, data, length) && m.kind == QMI_REQUEST, "a request");
	if (m.id == DMS_GET_OPERATING_MODE) {
		answer(m.transaction, m.id, 0);
		return;
	}
	CHECK(m.id == DMS_SET_OPERATING_MODE && qmi_message_number(&m, 1, 1, &wanted), "a mode");
	last_set = m.transaction;
	if (deaf) {
		return;
	}
	if (stubborn) {
		answer(m.transaction, m.id, 3);
	} else if (mode == 3 && wanted == DMS_ONLINE) {
		answer(m.transaction, m.id, DMS_NOT_FROM_OFFLINE);
	} else {
		mode = (unsigned)wanted;
		answer(m.transaction, m.id, 0);
	}
}

static void
begin(void)
{
	router.ops = (struct darwin_qrtr_ops)DARWIN_QRTR_OPS;
	CHECK(!darwin_dms_there() && !darwin_dms_online(), "no modem");
	CHECK(darwin_dms_start(&router) && looked_up == 2 && !darwin_dms_there() && !darwin_dms_online() && sent_count == 0, "not there yet");
	qmi_client_server(&dms, true, 2, 1, 0, NODE, MODEM_PORT);
	CHECK(darwin_dms_there(), "there");
	when_sent = service;
}

static void
end(void)
{
	darwin_dms_stop();
	CHECK(ports_open() == 0 && !darwin_dms_there(), "over");
}

static void
online(void)
{
	begin();
	CHECK(darwin_dms_online() && mode == 0, "by way of low power");
	CHECK(strstr(told, "MODE IS 3 (OFFLINE)") && strstr(told, "MODE IS 1 (LOW POWER)") && slept == 2000, "%u ms: %s", slept, told);
	slept = sent_count = 0;
	mode = 1;
	CHECK(darwin_dms_online() && mode == 0 && sent_count == 2 && slept == 0, "straight");
	end();
}

static void
refused(void)
{
	begin();
	stubborn = true;
	CHECK(!darwin_dms_online() && sent_count == 2, "no long way for another error: %u", sent_count);
	CHECK(strstr(told, "THE MODEM REFUSES (result 1, error 3)") != NULL, "%s", told);
	end();
}

/* answers that are none to what is asked, while it is waited for */
static void
strays(void)
{
	if (slept > 3) {
		return;
	}
	answer((uint16_t)(last_set - 1), DMS_GET_OPERATING_MODE, 0);
	answer((uint16_t)(last_set - 2), DMS_SET_OPERATING_MODE, 0);
}

static void
silence(void)
{
	begin();
	deaf = true;
	while_asleep = strays;
	CHECK(!darwin_dms_online() && slept == 5000 && strstr(told, "NO ANSWER") != NULL, "%u ms", slept);
	/* the old answer comes after all, and is nobody's */
	while_asleep = NULL;
	answer(last_set, DMS_SET_OPERATING_MODE, DMS_NOT_FROM_OFFLINE);
	sent_count = 0;
	CHECK(!darwin_dms_online() && sent_count == 2, "nor is its error another's: %u", sent_count);
	deaf = false;
	CHECK(darwin_dms_online(), "at last");
	end();
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "online", online }, { "refused", refused }, { "silence", silence },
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

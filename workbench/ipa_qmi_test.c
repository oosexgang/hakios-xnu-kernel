/*
 * The IPA's handshake with the modem (drivers/board/ipa_qmi.c): what the modem is asked, what it is told, and when.
 *
 *   ipa_qmi_test SCENARIO
 */
#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define MODEM_HAS_FILES
#include "modem_service_model.h"
#include "board/ipa_qmi.c"

uint8_t *
darwin_mpss_file(const char *name __unused, uint64_t *size __unused)
{
	return NULL;
}

#define MEMORY_AT       0x800u          /* where the phone's register says the local memory begins */

static void
begin(const char *arguments)
{
	boot_args = arguments;
	CHECK(darwin_ipa_qmi_start(&router, MEMORY_AT) && offered_service == 0x31 && offered_instance == 0x101 && looked_up == 0x31,
	    "our service offered, and the modem's asked for");
}

static void
the_modems_service(bool there)
{
	sent_count = 0;
	ipa_client_server(NULL, there, IPA_QMI_SERVICE, 1, 2, NODE, MODEM_PORT);
}

/* the modem's answer to the INIT_DRIVER of that transaction */
static void
answered(uint16_t transaction, bool accepted)
{
	uint8_t packet[14];
	struct qmi_writer w;

	qmi_write_begin(&w, packet, sizeof(packet), QMI_RESPONSE, transaction, IPA_QMI_INIT_DRIVER);
	qmi_write_result(&w, accepted ? 0 : 1, accepted ? 0 : 3);
	sent_count = 0;
	ipa_client_receive(NULL, NODE, MODEM_PORT, packet, qmi_write_end(&w));
}

/* a request of the modem's to our service */
static void
asked(uint16_t id, const uint8_t *rules, size_t length)
{
	static uint8_t packet[16384];
	struct qmi_writer w;

	qmi_write_begin(&w, packet, sizeof(packet), QMI_REQUEST, 0x0905, id);
	if (rules != NULL) {
		qmi_write_open(&w, IPA_TLV_RULES);
		qmi_write_bytes(&w, rules, length);
		qmi_write_close(&w);
	}
	sent_count = 0;
	ipa_host_receive(NULL, NODE, 0x31, packet, qmi_write_end(&w));
}

static bool
is(const struct sent *s, uint8_t kind, uint16_t transaction, uint16_t id)
{
	struct qmi_message m;
	uint16_t result = 9, error = 9;

	return qmi_message_read(&m, s->data, s->length) && m.kind == kind && m.transaction == transaction && m.id == id &&
	       qmi_message_result(&m, &result, &error) && result == 0 && error == 0;
}

/* the request to initialize, byte for byte as a redwood's modem has accepted it; and what the switches change of it */
static void
the_request(void)
{
	static const uint8_t wanted[] = {
		0, 1, 0, 0x21, 0, 0x93, 0,
		0x10, 4, 0, 3, 0, 0, 0,
		0x11, 8, 0, 0x88, 0x0e, 0, 0, 0xc7, 0x10, 0, 0,
		0x12, 8, 0, 0x08, 0x0d, 0, 0, 7, 0, 0, 0,
		0x13, 8, 0, 0x08, 0x0e, 0, 0, 7, 0, 0, 0,
		0x14, 4, 0, 0x08, 0x0b, 0, 0,
		0x15, 4, 0, 0x08, 0x0c, 0, 0,
		0x16, 8, 0, 0xd8, 0x2f, 0, 0, 0, 8, 0, 0,
		0x17, 4, 0, 16, 0, 0, 0,
		0x19, 8, 0, 0xd0, 0x12, 0, 0, 0x8f, 0x1d, 0, 0,
		0x1b, 8, 0, 0x88, 0x0c, 0, 0, 7, 0, 0, 0,
		0x1c, 8, 0, 0x88, 0x0d, 0, 0, 7, 0, 0, 0,
		0x1d, 4, 0, 0x88, 0x0a, 0, 0,
		0x1e, 4, 0, 0x88, 0x0b, 0, 0,
		0x1f, 4, 0, 0, 0x25, 0, 0,
		0x20, 4, 0, 0x30, 0, 0, 0,
		0x21, 4, 0, 0xb0, 0x2f, 0, 0,
		0x22, 4, 0, 0x20, 0, 0, 0,
	};
	struct qmi_message m;
	uint64_t number = 9;
	uint16_t size;

	begin("");
	the_modems_service(true);
	CHECK(sent_count == 2 && sent[0].length == sizeof(wanted) && memcmp(sent[0].data, wanted, sizeof(wanted)) == 0, "%zu bytes",
	    sent[0].length);
	CHECK(sent[1].length == 7 && sent[1].data[1] == 0x7e && sent[1].data[3] == 0xff && sent[1].data[4] == 0x7f, "and the probe");
	boot_args = "modem_ipa_routes=5 modem_ipa_skip_uc=1 modem_ipa_no_probe=1";
	the_modems_service(true);
	CHECK(sent_count == 1 && qmi_message_read(&m, sent[0].data, sent[0].length) && m.transaction == 2, "again, and no probe");
	CHECK(qmi_message_number(&m, 0x18, 1, &number) && number == 1, "the microcontroller is there");
	CHECK(qmi_message_tlv(&m, 0x1c, &size)[4] == 4, "five routes: 0 to 4");
	/* another instance's service is not the one */
	sent_count = 0;
	ipa_client_server(NULL, true, IPA_QMI_SERVICE, 1, 1, NODE, MODEM_PORT);
	CHECK(sent_count == 0, "not the modem's");
	ipa_transaction = 0xffff;
	the_modems_service(true);
	CHECK(ipa_transaction == 1, "a transaction is never 0");
	darwin_ipa_qmi_stop();
	CHECK(ports_open() == 0, "over");
	boot_args = "modem_no_ipa_qmi=1";
	CHECK(!darwin_ipa_qmi_start(&router, MEMORY_AT) && ports_open() == 0, "or not begun");
}

/*
 * The modem's service comes and is asked to initialize its driver; it goes and comes back, and is asked again. The answer to the
 * first, accepting it, comes late, after the second was sent: it is not the answer to the second, which the modem has not given yet --
 * the modem is not told that the IPA is all set up before its driver has taken the layout it was sent last.
 */
static void
a_late_answer(void)
{
	uint16_t first;

	begin("");
	the_modems_service(true);
	first = ipa_transaction;
	the_modems_service(false);
	answered(first, true);
	CHECK(!ipa_driver_ready, "nobody is there to have answered");
	the_modems_service(true);
	CHECK(ipa_transaction != first, "the second request is another transaction");
	asked(IPA_QMI_INDICATION_REGISTER, NULL, 0);
	CHECK(sent_count == 1 && is(&sent[0], QMI_RESPONSE, 0x0905, IPA_QMI_INDICATION_REGISTER), "registered, and not told yet");
	answered(first, true);
	CHECK(!ipa_driver_ready && sent_count == 0, "the first's answer is not the second's");
	answered(ipa_transaction, true);
	CHECK(sent_count == 1 && is(&sent[0], QMI_INDICATION, 0, IPA_QMI_INIT_COMPLETE) && sent[0].to == 0x31, "the second's is: told");
	asked(IPA_QMI_DRIVER_INIT_COMPLETE, NULL, 0);
	CHECK(sent_count == 1, "told once");
	/* a service that is told of again while it is there is asked again: its answer, not the last one's, decides */
	the_modems_service(true);
	CHECK(!ipa_driver_ready, "asked again: nothing of the last answer kept");
	answered(ipa_transaction, false);
	CHECK(!ipa_driver_ready && sent_count == 0 && strstr(told, "REFUSES our INIT_DRIVER (result 1, error 3)") != NULL, "a refusal");
	darwin_ipa_qmi_stop();
}

/* the filter rules: the ids of as many as there may be, and lists that are not what they say */
static void
filter_rules(void)
{
	static uint8_t list[1 + 65 * IPA_RULE_SIZE];
	struct qmi_message m;
	const uint8_t *ids;
	uint16_t size = 0;

	begin("");
	for (unsigned r = 0; r < 65; r++) {
		list[1 + r * IPA_RULE_SIZE + IPA_RULE_ID_AT] = (uint8_t)(r + 1);
		list[1 + r * IPA_RULE_SIZE + IPA_RULE_ID_AT + 3] = 0x40;
	}
	list[0] = 64;
	asked(IPA_QMI_INSTALL_FILTER_RULE, list, 1 + 64 * IPA_RULE_SIZE);
	CHECK(sent_count == 1 && is(&sent[0], QMI_RESPONSE, 0x0905, IPA_QMI_INSTALL_FILTER_RULE), "answered");
	CHECK(qmi_message_read(&m, sent[0].data, sent[0].length) && (ids = qmi_message_tlv(&m, IPA_TLV_RULE_IDS, &size)) != NULL &&
	    size == 1 + 4 * 64 && ids[0] == 64 && ids[1] == 1 && ids[4] == 0x40 && ids[1 + 4 * 63] == 64, "with every id");
	list[0] = 65;
	asked(IPA_QMI_INSTALL_FILTER_RULE, list, sizeof(list));
	CHECK(sent_count == 1 && sent[0].length == 14 && is(&sent[0], QMI_RESPONSE, 0x0905, IPA_QMI_INSTALL_FILTER_RULE), "more than that");
	list[0] = 3;
	asked(IPA_QMI_INSTALL_FILTER_RULE, list, 1 + 2 * IPA_RULE_SIZE);
	CHECK(sent[0].length == 14 && strstr(told, "(3, 347 bytes) are not of the shape") != NULL, "fewer than it says");
	asked(IPA_QMI_INSTALL_FILTER_RULE, NULL, 0);
	CHECK(sent_count == 1 && sent[0].length == 14, "none at all");
	asked(IPA_QMI_CONFIG, NULL, 0);
	CHECK(sent_count == 1 && is(&sent[0], QMI_RESPONSE, 0x0905, IPA_QMI_CONFIG), "the configuration: success");
	/* an answer, and half a header, are not requests */
	sent_count = 0;
	ipa_host_receive(NULL, NODE, 0x31, "\2\1\0\x27\0\0\0", 7);
	ipa_host_receive(NULL, NODE, 0x31, "\0\1\0", 3);
	CHECK(sent_count == 0, "not answered");
	darwin_ipa_qmi_stop();
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "the_request", the_request }, { "a_late_answer", a_late_answer }, { "filter_rules", filter_rules },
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

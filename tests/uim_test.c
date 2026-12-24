/*
 * The SIM seen to (bsd/dev/board/modem/uim.c): the modem's two services and the card are this test.
 *
 *   uim_test SCENARIO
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
#include "board/uim.c"

#define NAS_PORT        0x78u
static const uint8_t aid[12] = { 0xa0, 0, 0, 0, 0x87, 0x10, 2, 1, 2, 3, 4, 5 };

/* the card: in which physical slot (0: none), which of them logical slot 1 is, and whether its application is the primary one */
static unsigned in_slot, logical = 1;
static bool provisioned, refuse_provisioning;
static unsigned questions, switches, provisionings, registrations, looks;

/* a card's status as the modem has it, into V: its length */
static size_t
status(uint8_t *v)
{
	struct qmi_writer w = { .to = v, .room = 256 };

	qmi_write_number(&w, provisioned ? 0x0000 : 0xffff, 2);
	for (unsigned i = 0; i < 3; i++) {
		qmi_write_number(&w, 0xffff, 2);
	}
	qmi_write_number(&w, 2, 1);
	for (unsigned slot = 1; slot <= 2; slot++) {
		/* (logical slot 1 is shown first: the physical one it is pointed at; the other is the other) */
		const unsigned physical = slot == 1 ? logical : 3 - logical;
		const bool here = in_slot == physical;

		qmi_write_number(&w, here ? 1 : 2, 1);
		qmi_write_number(&w, 0, 4);
		qmi_write_number(&w, here, 1);
		if (here) {
			qmi_write_number(&w, UIM_APP_USIM, 1);
			qmi_write_number(&w, slot == 1 && !provisioned ? UIM_APP_DETECTED : UIM_APP_READY, 1);
			qmi_write_number(&w, 0, 4);
			qmi_write_number(&w, sizeof(aid), 1);
			qmi_write_bytes(&w, aid, sizeof(aid));
			qmi_write_number(&w, 0x0a030a030300, 7);
		}
	}
	CHECK(!w.full, "room");
	return w.at;
}

static void
answer(struct darwin_qmi_client *client, const struct qmi_message *m, uint16_t error, const void *value, size_t size)
{
	uint8_t packet[400];
	struct qmi_writer w;

	qmi_write_begin(&w, packet, sizeof(packet), QMI_RESPONSE, m->transaction, m->id);
	qmi_write_result(&w, error != 0, error);
	if (value != NULL) {
		qmi_write_open(&w, 0x10);
		qmi_write_bytes(&w, value, size);
		qmi_write_close(&w);
	}
	qmi_client_receive(client, NODE, client->number, packet, qmi_write_end(&w));
}

static void
modem(uint32_t to, const void *data, size_t length)
{
	struct qmi_message m;
	uint8_t value[256];
	uint64_t number = 0;
	uint32_t physical = 0;
	uint16_t size = 0;
	const uint8_t *v;

	CHECK(qmi_message_read(&m, data, length) && m.kind == QMI_REQUEST, "a request");
	if (to == NAS_PORT) {
		if (m.id == NAS_INITIATE_NETWORK_REGISTER) {
			CHECK(qmi_message_number(&m, 1, 1, &number) && number == 1, "automatically");
			registrations++;
		}
		looks += m.id == NAS_GET_SYSTEM_INFO;
		answer(&selection, &m, 0, NULL, 0);
		return;
	}
	switch (m.id) {
	case UIM_GET_CARD_STATUS:
		questions++;
		answer(&uim, &m, 0, value, status(value));
		break;
	case UIM_SWITCH_SLOT:
		CHECK(qmi_message_number(&m, 1, 1, &number) && number == 1 && qmi_message_u32(&m, 2, &physical) && physical == in_slot,
		    "logical slot 1 to the card's: %u", physical);
		switches++;
		logical = physical;
		answer(&uim, &m, 0, NULL, 0);
		break;
	case UIM_CHANGE_PROVISIONING_SESSION:
		v = qmi_message_tlv(&m, 0x10, &size);
		CHECK(qmi_message_number(&m, 1, 2, &number) && number == 0x0100 && v != NULL && size == 2 + sizeof(aid) && v[0] == 1 &&
		    v[1] == sizeof(aid) && memcmp(v + 2, aid, sizeof(aid)) == 0, "the application of slot 1, activated");
		provisionings++;
		provisioned = !refuse_provisioning;
		answer(&uim, &m, refuse_provisioning ? 3 : 0, NULL, 0);
		break;
	default:
		CHECK(0, "message %#x", m.id);
	}
}

static void
begin(void)
{
	router.ops = (struct darwin_qrtr_ops)DARWIN_QRTR_OPS;
	when_sent = modem;
	CHECK(darwin_uim_start(&router) && ports_open() == 2, "two services");
	darwin_uim_advance(true);
	CHECK(sent_count == 0, "not there");
	qmi_client_server(&uim, true, UIM_SERVICE, 1, 0, NODE, MODEM_PORT);
	qmi_client_server(&selection, true, NAS_SERVICE, 1, 0, NODE, NAS_PORT);
}

/* so many seconds of the modem's thread */
static void
seconds(unsigned n, bool online)
{
	for (; n > 0; n--) {
		darwin_uim_advance(online);
		clock_us += 1000000;
	}
}

static void
second_slot(void)
{
	in_slot = 2;
	begin();
	seconds(2, true);
	CHECK(questions == 0, "a moment");
	seconds(2, true);
	CHECK(questions == 1 && switches == 1 && registrations == 1 && provisionings == 0, "the card found in slot 2, and switched to");
	seconds(7, true);
	CHECK(questions == 2 && switches == 1 && provisionings == 1 && registrations == 2, "its application named: %u %u %u", questions,
	    provisionings, registrations);
	seconds(4, true);
	CHECK(registrations == 3, "the network asked for again");
	seconds(30, true);
	CHECK(switches == 1 && provisionings == 1 && registrations == 3 && looks == 3, "each once, and the service looked at: %u", looks);
	darwin_uim_stop();
	CHECK(ports_open() == 0, "over");
}

static void
first_slot(void)
{
	in_slot = 1;
	refuse_provisioning = true;
	begin();
	seconds(39, false);
	CHECK(questions == 0, "not online yet");
	seconds(5, false);
	CHECK(questions == 1 && provisionings == 1 && switches == 0 && registrations == 1, "asked all the same: %u", questions);
	refuse_provisioning = false;
	seconds(10, false);
	CHECK(provisionings == 2 && registrations == 1, "refused once, and asked again");
	seconds(4, false);
	CHECK(registrations == 2 && strstr(told, "SLOT 1: THE CARD IS PRESENT") != NULL && strstr(told, "SLOT 2: THE CARD IS ERROR") != NULL,
	    "%s", told);
	darwin_uim_stop();
}

static void
no_card(void)
{
	begin();
	seconds(30, true);
	CHECK(questions == 3 && switches == 0 && provisionings == 0, "nothing to do: %u", questions);
	darwin_uim_stop();
	boot_args = "modem_sim_probe_off=1";
	CHECK(darwin_uim_start(&router) && ports_open() == 0, "switched off");
	seconds(50, true);
	CHECK(questions == 3, "and not asked");
	boot_args = "modem_sim_switch_off=1";
	in_slot = 2;
	CHECK(darwin_uim_start(&router), "again");
	qmi_client_server(&uim, true, UIM_SERVICE, 1, 0, NODE, MODEM_PORT);
	qmi_client_server(&selection, true, NAS_SERVICE, 1, 0, NODE, NAS_PORT);
	seconds(5, true);
	CHECK(questions == 4 && switches == 0, "the slots left as they are");
	darwin_uim_stop();
}

/* a status that is shorter than it says, at every byte, in memory of exactly its size */
static void
cut_short(void)
{
	uint8_t value[256];
	struct uim_cards cards;
	size_t whole;

	in_slot = 1;
	whole = status(value);
	for (size_t n = 9; n <= whole; n++) {
		uint8_t *const exact = malloc(n);

		memcpy(exact, value, n);
		cards = uim_cards_read(exact, (uint16_t)n);
		CHECK(cards.aid == NULL || (cards.aid >= exact && cards.aid + cards.aid_size <= exact + n), "its name lies in it, %zu", n);
		CHECK((cards.aid != NULL) == (n >= 9 + 6 + 7 + sizeof(aid) + 7), "an application whole or not at all, %zu", n);
		free(exact);
		told[0] = 0;
	}
	memset(value, 0xff, sizeof(value));
	cards = uim_cards_read(value, 60);
	CHECK(cards.aid == NULL && cards.ready_slot == 0, "255 slots of 255 applications");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "second_slot", second_slot }, { "first_slot", first_slot }, { "no_card", no_card }, { "cut_short", cut_short },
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

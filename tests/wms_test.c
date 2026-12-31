/*
 * Text messages (bsd/dev/board/modem/wms.c): the modem's messaging service, with a memory of its own, and the program that takes the
 * messages are this test.
 *
 *   wms_test SCENARIO
 */
#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#include "modem_service_model.h"
#include "board/qmi_client.c"
#include "board/time.h"
static uint64_t clock_us = 1000000;
#define now_us() clock_us
#include "board/wms.c"
#include "phone_sysctl_model.h"

/* ---- the modem ------------------------------------------------------------------------------------------------- */

static struct { bool here; uint32_t length; uint8_t raw[200]; } memory[64];
static bool keeps_nothing, not_ready, silent;
static uint8_t routes[2 + 5 * 4], acknowledged[8];
static unsigned lists, reads, deletes, routes_set, acknowledgements;
static uint8_t went[200];                       /* the last message to send: its format, its length, its bytes */
static uint16_t went_size, send_error;

/* (answers wait until the driver has let go of its lock, as they do on the link) */
static struct { size_t length; uint8_t data[1200]; } answers_waiting[64];
static unsigned first_waiting, waiting;

static void
say_back(struct qmi_writer *w)
{
	CHECK(waiting - first_waiting < 64, "too many answers");
	answers_waiting[waiting % 64].length = qmi_write_end(w);
	memcpy(answers_waiting[waiting % 64].data, w->to, answers_waiting[waiting % 64].length);
	waiting++;
}

static void
deliver(void)
{
	while (first_waiting != waiting) {
		const unsigned i = first_waiting++ % 64;

		qmi_client_receive(&wms, NODE, MODEM_PORT, answers_waiting[i].data, answers_waiting[i].length);
	}
}

static void
modem(uint32_t to, const void *data, size_t length)
{
	uint8_t packet[1200];
	struct qmi_message m;
	struct qmi_writer w;
	uint16_t size, error = 0;
	const uint8_t *value;
	uint64_t index = 0;

	CHECK(to == MODEM_PORT && qmi_message_read(&m, data, length) && m.kind == QMI_REQUEST, "a request");
	if (silent) {
		return;
	}
	qmi_write_begin(&w, packet, sizeof(packet), QMI_RESPONSE, m.transaction, m.id);
	value = qmi_message_tlv(&m, 0x01, &size);
	switch (m.id) {
	case WMS_EVENT_REPORT:
		error = not_ready ? 0x30 : 0;
		break;
	case WMS_SET_ROUTES:
		CHECK(value != NULL && size == sizeof(routes), "five routes: %u", size);
		memcpy(routes, value, sizeof(routes));
		routes_set++;
		error = not_ready ? 0x30 : keeps_nothing && routes[5] == 1 ? 0x11 : 0;
		break;
	case WMS_LIST:
		lists++;
		CHECK(value != NULL && size == 1 && value[0] == 1, "the modem's own memory");
		/* (as the phone's own modem: a tag is wanted) */
		error = not_ready ? 0x30 : qmi_message_number(&m, 0x11, 1, &index) ? 0 : 0x11;
		break;
	case WMS_RAW_READ:
		reads++;
		CHECK(value != NULL && size == 5 && value[0] == 1, "one of its messages");
		index = qmi_number(value + 1, 4);
		error = index < 64 && memory[index].here ? 0 : 0x32;
		break;
	case WMS_DELETE:
		deletes++;
		CHECK(qmi_message_number(&m, 0x10, 4, &index) && index < 64 && memory[index].here && value[0] == 1, "one it has");
		memory[index].here = false;
		break;
	case WMS_SEND_ACK:
		acknowledgements++;
		CHECK(value != NULL && size == 6, "%u", size);
		memcpy(acknowledged, value, 6);
		break;
	case WMS_RAW_SEND:
		CHECK(value != NULL && size <= sizeof(went), "%u", size);
		memcpy(went, value, size);
		went_size = size;
		error = send_error;
		break;
	default:
		CHECK(0, "message %#x", m.id);
	}
	qmi_write_result(&w, error != 0, error);
	if (m.id == WMS_LIST && error == 0) {
		unsigned count = 0;

		for (unsigned i = 0; i < 64; i++) {
			count += memory[i].here && (i & 1) == index;
		}
		qmi_write_open(&w, 0x01);
		qmi_write_number(&w, count + 1, 4);
		qmi_write_number(&w, 63, 4);            /* one of ours that went: not for the program */
		qmi_write_number(&w, 2, 1);
		for (unsigned i = 0; i < 64; i++) {
			if (memory[i].here && (i & 1) == index) {
				qmi_write_number(&w, i, 4);
				qmi_write_number(&w, i & 1, 1);
			}
		}
		qmi_write_close(&w);
	} else if (m.id == WMS_RAW_READ && error == 0) {
		qmi_write_open(&w, 0x01);
		qmi_write_number(&w, 1, 1);
		qmi_write_number(&w, WMS_FORMAT_3GPP, 1);
		qmi_write_number(&w, memory[index].length, 2);
		qmi_write_bytes(&w, memory[index].raw, memory[index].length);
		qmi_write_close(&w);
	} else if (m.id == WMS_RAW_SEND && error != 0) {
		qmi_write_tlv(&w, 0x12, 0x8f << 16 | 38, 3);
	}
	say_back(&w);
}

/* a message in the modem's memory: a message centre's address of three bytes, then LENGTH bytes that begin with FIRST */
static void
message_at(unsigned index, uint8_t first, unsigned length)
{
	memory[index].here = true;
	memory[index].length = 4 + length;
	memcpy(memory[index].raw, "\x03\x91\x83\xf0", 4);
	for (unsigned i = 0; i < length; i++) {
		memory[index].raw[4 + i] = (uint8_t)(first + i);
	}
}

static void
told_of_stored(unsigned index)
{
	uint8_t packet[64];
	struct qmi_writer w;

	qmi_write_begin(&w, packet, sizeof(packet), QMI_INDICATION, 0, WMS_EVENT_REPORT);
	qmi_write_open(&w, 0x10);
	qmi_write_number(&w, 1, 1);
	qmi_write_number(&w, index, 4);
	qmi_write_close(&w);
	say_back(&w);
	deliver();
}

static void
handed_over(uint32_t transaction, uint8_t wants_word, uint8_t first)
{
	uint8_t packet[64];
	struct qmi_writer w;

	qmi_write_begin(&w, packet, sizeof(packet), QMI_INDICATION, 0, WMS_EVENT_REPORT);
	qmi_write_open(&w, 0x11);
	qmi_write_number(&w, wants_word, 1);
	qmi_write_number(&w, transaction, 4);
	qmi_write_number(&w, WMS_FORMAT_3GPP, 1);
	qmi_write_number(&w, 4, 2);
	qmi_write_number(&w, first, 4);
	qmi_write_close(&w);
	say_back(&w);
	deliver();
}

/* ---- the program ------------------------------------------------------------------------------------------------- */

/* the message after AFTER: its sequence, 0 for none */
static uint32_t
next_message(uint32_t after, struct darwin_sms_message *message)
{
	size_t got = 0;

	memset(message, 0, sizeof(*message));
	CHECK(program(sms_in_sysctl, &after, 4, message, sizeof(*message), &got) == 0 && (got == 0 || got == sizeof(*message)), "%zu", got);
	return message->sequence;
}

static int
done(uint32_t sequence)
{
	const int error = program(sms_done_sysctl, &sequence, 4, NULL, 0, NULL);

	deliver();
	return error;
}

static void
begin(void)
{
	router.ops = (struct darwin_qrtr_ops)DARWIN_QRTR_OPS;
	when_sent = modem;
	CHECK(darwin_wms_start(&router) && looked_up == 5 && sent_count == 0, "not there yet");
	qmi_client_server(&wms, true, 5, 1, 0, NODE, MODEM_PORT);
	deliver();
}

static void
end(void)
{
	darwin_wms_stop();
	CHECK(ports_open() == 0, "over");
}

/* one that was there before, and one that comes: each given once it is asked for, and deleted once it is taken */
static void
stored(void)
{
	struct darwin_sms_message m;

	message_at(7, 0x40, 20);
	begin();
	CHECK(routes_set == 1 && routes[0] == 5 && routes[1] == 0, "five routes");
	for (unsigned c = 0; c < 5; c++) {
		CHECK(routes[2 + 4 * c] == 0 && routes[3 + 4 * c] == c && routes[4 + 4 * c] == (c != 2) && routes[5 + 4 * c] == 1,
		    "class %u is kept, the SIM's on the SIM", c);
	}
	CHECK(next_message(0, &m) == 1 && m.length == 20 && m.tpdu[0] == 0x40 && m.tpdu[19] == 0x53, "without the message centre");
	CHECK(next_message(1, &m) == 0, "one");
	message_at(9, 0x80, 164);
	told_of_stored(9);
	told_of_stored(9);
	CHECK(next_message(1, &m) == 2 && m.length == 164 && next_message(2, &m) == 0 && reads == 2, "once, though told twice: %u", reads);
	CHECK(next_message(0, &m) == 1, "still there until it is taken");
	CHECK(deletes == 0 && done(1) == 0 && deletes == 1 && !memory[7].here && memory[9].here, "the one");
	CHECK(next_message(0, &m) == 2 && done(1) == ENOENT && done(0) == ENOENT && done(2) == 0 && next_message(0, &m) == 0, "each once");
	CHECK(strstr(told, "MESSAGE 1 HAS COME") != NULL, "%s", told);
	end();
}

/* more than there is room for: the rest stays with the modem until there is, and none is lost or given twice */
static void
many(void)
{
	struct darwin_sms_message m;
	unsigned seen = 0;
	uint64_t which = 0;

	for (unsigned i = 0; i < 40; i++) {
		message_at(i, (uint8_t)i, 5);
	}
	begin();
	for (unsigned round = 0; round < 200 && seen < 40; round++) {
		if (next_message(0, &m) != 0) {
			CHECK((which & 1ull << m.tpdu[0]) == 0, "%u twice", m.tpdu[0]);
			which |= 1ull << m.tpdu[0];
			seen++;
			CHECK(done(m.sequence) == 0, "taken");
		} else {
			clock_us += 2000000;
			darwin_wms_advance();
			deliver();
		}
	}
	CHECK(seen == 40 && which == (1ull << 40) - 1 && deletes == 40 && next_message(0, &m) == 0, "%u", seen);
	end();
}

/* a modem that keeps nothing hands them over, and is told whether each found room */
static void
transferred(void)
{
	struct darwin_sms_message m;

	keeps_nothing = true;
	begin();
	CHECK(routes_set == 1 && !routed, "refused");
	clock_us += 11000000;
	darwin_wms_advance();
	deliver();
	CHECK(routes_set == 2 && routed && routes[4] == 0xff && routes[5] == 2, "the other way");
	handed_over(77, 0, 0x24);
	CHECK(next_message(0, &m) == 1 && m.length == 4 && m.tpdu[0] == 0x24, "as it is: no message centre before it");
	CHECK(acknowledgements == 1 && acknowledged[0] == 77 && acknowledged[4] == 1 && acknowledged[5] == 1, "it arrived");
	handed_over(78, 1, 0x25);
	CHECK(acknowledgements == 1, "no word wanted");
	for (unsigned i = 0; i < WMS_KEPT - 2; i++) {
		handed_over(100 + i, 0, 0x30);
	}
	CHECK(acknowledged[5] == 1, "room for the last");
	handed_over(200, 0, 0x31);
	CHECK(acknowledged[0] == 200 && acknowledged[5] == 0, "none for one more: the network sends it again");
	CHECK(done(1) == 0 && deletes == 0, "nothing to delete");
	end();
}

static void
sending(void)
{
	struct darwin_sms_request request = { .token = 0xabcd, .length = 12, .tpdu = "hello, there" };
	struct darwin_sms_answer answer = { 0 };
	uint32_t after = 0;
	size_t got;

	CHECK(program(sms_send_sysctl, &request, sizeof(request), NULL, 0, NULL) == ENXIO, "no modem");
	begin();
	CHECK(program(sms_send_sysctl, &request, sizeof(request), NULL, 0, NULL) == 0, "on its way");
	CHECK(program(sms_sent_sysctl, &after, 4, &answer, sizeof(answer), &got) == 0 && got == 0, "no answer yet");
	deliver();
	CHECK(went_size == 16 && went[0] == 6 && went[1] == 13 && went[2] == 0 && went[3] == 0 && memcmp(went + 4, "hello, there", 12) == 0,
	    "3GPP's, the SIM's message centre, and the message: %u", went_size);
	CHECK(program(sms_sent_sysctl, &after, 4, &answer, sizeof(answer), &got) == 0 && got == sizeof(answer) && answer.sequence == 1 &&
	    answer.token == 0xabcd && answer.sent == 1 && answer.error == 0, "sent");
	send_error = 54;
	request.token = 5;
	CHECK(program(sms_send_sysctl, &request, sizeof(request), NULL, 0, NULL) == 0, "another");
	deliver();
	after = 1;
	CHECK(program(sms_sent_sysctl, &after, 4, &answer, sizeof(answer), &got) == 0 && answer.token == 5 && answer.sent == 0 &&
	    answer.error == 54 && answer.rp_cause == 38 && answer.tp_cause == 0x8f, "refused, and why: %u %u", answer.rp_cause, answer.tp_cause);
	/* the modem goes before it answers: the program is told, and does not wait for ever */
	silent = true;
	request.token = 6;
	CHECK(program(sms_send_sysctl, &request, sizeof(request), NULL, 0, NULL) == 0, "a third");
	qmi_client_server(&wms, false, 5, 1, 0, NODE, MODEM_PORT);
	after = 2;
	CHECK(program(sms_sent_sysctl, &after, 4, &answer, sizeof(answer), &got) == 0 && answer.token == 6 && !answer.sent && answer.error == ~0u,
	    "lost");
	for (request.length = 0; request.length < 1000; request.length += DARWIN_SMS_TPDU_MAX + 1) {
		CHECK(program(sms_send_sysctl, &request, sizeof(request), NULL, 0, NULL) == EINVAL, "%u bytes", request.length);
	}
	CHECK(program(sms_send_sysctl, &request, 8, NULL, 0, NULL) == EINVAL, "cut short");
	end();
}

/* before the SIM is read the modem refuses all of it: asked again until it does not */
static void
later(void)
{
	struct darwin_sms_message m;

	not_ready = true;
	message_at(3, 0x11, 9);
	begin();
	CHECK(next_message(0, &m) == 0 && !told_of && !routed && listed == 0, "not ready");
	darwin_wms_advance();
	CHECK(lists == WMS_TAGS, "not at once");
	not_ready = false;
	for (unsigned i = 0; i < 15; i++) {
		clock_us += 2000000;
		darwin_wms_advance();
		deliver();
	}
	CHECK(told_of && routed && listed == WMS_ALL_LISTED && next_message(0, &m) == 1 && m.length == 9, "now");
	end();
}

/* what the modem says cut short at every byte, and lengths that are not so: nothing is taken that is not whole */
static void
broken(void)
{
	static const uint8_t stored_value[] = { 1, 6, 8, 0, 2, 0x91, 0x83, 1, 2, 3, 4, 5 };
	struct darwin_sms_message m;

	begin();
	for (unsigned n = 0; n <= sizeof(stored_value); n++) {
		uint8_t packet[64];
		struct qmi_writer w;
		struct qmi_message answer;

		qmi_write_begin(&w, packet, sizeof(packet), QMI_RESPONSE, 1, WMS_RAW_READ);
		qmi_write_result(&w, 0, 0);
		qmi_write_open(&w, 0x01);
		qmi_write_bytes(&w, stored_value, n);
		qmi_write_close(&w);
		CHECK(qmi_message_read(&answer, packet, qmi_write_end(&w)), "a message");
		wms_have_read(&answer, 1, n);
		CHECK((next_message(0, &m) != 0) == (n == sizeof(stored_value)), "%u bytes", n);
	}
	CHECK(m.length == 5 && m.tpdu[0] == 1 && m.tpdu[4] == 5, "whole at last");
	CHECK(!wms_keep(1, 99, stored_value, DARWIN_SMS_TPDU_MAX + 1), "longer than any");
	end();
}

static void
strangers(void)
{
	struct darwin_sms_request request = { .length = 4 };
	struct darwin_sms_message m;
	uint32_t zero = 0, one = 1;
	size_t got = 0;

	message_at(1, 1, 5);
	begin();
	sent_count = 0;
	stranger = true;
	CHECK(program(sms_in_sysctl, &zero, 4, &m, sizeof(m), &got) == EPERM && got == 0, "not read");
	CHECK(program(sms_send_sysctl, &request, sizeof(request), NULL, 0, NULL) == EPERM, "not sent");
	CHECK(program(sms_done_sysctl, &one, 4, NULL, 0, NULL) == EPERM && program(sms_sent_sysctl, &zero, 4, &m, sizeof(m), &got) == EPERM, "nor else");
	CHECK(sent_count == 0, "and the modem hears nothing of it");
	CHECK(phone_path_allowed("/Applications/MobilePhone.app/MobilePhone") &&
	    phone_path_allowed("/System/Library/PrivateFrameworks/IMCore.framework/imagent.app/imagent") &&
	    phone_path_allowed("/private/var/staged_system_apps/MobileSMS.app/MobileSMS"), "the system's");
	CHECK(!phone_path_allowed("/private/var/containers/Bundle/Application/X/A.app/A") && !phone_path_allowed("/Applications") &&
	    !phone_path_allowed("/private/var/mobile/Applications/A") && !phone_path_allowed("") &&
	    !phone_path_allowed("/System/../private/var/x"), "not the system's");
	end();
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "stored", stored }, { "many", many }, { "transferred", transferred }, { "sending", sending }, { "later", later },
		{ "broken", broken }, { "strangers", strangers },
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

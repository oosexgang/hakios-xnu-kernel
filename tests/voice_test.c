/*
 * Calls (bsd/dev/board/modem/voice.c): the modem's voice service, whoever calls, and the program that dials are this test.
 *
 *   voice_test SCENARIO
 */
#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#include "modem_service_model.h"
#include "board/qmi_client.c"
#include "board/voice.c"
#include "phone_sysctl_model.h"

static struct { uint8_t id, state, direction; const char *number; uint8_t hidden; } on[8];
static unsigned on_count;
static uint16_t refuse;                         /* the error of the next requests but the two that only ask */
static uint8_t last[64];                        /* the last command's value */
static uint16_t last_id, last_size;
static uint8_t waiting[8][256];                 /* answers, given once the driver has let go of its lock */
static size_t waiting_length[8];
static unsigned waiting_count;

static void
write_calls(struct qmi_writer *w, uint8_t list, uint8_t numbers)
{
	qmi_write_open(w, list);
	qmi_write_number(w, on_count, 1);
	for (unsigned i = 0; i < on_count; i++) {
		const uint8_t one[] = { on[i].id, on[i].state, 0, on[i].direction, 4, 0, 0 };

		qmi_write_bytes(w, one, sizeof(one));
	}
	qmi_write_close(w);
	qmi_write_open(w, numbers);
	qmi_write_number(w, on_count, 1);
	for (unsigned i = 0; i < on_count; i++) {
		qmi_write_number(w, on[i].id, 1);
		qmi_write_number(w, on[i].hidden, 1);
		qmi_write_number(w, strlen(on[i].number), 1);
		qmi_write_bytes(w, on[i].number, strlen(on[i].number));
	}
	qmi_write_close(w);
}

static void
deliver(void)
{
	for (unsigned i = 0; i < waiting_count; i++) {
		qmi_client_receive(&voice, NODE, MODEM_PORT, waiting[i], waiting_length[i]);
	}
	waiting_count = 0;
}

static void
modem(uint32_t to, const void *data, size_t length)
{
	struct qmi_message m;
	struct qmi_writer w;
	uint16_t size, error = 0;
	const uint8_t *value;

	CHECK(to == MODEM_PORT && qmi_message_read(&m, data, length) && m.kind == QMI_REQUEST && waiting_count < 8, "a request");
	value = qmi_message_tlv(&m, 0x01, &size);
	if (m.id == VOICE_REGISTER) {
		uint64_t wanted = 0;

		CHECK(qmi_message_number(&m, 0x13, 1, &wanted) && wanted == 1, "the calls' events");
	} else if (m.id != VOICE_GET_ALL) {
		CHECK(value != NULL && size <= sizeof(last), "a value");
		if (m.id != VOICE_TONE_STOP) {
			last_id = m.id;
			last_size = size;
			memcpy(last, value, size);
		}
		error = refuse;
	}
	qmi_write_begin(&w, waiting[waiting_count], sizeof(waiting[0]), QMI_RESPONSE, m.transaction, m.id);
	qmi_write_result(&w, error != 0, error);
	if (m.id == VOICE_GET_ALL && on_count > 0) {
		write_calls(&w, 0x10, 0x11);
	}
	waiting_length[waiting_count++] = qmi_write_end(&w);
}

static void
changed(void)
{
	uint8_t packet[256];
	struct qmi_writer w;

	qmi_write_begin(&w, packet, sizeof(packet), QMI_INDICATION, 0, VOICE_STATUS);
	write_calls(&w, 0x01, 0x10);
	qmi_client_receive(&voice, NODE, MODEM_PORT, packet, qmi_write_end(&w));
}

static struct darwin_calls
seen(void)
{
	struct darwin_calls now;
	size_t got;

	CHECK(program(calls_sysctl, NULL, 0, &now, sizeof(now), &got) == 0 && got == sizeof(now), "%zu", got);
	return now;
}

static int
command(const char *text)
{
	const int error = program(call_ctrl_sysctl, text, strlen(text), NULL, 0, NULL);

	deliver();
	return error;
}

static void
begin(void)
{
	router.ops = (struct darwin_qrtr_ops)DARWIN_QRTR_OPS;
	when_sent = modem;
	CHECK(darwin_voice_start(&router) && looked_up == 9 && sent_count == 0 && seen().there == 0, "not there yet");
	qmi_client_server(&voice, true, 9, 2, 0, NODE, MODEM_PORT);
	deliver();
	CHECK(seen().there == 1 && registered, "there");
}

static void
end(void)
{
	darwin_voice_stop();
	CHECK(ports_open() == 0 && seen().there == 0 && seen().count == 0, "over, and no call left");
}

static void
outgoing(void)
{
	struct darwin_calls now;

	begin();
	CHECK(command("dial=+380441234567") == 0 && last_id == VOICE_DIAL && last_size == 13 && memcmp(last, "+380441234567", 13) == 0, "dialled");
	on[0].id = 1, on[0].state = 1, on[0].direction = 1, on[0].number = "+380441234567", on_count = 1;
	changed();
	now = seen();
	CHECK(now.count == 1 && now.call[0].id == 1 && now.call[0].outgoing && now.call[0].state == DARWIN_CALL_ORIGINATING &&
	    strcmp(now.call[0].number, "+380441234567") == 0, "%s", now.call[0].number);
	on[0].state = 5;
	changed();
	on[0].state = 3;
	changed();
	CHECK(seen().call[0].state == DARWIN_CALL_TALKING && strstr(told, "RINGING THERE") && strstr(told, "CONNECTED"), "%s", told);
	CHECK(command("tone=1,#") == 0 && last_id == VOICE_TONE_START && last[0] == 1 && last[1] == '#', "a key");
	CHECK(command("end=1") == 0 && last_id == VOICE_END && last[0] == 1, "ended");
	on[0].state = 9;
	changed();
	CHECK(seen().count == 0, "an ended call is none");
	CHECK(strstr(told, "380") == NULL, "no number in the log: %s", told);
	end();
}

static void
incoming(void)
{
	struct darwin_calls now;
	uint32_t changes;

	begin();
	on[0].id = 3, on[0].state = 2, on[0].direction = 2, on[0].number = "+49301234", on_count = 1;
	changed();
	now = seen();
	CHECK(now.count == 1 && !now.call[0].outgoing && now.call[0].state == DARWIN_CALL_INCOMING && !now.call[0].hidden, "it rings");
	changes = now.changes;
	changed();
	CHECK(seen().changes == changes, "the same again is no change");
	on[1].id = 4, on[1].state = 7, on[1].direction = 2, on[1].number = "", on[1].hidden = 1, on_count = 2;
	changed();
	now = seen();
	CHECK(now.count == 2 && now.call[1].hidden && now.call[1].number[0] == 0 && now.changes == changes + 1, "a second, who does not say");
	CHECK(command("answer=3") == 0 && last_id == VOICE_ANSWER && last[0] == 3, "answered");
	/* their end is not told of: found out by asking */
	on_count = 0;
	darwin_voice_advance();
	deliver();
	CHECK(seen().count == 0, "over");
	end();
}

static void
refused(void)
{
	static const char *const bad[] = { "dial=", "dial=+", "dial=12a", "dial=1+2", "dial=1\n", "answer=", "answer=x", "answer=256", "answer=1 ",
		"end=1,2", "tone=1", "tone=1,", "tone=1,a", "tone=1,12", "hang up", "dial=1234567890123456789012345678901234567890" };

	CHECK(command("dial=112") == ENXIO, "no modem");
	begin();
	refuse = 91;
	CHECK(command("dial=112") == 0 && seen().refused == 1 && seen().refused_error == 91 && strstr(told, "THE CALL IS REFUSED (error 91)"), "%s",
	    told);
	last_id = 0;
	for (unsigned i = 0; i < countof(bad); i++) {
		CHECK(command(bad[i]) == EINVAL && last_id == 0, "\"%s\"", bad[i]);
	}
	stranger = true;
	CHECK(command("dial=112") == EPERM && last_id == 0, "an application may not");
	CHECK(program(calls_sysctl, NULL, 0, NULL, 0, NULL) == EPERM, "nor see who calls");
	stranger = false;
	end();
}

/* the calls cut short at every byte, and more of them than there is room for */
static void
broken(void)
{
	uint8_t value[1 + 12 * VOICE_CALL_SIZE] = { 12 }, numbers[] = { 2, 1, 0, 3, '1', '2', '3', 2, 0, 200, '4', 0x1b };

	begin();
	for (unsigned i = 0; i < 12; i++) {
		value[1 + i * VOICE_CALL_SIZE] = (uint8_t)(i + 1);
		value[2 + i * VOICE_CALL_SIZE] = 3;
	}
	for (unsigned n = 0; n <= sizeof(value); n++) {
		for (unsigned k = 0; k <= sizeof(numbers); k++) {
			uint8_t packet[256];
			struct qmi_writer w;
			struct darwin_calls now;

			qmi_write_begin(&w, packet, sizeof(packet), QMI_INDICATION, 0, VOICE_STATUS);
			qmi_write_open(&w, 0x01);
			qmi_write_bytes(&w, value, n);
			qmi_write_close(&w);
			qmi_write_open(&w, 0x10);
			qmi_write_bytes(&w, numbers, k);
			qmi_write_close(&w);
			qmi_client_receive(&voice, NODE, MODEM_PORT, packet, qmi_write_end(&w));
			now = seen();
			CHECK(now.count == (n == 0 ? 0 : MIN((n - 1) / VOICE_CALL_SIZE, DARWIN_CALLS_MAX)), "%u bytes: %u calls", n, now.count);
			CHECK(now.count == 0 || strcmp(now.call[0].number, k >= 7 ? "123" : "") == 0, "%u bytes: %s", k, now.call[0].number);
			CHECK(now.count < 2 || now.call[1].number[0] == 0, "a number that is not all there");
		}
	}
	end();
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "outgoing", outgoing }, { "incoming", incoming }, { "refused", refused }, { "broken", broken },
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

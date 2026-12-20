/*
 * A client of one QMI service (drivers/board/qmi_client.c), the router and the service played by the test.
 *
 *   qmi_client_test SCENARIO
 */
#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#include "modem_service_model.h"
uint8_t *darwin_mpss_file(const char *name __unused, uint64_t *size __unused) { return NULL; }
int32_t darwin_mpss_trustzone(const char *what __unused, uint64_t function __unused, uint64_t arguments __unused, uint64_t first __unused,
    uint64_t second __unused, uint64_t third __unused, uint64_t fourth __unused, uint64_t *answer __unused) { return -1; }
#include "board/qmi_client.c"

static unsigned arrivals, leavings, messages;
static uint16_t last_transaction, last_id;
static uint32_t last_result, last_error;
static bool last_good;

static void
answered(struct darwin_qmi_client *c __unused, const struct qmi_message *m)
{
	messages++;
	last_transaction = m->transaction;
	last_id = m->id;
	last_good = darwin_qmi_succeeded(m, &last_result, &last_error);
}
static void arrived(struct darwin_qmi_client *c) { arrivals++; CHECK(c->there && darwin_qmi_ask(c, 0x20) == 0, "it can be asked at once"); }
static void left(struct darwin_qmi_client *c) { leavings++; CHECK(darwin_qmi_ask(c, 0x20) == ENXIO, "nobody to ask"); }

static struct darwin_qmi_client client = { .name = "test", .service = 7, .answered = answered, .arrived = arrived, .left = left };

/* a datagram to the client's port, from there, in memory of its size */
static void
comes(uint32_t node, uint32_t port, uint8_t kind, uint16_t transaction, uint16_t id, int error, size_t cut)
{
	uint8_t packet[64], *exact;
	struct qmi_writer w;
	size_t length;

	qmi_write_begin(&w, packet, sizeof(packet), kind, transaction, id);
	if (error >= 0) {
		qmi_write_result(&w, error != 0, (uint16_t)error);
	}
	length = qmi_write_end(&w) - cut;
	exact = malloc(length);
	memcpy(exact, packet, length);
	qmi_client_receive(&client, node, port, exact, length);
	free(exact);
}

static void
life(void)
{
	uint8_t small[8], packet[64];
	struct qmi_writer w;
	struct qmi_message m;
	uint16_t transaction;

	router.ops = (struct darwin_qrtr_ops)DARWIN_QRTR_OPS;
	CHECK(darwin_qmi_ask(&client, 1) == ENXIO, "not open");
	no_ports = true;
	CHECK(darwin_qmi_open(&client, &router.ops) == ENOBUFS && client.port == NULL, "no port");
	no_ports = false;
	CHECK(darwin_qmi_open(&client, &router.ops) == 0 && looked_up == 7 && ports_open() == 1, "open, and looked up");
	CHECK(darwin_qmi_open(&client, &router.ops) == 0 && ports_open() == 1, "once");
	comes(0, 0x50, QMI_RESPONSE, 1, 1, 0, 0);
	CHECK(messages == 0 && darwin_qmi_ask(&client, 1) == ENXIO && sent_count == 0, "not there yet");

	/* it comes, another of its kind is not taken for it, and neither is another's going */
	qmi_client_server(&client, true, 8, 1, 0, 0, 0x50);
	CHECK(!client.there, "another service");
	qmi_client_server(&client, true, 7, 1, 0, 0, 0x50);
	qmi_client_server(&client, true, 7, 1, 0, 0, 0x51);
	CHECK(client.there && client.number == 0x50 && arrivals == 1 && sent_count == 1 && sent[0].to == 0x50, "the first");
	qmi_client_server(&client, false, 7, 1, 0, 0, 0x51);
	CHECK(client.there && leavings == 0, "the other goes");

	/* requests: each with a number of its own, never 0 */
	client.transaction = 0xfffe;
	transaction = darwin_qmi_request(&client, &w, packet, sizeof(packet), 0x2e);
	qmi_write_tlv(&w, 1, 5, 1);
	CHECK(transaction == 0xffff && darwin_qmi_send(&client, &w) == 0, "sent");
	CHECK(qmi_message_read(&m, sent[1].data, sent[1].length) && m.kind == QMI_REQUEST && m.transaction == 0xffff && m.id == 0x2e &&
	    m.length == 4, "as it was written");
	CHECK(darwin_qmi_request(&client, &w, packet, sizeof(packet), 0x2e) == 1, "over 0");
	(void)darwin_qmi_request(&client, &w, small, sizeof(small), 0x2e);
	qmi_write_tlv(&w, 1, 5, 4);
	CHECK(darwin_qmi_send(&client, &w) == EMSGSIZE && sent_count == 2, "one that did not fit is not sent");

	/* answers: from the service alone, whole, and no requests */
	comes(0, 0x51, QMI_RESPONSE, 5, 0x2e, 0, 0);
	comes(3, 0x50, QMI_RESPONSE, 5, 0x2e, 0, 0);
	comes(0, 0x50, QMI_REQUEST, 5, 0x2e, 0, 0);
	comes(0, 0x50, QMI_RESPONSE, 5, 0x2e, 0, 1);
	comes(0, 0x50, QMI_RESPONSE, 5, 0x2e, -1, 2);
	CHECK(messages == 0 && client.answers == 0, "none of them: %u", messages);
	comes(0, 0x50, QMI_RESPONSE, 5, 0x2e, 0, 0);
	CHECK(messages == 1 && last_good && last_result == 0 && last_transaction == 5 && last_id == 0x2e, "an answer");
	comes(0, 0x50, QMI_RESPONSE, 6, 0x2e, 52, 0);
	CHECK(messages == 2 && !last_good && last_result == 1 && last_error == 52, "a refusal");
	comes(0, 0x50, QMI_INDICATION, 0, 0x22, -1, 0);
	CHECK(messages == 3 && !last_good && last_result == ~0u && client.answers == 3, "an indication, which has no result");

	/* it goes, comes back at another port, and the client ends */
	qmi_client_server(&client, false, 7, 1, 0, 0, 0x50);
	CHECK(leavings == 1 && !client.there, "gone");
	comes(0, 0x50, QMI_RESPONSE, 5, 0x2e, 0, 0);
	CHECK(messages == 3, "a late answer");
	qmi_client_server(&client, true, 7, 1, 0, 0, 0x60);
	CHECK(arrivals == 2 && client.number == 0x60, "back");
	darwin_qmi_close(&client);
	darwin_qmi_close(&client);
	CHECK(ports_open() == 0 && darwin_qmi_ask(&client, 1) == ENXIO, "over");
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		printf("life\n");
		return 0;
	}
	life();
	fprintf(stderr, "%-18s %s\n", argv[1], failures ? "FAILED" : "ok");
	return failures ? 1 : 0;
}

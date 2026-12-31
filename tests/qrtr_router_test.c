/*
 * The IPC router (bsd/dev/board/soc/qrtr_router.c) by itself: GLINK below it is a list of the packets it sends, the other
 * processor's datagrams are given to it as the link's thread would. Two routers are up at once, as on a phone: what one
 * hears never reaches the other's ports.
 *
 *   qrtr_router_test SCENARIO
 */
#include <unistd.h>
#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define KERNEL 1
#define __offsetof offsetof
#include "board/qrtr_router.c"

/* ---- below the router ------------------------------------------------------------------------------------- */

static struct sent {
	struct glink_link *link;
	struct qrtr_header header;
	struct qrtr_control control;
	uint32_t length;
} sent[64];
static unsigned sent_count;
static int refuse;

int
darwin_glink_send(struct glink_link *link, unsigned channel, const void *data, uint32_t length)
{
	if (refuse != 0) {
		return refuse;
	}
	CHECK(channel == 0 && link->channel[0].open && length >= sizeof(struct qrtr_header) && !(length & 3), "a packet of %u bytes", length);
	if (sent_count < countof(sent)) {
		struct sent *s = &sent[sent_count++];

		s->link = link;
		s->length = length;
		memcpy(&s->header, data, sizeof(s->header));
		memset(&s->control, 0, sizeof(s->control));
		memcpy(&s->control, (const uint8_t *)data + sizeof(s->header), length - sizeof(s->header) < sizeof(s->control) ?
		    length - sizeof(s->header) : sizeof(s->control));
	}
	return 0;
}

static int __printflike(1, 2)
say(const char *format __unused, ...)
{
	return 0;
}

static struct glink_channel channel_a[1], channel_b[1];
static struct fake_lock locks[6] = { { PTHREAD_MUTEX_INITIALIZER }, { PTHREAD_MUTEX_INITIALIZER }, { PTHREAD_MUTEX_INITIALIZER },
	                             { PTHREAD_MUTEX_INITIALIZER }, { PTHREAD_MUTEX_INITIALIZER }, { PTHREAD_MUTEX_INITIALIZER } };
static struct glink_link link_a = { .who = "a", .say = say, .lock = &locks[0], .channel = channel_a, .channels = 1 };
static struct glink_link link_b = { .who = "b", .say = say, .lock = &locks[1], .channel = channel_b, .channels = 1 };
static struct darwin_qrtr_router a = { .ops = DARWIN_QRTR_OPS, .link = &link_a, .lock = &locks[2], .calling = &locks[3] };
static struct darwin_qrtr_router b = { .ops = DARWIN_QRTR_OPS, .link = &link_b, .lock = &locks[4], .calling = &locks[5] };

/* ---- the other side ----------------------------------------------------------------------------------------- */

#define THEM    5u

static void
arrives(struct darwin_qrtr_router *router, uint32_t type, uint32_t from_port, uint32_t to_port, uint32_t confirm, const void *data,
    uint32_t length)
{
	uint8_t packet[256];
	const struct qrtr_header header = { 1, type, THEM, from_port, confirm, length, QRTR_US, to_port };

	memcpy(packet, &header, sizeof(header));
	memcpy(packet + sizeof(header), data, length);
	darwin_qrtr_input(router, packet, (uint32_t)sizeof(header) + length);
}

static void
says(struct darwin_qrtr_router *router, uint32_t command, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3)
{
	const struct qrtr_control control = { command, { w0, w1, w2, w3 } };

	arrives(router, command, QRTR_CONTROL, QRTR_CONTROL, 0, &control, sizeof(control));
}

static void
both_up(void)
{
	for (unsigned i = 0; i < 2; i++) {
		struct darwin_qrtr_router *router = i ? &b : &a;

		router->link->channel[0].open = true;
		router->link->channel[0].openings = 1;
		darwin_qrtr_start(router);
	}
	sent_count = 0;
}

/* ---- a port, and what reaches it -------------------------------------------------------------------------------- */

struct seen {
	unsigned data, came, gone;
	uint32_t node, port, service, version, instance;
	uint8_t last[64];
	size_t length;
	struct darwin_qrtr_port *close;         /* to be closed from the callback */
};

static void
receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	struct seen *seen = context;

	seen->data++;
	seen->node = node;
	seen->port = port;
	seen->length = length;
	memcpy(seen->last, data, length < sizeof(seen->last) ? length : sizeof(seen->last));
	if (seen->close != NULL) {
		darwin_qrtr_close(seen->close);
		seen->close = NULL;
	}
}

static void
server(void *context, bool arrived, uint32_t service, uint32_t version, uint32_t instance, uint32_t node, uint32_t port)
{
	struct seen *seen = context;

	*(arrived ? &seen->came : &seen->gone) += 1;
	seen->service = service;
	seen->version = version;
	seen->instance = instance;
	seen->node = node;
	seen->port = port;
	if (seen->close != NULL) {
		darwin_qrtr_close(seen->close);
		seen->close = NULL;
	}
}

/* ---- scenarios ------------------------------------------------------------------------------------------------- */

static void
datagrams(void)
{
	struct seen on_a = { 0 }, on_b = { 0 };
	struct darwin_qrtr_port *pa = a.ops.open(&a.ops, receive, server, &on_a), *pb = b.ops.open(&b.ops, receive, server, &on_b);

	both_up();
	CHECK(pa != NULL && pb != NULL && pa->number == QRTR_FIRST_PORT && pb->number == QRTR_FIRST_PORT, "a port on each, the same number");
	arrives(&a, QRTR_DATA, 77, pa->number, 0, "hello", 5);
	CHECK(on_a.data == 1 && on_a.length == 5 && memcmp(on_a.last, "hello", 5) == 0 && on_a.node == THEM && on_a.port == 77, "to a's port");
	CHECK(on_b.data == 0, "and to nobody else's");
	CHECK(b.ops.send(pb, THEM, 12, "answer", 6) == 0 && sent_count == 1, "one out");
	CHECK(sent[0].link == &link_b && sent[0].header.version == 1 && sent[0].header.type == QRTR_DATA && sent[0].header.size == 6 &&
	    sent[0].header.from_node == QRTR_US && sent[0].header.from_port == pb->number && sent[0].header.to_node == THEM &&
	    sent[0].header.to_port == 12 && sent[0].length == sizeof(struct qrtr_header) + 8, "on b's link, padded to four");
	CHECK(b.ops.send(pb, THEM, 12, "", 0) == EMSGSIZE && b.ops.send(pb, THEM, 12, "", 8193) == EINVAL && b.ops.send(NULL, 1, 2, "x", 1) == EINVAL,
	    "nothing, too much, nobody's");
	refuse = ENOTCONN;
	CHECK(b.ops.send(pb, THEM, 12, "x", 1) == ENOTCONN && b.out == 1, "the link's refusal is handed on");
	refuse = 0;
	/* one that asks to be told when it has been read */
	sent_count = 0;
	arrives(&a, QRTR_DATA, 77, pa->number, 1, "x", 1);
	CHECK(sent_count == 1 && sent[0].header.type == QRTR_RESUME_TX && sent[0].header.to_port == 77 && sent[0].header.from_port == pa->number &&
	    sent[0].control.words[0] == QRTR_US && sent[0].control.words[1] == pa->number, "told, from the port it went to");
	/* closed: told to them, and nothing more comes */
	sent_count = 0;
	a.ops.close(pa);
	CHECK(sent_count == 1 && sent[0].header.type == QRTR_DEL_CLIENT && sent[0].control.words[1] == QRTR_FIRST_PORT, "their node told");
	arrives(&a, QRTR_DATA, 77, QRTR_FIRST_PORT, 0, "late", 4);
	CHECK(on_a.data == 2, "nothing for a port that is gone");
	arrives(&a, QRTR_DATA, 77, 0, 0, "zero", 4);    /* (a free place has the number 0) */
	CHECK(a.ops.open(&a.ops, receive, NULL, NULL)->number == QRTR_FIRST_PORT + 1, "and its number is not another's");
}

static void
hellos(void)
{
	struct seen seen = { 0 };
	struct darwin_qrtr_port *port = darwin_qrtr_open(&a.ops, receive, NULL, &seen);

	both_up();
	CHECK(darwin_qrtr_offer(port, 14, 0x101) && darwin_qrtr_offer(port, 4096, 1), "two services of ours");
	for (unsigned session = 1; session <= 3; session++) {
		channel_a[0].openings = session;
		sent_count = 0;
		says(&a, QRTR_HELLO, 0, 0, 0, 0);
		CHECK(sent_count == 3 && sent[0].header.type == QRTR_HELLO && sent[1].control.words[0] == 14 && sent[1].control.words[1] == 0x101 &&
		    sent[1].control.words[2] == QRTR_US && sent[1].control.words[3] == port->number && sent[2].control.words[0] == 4096,
		    "session %u: hello, and what we offer: %u", session, sent_count);
		says(&a, QRTR_HELLO, 0, 0, 0, 0);
		CHECK(sent_count == 3, "session %u: once", session);
	}
	CHECK(a.hellos == 6 && b.hellos == 0, "all of them counted");
	/* lookups: those that match, then the end */
	sent_count = 0;
	says(&a, QRTR_NEW_LOOKUP, 4096, 0, 0, 0);
	CHECK(sent_count == 2 && sent[0].control.words[0] == 4096 && sent[1].control.words[0] == 0 && sent[1].control.command == QRTR_NEW_SERVER,
	    "one, and the end");
	sent_count = 0;
	says(&a, QRTR_NEW_LOOKUP, 14, 2, 0, 0);
	says(&b, QRTR_NEW_LOOKUP, 14, 0, 0, 0);
	CHECK(sent_count == 2 && sent[0].control.words[0] == 0 && sent[1].control.words[0] == 0 && sent[1].link == &link_b, "another instance, another "
	    "link: the end only");
	CHECK(darwin_qrtr_offer(port, 1, 1) && darwin_qrtr_offer(port, 2, 1) && !darwin_qrtr_offer(port, 3, 1), "four, not five");
	darwin_qrtr_withdraw_all(&a);
	sent_count = 0;
	says(&a, QRTR_NEW_LOOKUP, 0, 0, 0, 0);
	CHECK(sent_count == 1, "none once they are withdrawn");
}

static void
lookups(void)
{
	struct seen any = { 0 }, one = { 0 }, other = { 0 };
	struct darwin_qrtr_port *pany = darwin_qrtr_open(&a.ops, receive, server, &any), *pone = darwin_qrtr_open(&a.ops, receive, server, &one),
	                        *pother = darwin_qrtr_open(&b.ops, receive, server, &other);

	both_up();
	darwin_qrtr_lookup(pany, 3, 0, 0);
	darwin_qrtr_lookup(pother, 3, 0, 0);
	darwin_qrtr_catch_up(&a);
	darwin_qrtr_catch_up(&b);
	says(&a, QRTR_NEW_SERVER, 3, 0x201, THEM, 40);
	CHECK(any.came == 1 && any.service == 3 && any.version == 1 && any.instance == 2 && any.node == THEM && any.port == 40, "told when it comes");
	/* a lookup made after it came: told once, by the next look, and of that instance only */
	says(&a, QRTR_NEW_SERVER, 3, 0x301, THEM, 41);
	darwin_qrtr_lookup(pone, 3, 1, 2);
	CHECK(one.came == 0, "not from the caller's own thread");
	darwin_qrtr_catch_up(&a);
	darwin_qrtr_catch_up(&a);
	CHECK(one.came == 1 && one.port == 40 && any.came == 2, "the one it asked for, once: %u at %u", one.came, one.port);
	CHECK(darwin_qrtr_services(&a) == 2 && darwin_qrtr_services(&b) == 0 && other.came == 0, "nothing of it on the other link");
	/* gone: one, then all of that node's */
	says(&a, QRTR_DEL_SERVER, 3, 0x201, THEM, 40);
	CHECK(any.gone == 1 && one.gone == 1 && any.port == 40, "told when it goes");
	says(&a, QRTR_DEL_SERVER, 3, 0x201, THEM, 40);
	CHECK(any.gone == 1, "once");
	says(&a, QRTR_BYE, 0, 0, 0, 0);
	CHECK(any.gone == 2 && one.gone == 1 && darwin_qrtr_services(&a) == 0, "and all at a bye");
	for (unsigned i = 0; i < 3; i++) {
		CHECK(darwin_qrtr_lookup(pany, 9, 0, 0) == 0, "four lookups a port");
	}
	CHECK(darwin_qrtr_lookup(pany, 9, 0, 0) == ENOSPC && darwin_qrtr_lookup(NULL, 9, 0, 0) == EINVAL, "not five, not nobody's");
}

static pthread_t link_thread;
static struct seen busy;

static void
slow(void *context, uint32_t node __unused, uint32_t port __unused, const void *data __unused, size_t length __unused)
{
	struct seen *seen = context;

	seen->came = 1;
	usleep(50000);
	seen->gone = 1;
}

static void *
feeds(void *parameter)
{
	arrives(&a, QRTR_DATA, 7, *(uint32_t *)parameter, 0, "x", 1);
	return NULL;
}

/* a port closed while its callback runs: from another thread the close waits for it, from the callback itself it does not */
static void
closing(void)
{
	struct seen seen = { 0 };
	struct darwin_qrtr_port *port = darwin_qrtr_open(&a.ops, slow, NULL, &busy);
	uint32_t number = port->number;

	both_up();
	pthread_create(&link_thread, NULL, feeds, &number);
	for (unsigned ms = 0; ms < 1000 && !__atomic_load_n(&busy.came, __ATOMIC_ACQUIRE); ms++) {
		usleep(1000);
	}
	darwin_qrtr_close(port);
	CHECK(busy.came == 1 && busy.gone == 1, "the callback has ended when close() returns");
	pthread_join(link_thread, NULL);
	darwin_qrtr_close(port);                        /* (twice does nothing) */

	seen.close = port = darwin_qrtr_open(&a.ops, receive, server, &seen);
	arrives(&a, QRTR_DATA, 7, port->number, 0, "x", 1);
	CHECK(seen.data == 1 && port->number == 0, "closed by its own callback");
	/* ... and by the first of the services it is told of: it hears of no other */
	says(&a, QRTR_NEW_SERVER, 3, 1, THEM, 40);
	says(&a, QRTR_NEW_SERVER, 3, 2, THEM, 41);
	seen.close = port = darwin_qrtr_open(&a.ops, receive, server, &seen);
	darwin_qrtr_lookup(port, 3, 0, 0);
	darwin_qrtr_catch_up(&a);
	CHECK(seen.came == 1, "told after it was closed: %u", seen.came);
}

/* what is no datagram, and a name service that says too much */
static void
not_believed(void)
{
	struct seen seen = { 0 };
	struct darwin_qrtr_port *port = darwin_qrtr_open(&a.ops, receive, server, &seen);
	struct qrtr_header header = { 1, QRTR_DATA, THEM, 7, 0, 0xfffffffc, QRTR_US, port->number };
	uint8_t version_2[20] = { 3, QRTR_DATA, 0, 0, 4, 0, 0, 0, 5, 0, 7, 0, 1, 0, 0, 0x40, 'd', 'a', 't', 'a' };

	both_up();
	darwin_qrtr_input(&a, (const uint8_t *)&header, sizeof(header));
	darwin_qrtr_input(&a, (const uint8_t *)"", 0);
	darwin_qrtr_input(&a, (const uint8_t *)"\x02garbage garbage garbage garbage garbage", 40);
	CHECK(seen.data == 0 && a.in == 0, "none of it");
	darwin_qrtr_input(&a, version_2, sizeof(version_2));
	CHECK(seen.data == 1 && memcmp(seen.last, "data", 4) == 0, "version 2 of the header is read too");
	arrives(&a, QRTR_NEW_SERVER, QRTR_CONTROL, QRTR_CONTROL, 0, "\4\0\0\0", 4);       /* (a short one: the rest is zeroes) */
	darwin_qrtr_lookup(port, 100, 0, 0);
	darwin_qrtr_catch_up(&a);
	for (unsigned i = 0; i < 200; i++) {
		says(&a, QRTR_NEW_SERVER, 100, i + 1, THEM, 1000 + i);
	}
	CHECK(darwin_qrtr_services(&a) == 64 && seen.came == 200, "sixty-four remembered, all told of: %u", seen.came);
	says(&a, QRTR_NEW_SERVER, 101, 1, THEM, 1000);
	CHECK(darwin_qrtr_services(&a) == 64, "a port told of again is in its place");
	says(&a, QRTR_DEL_CLIENT, THEM, 7, 0, 0);
	darwin_qrtr_down(&a);
	CHECK(darwin_qrtr_services(&a) == 0 && a.peer == 0, "down: nothing of theirs is left");
	for (unsigned i = 1; i < countof(a.ports); i++) {
		CHECK(darwin_qrtr_open(&a.ops, receive, NULL, NULL) != NULL, "as many as there are");
	}
	CHECK(darwin_qrtr_open(&a.ops, receive, NULL, NULL) == NULL, "not seventeen");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "datagrams", datagrams }, { "hellos", hellos }, { "lookups", lookups }, { "closing", closing }, { "not_believed", not_believed },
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
			fprintf(stderr, "%-14s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}

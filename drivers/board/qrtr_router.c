/*
 * Qualcomm's IPC router over GLINK (board/qrtr_router.h says what it is and in which order its calls come): the ports of our
 * node, the other side's services and who asked for them, and ours. It was three routers once, in the drivers of the audio
 * DSP, the modem and the Wi-Fi DSP; only the modem's offered services, and the Wi-Fi's answered one hello in its life.
 *
 * What the other side writes is not trusted: a datagram is believed only inside the bytes that arrived, and its name service
 * can fill the table of its own servers and nothing else.
 */
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include "kernel.h"
#include "qrtr_router.h"

#define countof(array)          (sizeof(array) / sizeof((array)[0]))

_Static_assert(__offsetof(struct darwin_qrtr_router, ops) == 0, "darwin_qrtr_open() finds the router by its ops");

#define QRTR_LOOKUPS_SAID       16u             /* lookups and stray datagrams written to the log, of each link */
#define QRTR_STRAYS_SAID        64u

/* ---- datagrams out ------------------------------------------------------------------------------------- */

/* One datagram out, of any type. May sleep (darwin_glink_send()). */
static int
qrtr_transmit(struct darwin_qrtr_router *router, uint32_t type, uint32_t from_port, uint32_t to_node, uint32_t to_port,
    const void *data, uint32_t length)
{
	const uint32_t padded = (length + 3) & ~3u;
	struct qrtr_header *packet;
	int error;

	if (length == 0 || length > DARWIN_QRTR_MAX) {
		return EMSGSIZE;
	}
	packet = kalloc_data(sizeof(*packet) + padded, Z_WAITOK | Z_ZERO);
	if (packet == NULL) {
		return ENOMEM;
	}
	*packet = (struct qrtr_header){ .version = 1, .type = type, .from_node = QRTR_US, .from_port = from_port, .size = length,
		                        .to_node = to_node, .to_port = to_port };
	memcpy(packet + 1, data, length);
	error = darwin_glink_send(router->link, router->channel, packet, (uint32_t)sizeof(*packet) + padded);
	kfree_data(packet, sizeof(*packet) + padded);
	if (error == 0) {
		lck_mtx_lock(router->lock);
		router->out++;
		lck_mtx_unlock(router->lock);
	}
	return error;
}

static int
qrtr_control_out(struct darwin_qrtr_router *router, uint32_t from_port, uint32_t to_node, uint32_t to_port,
    const struct qrtr_control *control)
{
	return qrtr_transmit(router, control->command, from_port, to_node, to_port, control, sizeof(*control));
}

/* ---- our ports: sys/board/qrtr.h's four calls ---------------------------------------------------------- */

struct darwin_qrtr_port *
darwin_qrtr_open(const struct darwin_qrtr_ops *ops, darwin_qrtr_receive_t receive, darwin_qrtr_server_t server, void *context)
{
	struct darwin_qrtr_router *router = (struct darwin_qrtr_router *)(uintptr_t)ops;        /* (ops is its first member) */
	struct darwin_qrtr_port *port = NULL;

	lck_mtx_lock(router->lock);
	for (unsigned p = 0; p < countof(router->ports) && port == NULL; p++) {
		if (router->ports[p].number == 0) {
			port = &router->ports[p];
			bzero(port, sizeof(*port));
			port->router = router;
			port->receive = receive;
			port->server = server;
			port->context = context;
			/* (a number is not used again: a late answer to a port that is gone finds nobody) */
			port->number = QRTR_FIRST_PORT + router->next_port++;
		}
	}
	lck_mtx_unlock(router->lock);
	return port;
}

int
darwin_qrtr_send(struct darwin_qrtr_port *port, uint32_t node, uint32_t to, const void *data, size_t length)
{
	if (port == NULL || port->number == 0 || length > DARWIN_QRTR_MAX) {
		return EINVAL;
	}
	return qrtr_transmit(port->router, QRTR_DATA, port->number, node, to, data, (uint32_t)length);
}

int
darwin_qrtr_lookup(struct darwin_qrtr_port *port, uint32_t service, uint32_t version, uint32_t instance)
{
	int error = ENOSPC;

	if (port == NULL || port->number == 0) {
		return EINVAL;
	}
	lck_mtx_lock(port->router->lock);
	for (unsigned l = 0; l < countof(port->lookups) && error != 0; l++) {
		if (!port->lookups[l].asked) {
			port->lookups[l].service = service;
			port->lookups[l].instance = instance != 0 ? (version & 0xff) | instance << 8 : 0;
			port->lookups[l].asked = true;
			port->lookups[l].fresh = true;
			error = 0;
		}
	}
	lck_mtx_unlock(port->router->lock);
	return error;
}

void
darwin_qrtr_close(struct darwin_qrtr_port *port)
{
	struct qrtr_control gone = { .command = QRTR_DEL_CLIENT, .words = { QRTR_US } };
	struct darwin_qrtr_router *router;
	bool outside;
	uint32_t peer;

	if (port == NULL || port->number == 0) {
		return;
	}
	router = port->router;
	outside = current_thread() != router->thread;
	if (outside) {
		lck_mtx_lock(router->calling);          /* (a callback of the port's that is running ends first) */
	}
	lck_mtx_lock(router->lock);
	gone.words[1] = port->number;
	port->number = 0;
	peer = router->peer;
	lck_mtx_unlock(router->lock);
	if (outside) {
		lck_mtx_unlock(router->calling);
	}
	if (peer != 0 && router->link->channel[router->channel].open) {
		qrtr_control_out(router, gone.words[1], peer, QRTR_CONTROL, &gone);
	}
}

/* ---- the name service: theirs, for our ports ------------------------------------------------------------ */

static bool
qrtr_asked_for(const struct darwin_qrtr_server *server, uint32_t service, uint32_t instance)
{
	return server->there && server->service == service && (instance == 0 || server->instance == instance);
}

static void
qrtr_call(darwin_qrtr_server_t callback, void *context, bool arrived, const struct darwin_qrtr_server *server)
{
	callback(context, arrived, server->service, server->instance & 0xff, server->instance >> 8, server->node, server->port);
}

/* Everybody who looked a service up is told that it has come, or gone. (Who has not been told of any yet hears of it in
 * darwin_qrtr_catch_up().) */
static void
qrtr_tell(struct darwin_qrtr_router *router, const struct darwin_qrtr_server *server, bool arrived)
{
	const struct darwin_qrtr_server there = { server->service, server->instance, server->node, server->port, true };

	for (unsigned p = 0; p < countof(router->ports); p++) {
		struct darwin_qrtr_port *port = &router->ports[p];

		for (unsigned l = 0; l < countof(port->lookups); l++) {
			darwin_qrtr_server_t callback = NULL;
			void *context;

			lck_mtx_lock(router->lock);
			if (port->number != 0 && port->lookups[l].asked && !port->lookups[l].fresh &&
			    qrtr_asked_for(&there, port->lookups[l].service, port->lookups[l].instance)) {
				callback = port->server;
			}
			context = port->context;
			lck_mtx_unlock(router->lock);
			if (callback != NULL) {
				qrtr_call(callback, context, arrived, &there);
			}
		}
	}
}

/* Lookups made since the last look are told of the services that were there before them. From the link's thread. */
void
darwin_qrtr_catch_up(struct darwin_qrtr_router *router)
{
	router->thread = current_thread();
	lck_mtx_lock(router->calling);
	for (unsigned p = 0; p < countof(router->ports); p++) {
		struct darwin_qrtr_port *port = &router->ports[p];

		for (unsigned l = 0; l < countof(port->lookups); l++) {
			darwin_qrtr_server_t callback = NULL;
			uint32_t service, instance;
			void *context;

			lck_mtx_lock(router->lock);
			if (port->number != 0 && port->lookups[l].fresh) {
				port->lookups[l].fresh = false;
				callback = port->server;
			}
			service = port->lookups[l].service;
			instance = port->lookups[l].instance;
			context = port->context;
			lck_mtx_unlock(router->lock);
			for (unsigned i = 0; callback != NULL && i < countof(router->servers); i++) {
				struct darwin_qrtr_server server;

				lck_mtx_lock(router->lock);
				server = router->servers[i];
				if (port->number == 0) {        /* (closed by its own callback) */
					callback = NULL;
				}
				lck_mtx_unlock(router->lock);
				if (callback != NULL && qrtr_asked_for(&server, service, instance)) {
					qrtr_call(callback, context, true, &server);
				}
			}
		}
	}
	lck_mtx_unlock(router->calling);
}

static void
qrtr_server_came(struct darwin_qrtr_router *router, const uint32_t words[4])
{
	const struct darwin_qrtr_server server = { words[0], words[1], words[2], words[3], true };
	int place = -1;

	lck_mtx_lock(router->lock);
	for (unsigned i = 0; i < countof(router->servers); i++) {
		if (router->servers[i].there && router->servers[i].node == server.node && router->servers[i].port == server.port) {
			place = (int)i;                 /* (one port, one service: the last word holds) */
			break;
		}
		if (!router->servers[i].there && place < 0) {
			place = (int)i;
		}
	}
	if (place >= 0) {
		router->servers[place] = server;
	}
	lck_mtx_unlock(router->lock);
	router->link->say("%s: qrtr: a service: %u (%#x), version %u, instance %u, at node %u port %u%s\n", router->link->who,
	    server.service, server.service, server.instance & 0xff, server.instance >> 8, server.node, server.port,
	    place < 0 ? ": NO ROOM TO REMEMBER IT" : "");
	qrtr_tell(router, &server, true);
}

/* One of their servers gone, or (bye) all of that node's. */
static void
qrtr_servers_gone(struct darwin_qrtr_router *router, bool bye, uint32_t node, uint32_t port)
{
	for (unsigned i = 0; i < countof(router->servers); i++) {
		struct darwin_qrtr_server server;
		bool gone;

		lck_mtx_lock(router->lock);
		server = router->servers[i];
		gone = server.there && server.node == node && (bye || server.port == port);
		router->servers[i].there = server.there && !gone;
		lck_mtx_unlock(router->lock);
		if (gone) {
			router->link->say("%s: qrtr: service %u at node %u port %u has gone\n", router->link->who, server.service,
			    server.node, server.port);
			qrtr_tell(router, &server, false);
		}
	}
}

unsigned
darwin_qrtr_services(struct darwin_qrtr_router *router)
{
	unsigned services = 0;

	lck_mtx_lock(router->lock);
	for (unsigned i = 0; i < countof(router->servers); i++) {
		services += router->servers[i].there;
	}
	lck_mtx_unlock(router->lock);
	return services;
}

/* ---- the name service: ours, for theirs ---------------------------------------------------------------- */

bool
darwin_qrtr_offer(const struct darwin_qrtr_port *port, uint32_t service, uint32_t instance)
{
	struct darwin_qrtr_router *router = port->router;
	bool offered = false;

	lck_mtx_lock(router->lock);
	for (unsigned i = 0; i < countof(router->offered) && !offered; i++) {
		if (!router->offered[i].there) {
			router->offered[i] = (struct darwin_qrtr_server){ service, instance, QRTR_US, port->number, true };
			offered = true;
		}
	}
	lck_mtx_unlock(router->lock);
	return offered;
}

void
darwin_qrtr_withdraw_all(struct darwin_qrtr_router *router)
{
	lck_mtx_lock(router->lock);
	bzero(router->offered, sizeof(router->offered));
	lck_mtx_unlock(router->lock);
}

/* Those of our services told to a node that match (0: any). How many that were. */
static unsigned
qrtr_announce(struct darwin_qrtr_router *router, uint32_t node, uint32_t service, uint32_t instance)
{
	unsigned told = 0;

	for (unsigned i = 0; i < countof(router->offered); i++) {
		struct qrtr_control packet = { .command = QRTR_NEW_SERVER };
		struct darwin_qrtr_server server;

		lck_mtx_lock(router->lock);
		server = router->offered[i];
		lck_mtx_unlock(router->lock);
		if (!server.there || (service != 0 && server.service != service) || (instance != 0 && server.instance != instance)) {
			continue;
		}
		packet.words[0] = server.service;
		packet.words[1] = server.instance;
		packet.words[2] = server.node;
		packet.words[3] = server.port;
		qrtr_control_out(router, QRTR_CONTROL, node, QRTR_CONTROL, &packet);
		told++;
	}
	return told;
}

/*
 * Their hello is answered once each time the channel is opened: two that answer every hello never end. A processor that
 * closes "IPCRTR" and opens it again starts its router afresh on it and says hello again; until ours comes back it takes us
 * for a node that is not there -- tells of no service, looks for ours in vain -- as on the first opening. What we offer is
 * told with the answer.
 */
static void
qrtr_hello(struct darwin_qrtr_router *router, uint32_t node)
{
	const struct qrtr_control hello = { .command = QRTR_HELLO };
	uint32_t opening;
	int error;

	router->hellos++;
	lck_mtx_lock(router->link->lock);
	opening = router->link->channel[router->channel].openings;
	lck_mtx_unlock(router->link->lock);
	if (opening == router->hello_answered) {
		return;
	}
	router->hello_answered = opening;
	error = qrtr_control_out(router, QRTR_CONTROL, node, QRTR_CONTROL, &hello);
	router->link->say("%s: qrtr: HELLO FROM NODE %u; ours to it: %s\n", router->link->who, node, error == 0 ? "SENT" : "NOT SENT");
	qrtr_announce(router, node, 0, 0);
}

/* They look for a service: ours that match, then the empty "new server" that ends the answer. */
static void
qrtr_looked_up(struct darwin_qrtr_router *router, uint32_t node, uint32_t service, uint32_t instance)
{
	const struct qrtr_control end = { .command = QRTR_NEW_SERVER };
	const unsigned told = qrtr_announce(router, node, service, instance);

	qrtr_control_out(router, QRTR_CONTROL, node, QRTR_CONTROL, &end);
	if (router->lookups++ < QRTR_LOOKUPS_SAID) {
		router->link->say("%s: qrtr: node %u looks for service %u (%#x), instance %u: %u of ours\n", router->link->who, node,
		    service, service, instance, told);
	}
}

/* ---- datagrams in --------------------------------------------------------------------------------------- */

/* The control port's part. */
static void
qrtr_control(struct darwin_qrtr_router *router, const struct qrtr_header *header, const struct qrtr_control *control)
{
	switch (control->command) {
	case QRTR_HELLO:
		qrtr_hello(router, header->from_node);
		break;
	case QRTR_NEW_SERVER:
		qrtr_server_came(router, control->words);
		break;
	case QRTR_DEL_SERVER:
		qrtr_servers_gone(router, false, control->words[2], control->words[3]);
		break;
	case QRTR_BYE:
		router->link->say("%s: qrtr: BYE from node %u\n", router->link->who, header->from_node);
		qrtr_servers_gone(router, true, header->from_node, 0);
		break;
	case QRTR_NEW_LOOKUP:
		qrtr_looked_up(router, header->from_node, control->words[0], control->words[1]);
		break;
	default:
		break;                                  /* (a client's going, and what else there is: nothing here wants it) */
	}
}

static bool
qrtr_is_control(const struct qrtr_header *header)
{
	return header->to_port == QRTR_CONTROL || header->type == QRTR_HELLO || header->type == QRTR_BYE ||
	       header->type == QRTR_NEW_SERVER || header->type == QRTR_DEL_SERVER || header->type == QRTR_NEW_LOOKUP;
}

/* A datagram for one of our ports, given to it. */
static void
qrtr_deliver(struct darwin_qrtr_router *router, const struct qrtr_header *header, const uint8_t *data)
{
	darwin_qrtr_receive_t receive = NULL;
	void *context = NULL;

	lck_mtx_lock(router->lock);
	for (unsigned p = 0; p < countof(router->ports) && header->to_port != 0; p++) {
		if (router->ports[p].number == header->to_port && header->type == QRTR_DATA) {
			receive = router->ports[p].receive;
			context = router->ports[p].context;
		}
	}
	lck_mtx_unlock(router->lock);
	if (receive != NULL) {
		receive(context, header->from_node, header->from_port, data, header->size);
	} else if (router->in <= QRTR_STRAYS_SAID) {
		router->link->say("%s: qrtr: a datagram of %u bytes from node %u port %u to our port %u: nobody here listens there\n",
		    router->link->who, header->size, header->from_node, header->from_port, header->to_port);
	}
}

/* A packet from the channel: one datagram. From the link's thread. */
void
darwin_qrtr_input(struct darwin_qrtr_router *router, const uint8_t *data, uint32_t length)
{
	struct qrtr_header header;
	uint32_t at;

	router->thread = current_thread();
	switch (qrtr_frame(data, length, &header, &at)) {
	case QRTR_FRAME_NO_DATAGRAM:
		router->link->say("%s: qrtr: %u bytes that are no datagram (they begin %#x)\n", router->link->who, length,
		    length != 0 ? data[0] : 0);
		return;
	case QRTR_FRAME_SIZE_WRONG:
		router->link->say("%s: qrtr: a datagram of %u bytes in a packet of %u: dropped\n", router->link->who, header.size, length);
		return;
	case QRTR_FRAME_OK:
		break;
	}
	lck_mtx_lock(router->calling);
	lck_mtx_lock(router->lock);
	router->in++;
	if (router->peer == 0) {
		router->peer = header.from_node;
	}
	lck_mtx_unlock(router->lock);
	if (header.confirm && header.type != QRTR_RESUME_TX) {
		/* the sender counts what it has sent to this port, and waits for this before it sends many more */
		const struct qrtr_control resume = { .command = QRTR_RESUME_TX, .words = { header.to_node, header.to_port } };

		qrtr_control_out(router, header.to_port, header.from_node, header.from_port, &resume);
	}
	if (header.type == QRTR_RESUME_TX) {
		/* (we never ask for one: GLINK's intents hold us back already) */
	} else if (qrtr_is_control(&header)) {
		struct qrtr_control control = { 0 };

		memcpy(&control, data + at, header.size < sizeof(control) ? header.size : sizeof(control));
		qrtr_control(router, &header, &control);
	} else {
		qrtr_deliver(router, &header, data + at);
	}
	lck_mtx_unlock(router->calling);
}

/* ---- the link, up and down ------------------------------------------------------------------------------ */

void
darwin_qrtr_start(struct darwin_qrtr_router *router)
{
	lck_mtx_lock(router->lock);
	router->in = router->out = router->hellos = router->lookups = router->hello_answered = router->peer = 0;
	lck_mtx_unlock(router->lock);
}

void
darwin_qrtr_down(struct darwin_qrtr_router *router)
{
	lck_mtx_lock(router->lock);
	bzero(router->servers, sizeof(router->servers));
	router->peer = 0;
	lck_mtx_unlock(router->lock);
}

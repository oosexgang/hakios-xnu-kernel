/*
 * Qualcomm's IPC router on one of our links: datagrams between a port of ours and a port of another processor, and its name
 * service, which says where a service is. One router for each processor beside ours that carries QRTR over GLINK
 * (bsd/dev/board/soc/glink.h); bsd/dev/board/soc/qrtr_router.c is the code for all of them. What the rest of the kernel uses of it is the four
 * calls of sys/board/qrtr.h: &router->ops.
 *
 * Protocol: Linux net/qrtr/af_qrtr.c, ns.c and smd.c. A datagram goes from a port of a node to a port of a node, one in each
 * GLINK packet, behind a header of eight words (bsd/dev/board/soc/qrtr_frame.h). When a link comes up each side says hello to the other's
 * control port and is told its services one by one ("new server": a service, an instance, a node, a port), and later their
 * going. We are node 1, Linux's default; the other side says who it is in what it sends.
 *
 * The life of a router: ports may be opened and services offered at any time. darwin_qrtr_start() before GLINK is started on
 * the link; then the link's one thread gives it what arrives on the channel (darwin_qrtr_input()) and, between packets, lets
 * new lookups be answered (darwin_qrtr_catch_up()); darwin_qrtr_down() when the link is down.
 */
#ifndef DARWIN_QRTR_ROUTER_H
#define DARWIN_QRTR_ROUTER_H

#include <kern/locks.h>
#include <kern/thread.h>
#include <sys/board/qrtr.h>
#include "glink.h"
#include "qrtr_frame.h"

#define DARWIN_QRTR_MAX         8192            /* the most a datagram holds, either way */
#define QRTR_FIRST_PORT         0x4000u         /* where Linux begins numbering ports that ask for no number */

struct darwin_qrtr_router;

struct darwin_qrtr_port {
	struct darwin_qrtr_router *router;
	uint32_t number;                        /* 0: free */
	darwin_qrtr_receive_t receive;
	darwin_qrtr_server_t server;
	void *context;
	struct {
		uint32_t service, instance;     /* the instance as on the wire: version | instance << 8; 0: any */
		bool asked;
		bool fresh;                     /* not yet told of the services that were there before it */
	} lookups[4];
};

struct darwin_qrtr_server {
	uint32_t service, instance, node, port;
	bool there;
};

struct darwin_qrtr_router {
	struct darwin_qrtr_ops ops;             /* DARWIN_QRTR_OPS; the router is found from it, so it stays the first */

	/* the driver's, set before the router is used */
	struct glink_link *link;
	unsigned channel;                       /* "IPCRTR"'s place among the link's */
	lck_mtx_t *lock;                        /* the tables below */
	lck_mtx_t *calling;                     /* held by the link's thread around a callback */

	/* bsd/dev/board/soc/qrtr_router.c's */
	/* (the link's: a port closed from a callback does not wait for that callback. The thread clears it when it ends: a new
	 * one at the same address must not be taken for it) */
	thread_t thread;
	struct darwin_qrtr_port ports[24];      /* (the modem's driver has 15 open, and one more for each of 4 files on their way) */
	uint32_t next_port;
	struct darwin_qrtr_server servers[64];  /* theirs */
	struct darwin_qrtr_server offered[4];   /* ours, told of on hello and on a lookup of theirs */
	uint32_t peer;                          /* the other side's node; 0: it has not said */
	uint32_t in, out, hellos, lookups;
	uint32_t hello_answered;                /* the opening of the channel (its count) whose hello has been answered; 0: none */
};

extern struct darwin_qrtr_port *darwin_qrtr_open(const struct darwin_qrtr_ops *ops, darwin_qrtr_receive_t receive,
    darwin_qrtr_server_t server, void *context);
extern int darwin_qrtr_send(struct darwin_qrtr_port *port, uint32_t node, uint32_t to, const void *data, size_t length);
extern int darwin_qrtr_lookup(struct darwin_qrtr_port *port, uint32_t service, uint32_t version, uint32_t instance);
extern void darwin_qrtr_close(struct darwin_qrtr_port *port);
#define DARWIN_QRTR_OPS         { .open = darwin_qrtr_open, .send = darwin_qrtr_send, .lookup = darwin_qrtr_lookup, .close = darwin_qrtr_close }

/* A service of ours at one of our ports, told of from now on. False: there are four already. */
extern bool darwin_qrtr_offer(const struct darwin_qrtr_port *port, uint32_t service, uint32_t instance);
extern void darwin_qrtr_withdraw_all(struct darwin_qrtr_router *router);

extern void darwin_qrtr_start(struct darwin_qrtr_router *router);
extern void darwin_qrtr_input(struct darwin_qrtr_router *router, const uint8_t *data, uint32_t length);
extern void darwin_qrtr_catch_up(struct darwin_qrtr_router *router);
extern void darwin_qrtr_down(struct darwin_qrtr_router *router);
extern unsigned darwin_qrtr_services(struct darwin_qrtr_router *router);        /* how many the other side offers now */

#endif /* DARWIN_QRTR_ROUTER_H */

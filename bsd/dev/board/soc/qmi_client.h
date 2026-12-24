/*
 * A client of one QMI service: a port of ours on a processor's QRTR router (bsd/dev/board/soc/qrtr_router.h), the service looked up there,
 * and requests to it. Its driver fills in who it is and what it does with an answer, and then only writes requests
 * (bsd/dev/board/soc/qmi_message.h):
 *
 *	static void dms_answered(struct darwin_qmi_client *c, const struct qmi_message *m);
 *	static struct darwin_qmi_client dms = { .name = "dms", .service = 2, .answered = dms_answered };
 *
 *	darwin_qmi_open(&dms, &router->ops);            the service is told of now, or when it comes
 *	darwin_qmi_request(&dms, &w, buffer, sizeof(buffer), 0x2e);
 *	qmi_write_tlv(&w, 1, 0, 1);
 *	darwin_qmi_send(&dms, &w);
 *
 * The answers and the service's coming and going are told from the router's thread; requests are sent from any. A service that goes and
 * comes again, as after a fault of the other processor, is another with the same number: what was asked of the first is not answered.
 */
#ifndef DARWIN_QMI_CLIENT_H
#define DARWIN_QMI_CLIENT_H

#include <stdbool.h>
#include <sys/types.h>
#include <sys/board/qrtr.h>
#include "qmi_message.h"

struct darwin_qmi_client {
	/* the driver's, set before it is opened */
	const char *name;                       /* in the log */
	uint32_t service;
	/* an answer or an indication, whole, from the service itself */
	void (*answered)(struct darwin_qmi_client *client, const struct qmi_message *message);
	void (*arrived)(struct darwin_qmi_client *client);      /* the service is there; NULL: not told */
	void (*left)(struct darwin_qmi_client *client);         /* ... and no more; NULL: not told */

	/* bsd/dev/board/soc/qmi_client.c's */
	const struct darwin_qrtr_ops *ops;
	struct darwin_qrtr_port *port;          /* NULL: not open */
	volatile bool there;
	uint32_t node, number;                  /* where the service is, while it is there */
	uint16_t transaction;                   /* the last one's number */
	uint32_t answers;                       /* so many have come */
};

/* Zero, or an error: no port was free for it, or it could not be asked for. Opened twice it is open once. */
extern int darwin_qmi_open(struct darwin_qmi_client *client, const struct darwin_qrtr_ops *ops);
/* Over: nothing is told of from here on. Not from a callback of the same router. */
extern void darwin_qmi_close(struct darwin_qmi_client *client);

/* A request begun in `room' bytes at `to', and the number its answer will have. */
extern uint16_t darwin_qmi_request(struct darwin_qmi_client *client, struct qmi_writer *w, void *to, size_t room, uint16_t id);
/* ... and sent. Zero, or an error: the service is not there (ENXIO), the request did not fit (EMSGSIZE), or the link's. */
extern int darwin_qmi_send(struct darwin_qmi_client *client, struct qmi_writer *w);
/* A request of nothing but its name. */
extern int darwin_qmi_ask(struct darwin_qmi_client *client, uint16_t id);

/* A message's result as it is said in the log: both 0 for a success, ~0 where it gives none (an indication). True: a success. */
extern bool darwin_qmi_succeeded(const struct qmi_message *message, uint32_t *result, uint32_t *error);

#endif /* DARWIN_QMI_CLIENT_H */

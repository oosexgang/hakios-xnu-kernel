/*
 * A client of one QMI service (bsd/dev/board/soc/qmi_client.h). Linux's is drivers/soc/qcom/qmi_interface.c, with a socket and a work queue
 * for what is here a port of the router's and its one thread.
 */
#include <sys/errno.h>
#include <sys/types.h>
#include <string.h>
#include "qmi_client.h"

static void
qmi_client_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	struct darwin_qmi_client *const client = context;
	struct qmi_message m;

	/* (a request to us is none of ours: we offer nothing here) */
	if (!client->there || node != client->node || port != client->number || !qmi_message_read(&m, data, length) ||
	    (m.kind != QMI_RESPONSE && m.kind != QMI_INDICATION)) {
		return;
	}
	client->answers++;
	client->answered(client, &m);
}

static void
qmi_client_server(void *context, bool arrived, uint32_t service, __unused uint32_t version, __unused uint32_t instance, uint32_t node,
    uint32_t port)
{
	struct darwin_qmi_client *const client = context;

	if (service != client->service) {
		return;
	}
	if (arrived && !client->there) {
		client->node = node;
		client->number = port;
		__atomic_store_n(&client->there, true, __ATOMIC_RELEASE);
		if (client->arrived != NULL) {
			client->arrived(client);
		}
	} else if (!arrived && client->there && node == client->node && port == client->number) {
		client->there = false;
		if (client->left != NULL) {
			client->left(client);
		}
	}
}

int
darwin_qmi_open(struct darwin_qmi_client *client, const struct darwin_qrtr_ops *ops)
{
	int error;

	if (client->port != NULL) {
		return 0;
	}
	client->ops = ops;
	client->there = false;
	client->answers = 0;
	client->port = ops->open(ops, qmi_client_receive, qmi_client_server, client);
	if (client->port == NULL) {
		return ENOBUFS;
	}
	error = ops->lookup(client->port, client->service, 0, 0);
	if (error != 0) {
		darwin_qmi_close(client);
	}
	return error;
}

void
darwin_qmi_close(struct darwin_qmi_client *client)
{
	if (client->port != NULL) {
		client->ops->close(client->port);
		client->port = NULL;
	}
	client->there = false;
}

uint16_t
darwin_qmi_request(struct darwin_qmi_client *client, struct qmi_writer *w, void *to, size_t room, uint16_t id)
{
	uint16_t transaction;

	/* (0 is no transaction's number: the service's own indications have it) */
	do {
		transaction = __atomic_add_fetch(&client->transaction, 1, __ATOMIC_RELAXED);
	} while (transaction == 0);
	qmi_write_begin(w, to, room, QMI_REQUEST, transaction, id);
	return transaction;
}

int
darwin_qmi_send(struct darwin_qmi_client *client, struct qmi_writer *w)
{
	const size_t length = qmi_write_end(w);

	if (length == 0) {
		return EMSGSIZE;
	}
	if (client->port == NULL || !__atomic_load_n(&client->there, __ATOMIC_ACQUIRE)) {
		return ENXIO;
	}
	return client->ops->send(client->port, client->node, client->number, w->to, length);
}

int
darwin_qmi_ask(struct darwin_qmi_client *client, uint16_t id)
{
	uint8_t packet[QMI_HEADER_SIZE];
	struct qmi_writer w;

	(void)darwin_qmi_request(client, &w, packet, sizeof(packet), id);
	return darwin_qmi_send(client, &w);
}

bool
darwin_qmi_succeeded(const struct qmi_message *message, uint32_t *result, uint32_t *error)
{
	uint16_t r, e;

	*result = *error = ~0u;
	if (!qmi_message_result(message, &r, &e)) {
		return false;
	}
	*result = r;
	*error = e;
	return r == QMI_RESULT_SUCCESS;
}

/* Minimal, transport-independent QMI NAS network state for cellular UI clients. */
#ifndef _SYS_DARWIN_NAS_H_
#define _SYS_DARWIN_NAS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct darwin_nas_state {
	bool registered;
	bool has_signal;
	uint8_t radio_interface; /* QMI NAS: 4 GSM, 5 UMTS, 8 LTE, 12 NR */
	int16_t dbm;            /* LTE/NR RSRP; GSM/UMTS RSSI */
	uint8_t bars;           /* 0 until registration and a valid signal reading */
	uint8_t serving_radio;  /* the radio it is registered on, numbered the same; 0: none told */
	uint8_t calls, packets; /* attached for calls, and for packets: 1 yes, 2 no, 0 not known */
	uint16_t mcc, mnc;      /* the current PLMN (serving system TLV 0x12); 0: none told */
	char operator_name[32]; /* its description, as the network gives it; "" when none */
};

/* Apply one complete QMI NAS frame. 1: state changed; 0: ignored; -1: malformed. */
int darwin_nas_apply(struct darwin_nas_state *state, const void *frame, size_t length);

struct darwin_qrtr_ops;
struct darwin_qrtr_port;

/* One NAS service client on a specified processor's QRTR transport. Callbacks are serialized
 * by that transport; the caller must synchronize a state read on any other thread. */
struct darwin_nas_client {
	const struct darwin_qrtr_ops *transport;
	struct darwin_qrtr_port *port;
	struct darwin_nas_state state;
	void (*changed)(void *context, const struct darwin_nas_state *state);
	void *context;
	uint32_t peer_node, peer_port;
	uint16_t transaction;
	uint32_t answers;       /* NAS frames received, changed or not */
	bool connected;
};

int darwin_nas_client_open(struct darwin_nas_client *client, const struct darwin_qrtr_ops *transport,
    void (*changed)(void *, const struct darwin_nas_state *), void *context);
/* Get Serving System and Get Signal Info. Poll regularly until indications are configured. */
int darwin_nas_client_poll(struct darwin_nas_client *client);
void darwin_nas_client_close(struct darwin_nas_client *client);

#endif

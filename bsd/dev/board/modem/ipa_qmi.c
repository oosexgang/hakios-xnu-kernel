/*
 * The IPA's handshake with the modem (Linux's drivers/net/ipa/ipa_qmi.c).
 *
 * The modem's IPA driver and the application processor's agree on the IPA's local memory over QMI before the modem uses the IPA: the
 * application processor hosts service 0x31 instance 1 (the modem registers for an indication there, 0x20, and says when its driver is
 * up, 0x35), and asks the modem's service 0x31 instance 2 to initialize its driver (0x21) with where everything is in that memory
 * (bsd/dev/board/modem/ipa_memory.h), then tells it that all is complete (indication 0x22). Without this the modem's LTE downlink task dies
 * on a null pointer the moment the modem goes online (23 October: enl2_dl, three of three).
 *
 * After it the modem asks for the IPA's configuration (0x27), has its uplink filter rules installed (0x23) and tells that they are
 * (0x24); Android's driver answers each with success and little else, and so does this one.
 *
 *   modem_no_ipa_qmi=1     no IPA handshake
 *   modem_ipa_no_probe=1   the IPA handshake without the probe that follows it
 *   modem_ipa_routes=N     how many entries of each route table are the modem's (default 8)
 *   modem_ipa_skip_uc=1    the modem told that the IPA's microcontroller is loaded already
 */
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include "ipa_memory.h"
#include "kernel.h"
#include "mpss.h"
#include "option.h"
#include "qmi_message.h"

#define IPA_QMI_SERVICE                 0x31
#define IPA_HOST_INSTANCE               0x101   /* version 1, instance 1: ours */

#define IPA_QMI_INDICATION_REGISTER     0x20
#define IPA_QMI_INIT_DRIVER             0x21
#define IPA_QMI_INIT_COMPLETE           0x22
#define IPA_QMI_INSTALL_FILTER_RULE     0x23
#define IPA_QMI_FILTER_INSTALLED_NOTIF  0x24
#define IPA_QMI_CONFIG                  0x27
#define IPA_QMI_DRIVER_INIT_COMPLETE    0x35
#define IPA_QMI_NO_SUCH_MESSAGE         0x7fff  /* one the service has no handler for: the probe */

/*
 * The filter rules in INSTALL_FILTER_RULE: a count and that many structures on the wire (ipa_filter_spec_ex_type_v01 as
 * ipa_qmi_service_v01.c encodes it: the arrays inside are of fixed length): ip_type 4, filter_rule 150, action 4, valid 1, route
 * index 4, valid 1, mux id 4, and then the rule's id.
 */
#define IPA_TLV_RULES                   0x15
#define IPA_TLV_RULE_IDS                0x11
#define IPA_RULE_SIZE                   173
#define IPA_RULE_ID_AT                  168     /* (byte 163 in cycle 28 made the modem assert on the ids) */
#define IPA_RULES_MAX                   64

static struct darwin_qrtr_port *ipa_host_port;          /* our service's */
static struct darwin_qrtr_port *ipa_client_port;        /* ... and the one that speaks to the modem's */
static uint32_t ipa_modem_node, ipa_modem_port;         /* the modem's service; 0: not seen */
static uint32_t ipa_register_node, ipa_register_port;   /* who asked for the indication */
static bool ipa_indication_wanted, ipa_indication_sent, ipa_driver_ready;
static uint16_t ipa_transaction;                        /* of the INIT_DRIVER sent last: never 0 */
static uint32_t ipa_memory_at;                          /* where the local memory begins in the IPA's shared memory */

/* ---- our service: the modem's requests ------------------------------------------------------------------------- */

/* A message of ours with success and nothing else: an answer, or an indication. */
static void
ipa_success(uint32_t node, uint32_t port, uint8_t kind, uint16_t transaction, uint16_t id)
{
	uint8_t packet[16];
	struct qmi_writer w;

	qmi_write_begin(&w, packet, sizeof(packet), kind, transaction, id);
	qmi_write_result(&w, QMI_RESULT_SUCCESS, QMI_ERR_NONE);
	darwin_qrtr_send(ipa_host_port, node, port, packet, qmi_write_end(&w));
}

/* The indication that all is set up, once there is somebody to tell and the modem's driver has taken the layout. */
static void
ipa_init_complete(void)
{
	if (ipa_indication_wanted && !ipa_indication_sent && ipa_driver_ready) {
		ipa_success(ipa_register_node, ipa_register_port, QMI_INDICATION, 0, IPA_QMI_INIT_COMPLETE);
		ipa_indication_sent = true;
		darwin_mpss_tell("mpss: ipa: the modem is told that the IPA is all set up (indication %#x)\n", IPA_QMI_INIT_COMPLETE);
	}
}

/*
 * The modem's uplink filter rules, to be installed in the IPA by the application processor. Android answers with the rules' ids
 * echoed (a count and the ids), which is what is done here; the rules themselves go nowhere yet.
 */
static void
ipa_filter_rules(const struct qmi_message *m, uint32_t node, uint32_t port)
{
	uint8_t packet[QMI_HEADER_SIZE + 7 + QMI_TLV_HEADER_SIZE + 1 + 4 * IPA_RULES_MAX];
	struct qmi_writer w;
	uint16_t size = 0;
	const uint8_t *list = qmi_message_tlv(m, IPA_TLV_RULES, &size);
	const unsigned count = list != NULL && size >= 1 ? list[0] : 0;

	if (list == NULL || size != 1 + count * IPA_RULE_SIZE || count > IPA_RULES_MAX) {
		ipa_success(node, port, QMI_RESPONSE, m->transaction, m->id);
		darwin_mpss_say("mpss: ipa: the modem's filter rules (%u, %u bytes) are not of the shape this knows: answered with success "
		    "alone\n", count, size);
		return;
	}
	qmi_write_begin(&w, packet, sizeof(packet), QMI_RESPONSE, m->transaction, m->id);
	qmi_write_result(&w, QMI_RESULT_SUCCESS, QMI_ERR_NONE);
	qmi_write_open(&w, IPA_TLV_RULE_IDS);
	qmi_write_number(&w, count, 1);
	for (unsigned r = 0; r < count; r++) {
		qmi_write_bytes(&w, list + 1 + r * IPA_RULE_SIZE + IPA_RULE_ID_AT, 4);
	}
	qmi_write_close(&w);
	darwin_qrtr_send(ipa_host_port, node, port, packet, qmi_write_end(&w));
	darwin_mpss_say("mpss: ipa: the modem's %u filter rules taken (not installed), their ids answered\n", count);
}

/* The modem's requests to our IPA service. From the link's thread. */
static void
ipa_host_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	struct qmi_message m;

	if (!qmi_message_read(&m, data, length) || m.kind != QMI_REQUEST) {
		return;
	}
	if (m.id == IPA_QMI_INSTALL_FILTER_RULE) {
		ipa_filter_rules(&m, node, port);
		return;
	}
	ipa_success(node, port, QMI_RESPONSE, m.transaction, m.id);
	switch (m.id) {
	case IPA_QMI_INDICATION_REGISTER:
		ipa_register_node = node;
		ipa_register_port = port;
		ipa_indication_wanted = true;
		darwin_mpss_say("mpss: ipa: the modem registers for the IPA's indication (node %u port %u)\n", node, port);
		ipa_init_complete();
		break;
	case IPA_QMI_DRIVER_INIT_COMPLETE:
		darwin_mpss_say("mpss: ipa: the modem says its IPA driver is up\n");
		ipa_init_complete();
		break;
	default:
		darwin_mpss_say("mpss: ipa: the modem's request %#x (%s) answered with success\n", m.id, m.id == IPA_QMI_CONFIG ?
		    "configuration" : m.id == IPA_QMI_FILTER_INSTALLED_NOTIF ? "filters installed" : "not known here");
		break;
	}
}

/* ---- the modem's service: its driver asked to initialize ------------------------------------------------------- */

/*
 * The local memory as the request says it: where a region begins and where it ends, where a table begins and which of its entries is the
 * modem's last, or where something begins and how long it is.
 */
static void
ipa_region(struct qmi_writer *w, uint8_t type, uint32_t offset, uint32_t size)
{
	qmi_write_tlv_pair(w, type, ipa_memory_at + offset, ipa_memory_at + offset + size - 1);
}

static void
ipa_routes(struct qmi_writer *w, uint8_t type, uint32_t offset, uint32_t last)
{
	qmi_write_tlv_pair(w, type, ipa_memory_at + offset, last);
}

static void
ipa_start(struct qmi_writer *w, uint8_t type, uint32_t offset)
{
	qmi_write_tlv(w, type, ipa_memory_at + offset, 4);
}

static void
ipa_init_driver(void)
{
	uint8_t packet[200];
	struct qmi_writer w;
	size_t length;
	/*
	 * the route tables' entries the modem may use: 0 to 7 of 15 (Android's driver: v4_modem_rt_index_hi 7; its log "num_indices 7")
	 */
	uint32_t routes = 8;

	PE_parse_boot_argn("modem_ipa_routes", &routes, sizeof(routes));
	ipa_transaction = (uint16_t)(ipa_transaction + 1 == 0x10000 ? 1 : ipa_transaction + 1);

	/* the types are those of Linux's struct ipa_init_modem_driver_req (ipa_qmi_msg.c), which are Android's */
	qmi_write_begin(&w, packet, sizeof(packet), QMI_REQUEST, ipa_transaction, IPA_QMI_INIT_DRIVER);
	qmi_write_tlv(&w, 0x10, 3, 4);          /* platform: 3 = MSM Android (Android's log: "platform_type 3"; 1 is a data card) */
	ipa_region(&w, 0x11, IPA_MEM_MODEM_HEADER, IPA_MEM_MODEM_HEADER_SIZE);
	ipa_routes(&w, 0x12, IPA_MEM_V4_ROUTE, routes - 1);
	ipa_routes(&w, 0x13, IPA_MEM_V6_ROUTE, routes - 1);
	ipa_start(&w, 0x14, IPA_MEM_V4_FILTER);
	ipa_start(&w, 0x15, IPA_MEM_V6_FILTER);
	qmi_write_tlv_pair(&w, 0x16, ipa_memory_at + IPA_MEM_MODEM, IPA_MEM_MODEM_SIZE);        /* (this one: where, and how long) */
	qmi_write_tlv(&w, 0x17, 16, 4);         /* our endpoint for its control messages (AP_MODEM_RX) */
	/*
	 * 0x18 is "is_ssr_bootup" to Android's driver (skip_uc_load to Linux's): whether the modem is being restarted with the IPA's
	 * microcontroller already loaded. Android leaves it out on the first boot (its log: "is_ssr_bootup 0", not sent), and the modem
	 * then loads the microcontroller itself (its "booted" events follow the answer).
	 */
	if (darwin_boot_option("modem_ipa_skip_uc")) {
		qmi_write_tlv(&w, 0x18, 1, 1);
	}
	ipa_region(&w, 0x19, IPA_MEM_MODEM_PROC_CONTEXT, IPA_MEM_MODEM_PROC_CONTEXT_SIZE);
	ipa_routes(&w, 0x1b, IPA_MEM_V4_ROUTE_HASHED, routes - 1);
	ipa_routes(&w, 0x1c, IPA_MEM_V6_ROUTE_HASHED, routes - 1);
	ipa_start(&w, 0x1d, IPA_MEM_V4_FILTER_HASHED);
	ipa_start(&w, 0x1e, IPA_MEM_V6_FILTER_HASHED);
	ipa_start(&w, 0x1f, IPA_MEM_MODEM_QUOTA_STATS);
	qmi_write_tlv(&w, 0x20, IPA_MEM_MODEM_QUOTA_STATS_SIZE, 4);
	ipa_start(&w, 0x21, IPA_MEM_DROP_STATS);
	qmi_write_tlv(&w, 0x22, IPA_MEM_DROP_STATS_SIZE, 4);
	length = qmi_write_end(&w);

	darwin_mpss_say("mpss: ipa: about to ask the modem's IPA driver (node %u port %u) to initialize with the IPA's memory layout (%u "
	    "bytes, offset %#x)\n", ipa_modem_node, ipa_modem_port, (unsigned)length, ipa_memory_at);
	if (darwin_qrtr_send(ipa_client_port, ipa_modem_node, ipa_modem_port, packet, length) != 0) {
		darwin_mpss_say("mpss: ipa: INIT_DRIVER not sent\n");
	}
	if (!darwin_boot_option("modem_ipa_no_probe")) {
		/*
		 * A probe: a request of a message the service has no handler for. A QMI service answers it with an error (invalid message
		 * id) at once -- or, if the modem's IPA driver is stuck before its service's loop, not at all. Whether anything comes back
		 * tells which (24 October: INIT_DRIVER got no answer).
		 */
		qmi_write_begin(&w, packet, sizeof(packet), QMI_REQUEST, 0x7e, IPA_QMI_NO_SUCH_MESSAGE);
		if (darwin_qrtr_send(ipa_client_port, ipa_modem_node, ipa_modem_port, packet, qmi_write_end(&w)) == 0) {
			darwin_mpss_say("mpss: ipa: a probe sent to the modem's IPA service too (message %#x, transaction 0x7e): an error back "
			    "means it listens\n", IPA_QMI_NO_SUCH_MESSAGE);
		}
	}
}

/* The modem's answer to our INIT_DRIVER. From the link's thread. */
static void
ipa_client_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *bytes = data;
	uint16_t result, error;
	struct qmi_message m;
	char shown[3 * 24 + 1];

	/* every datagram on this port is shown: on 24 October the modem's answer was waited for in vain, if it came at all */
	shown[0] = 0;
	for (size_t i = 0; i < length && i < 24; i++) {
		snprintf(shown + 3 * i, sizeof(shown) - 3 * i, " %02x", bytes[i]);
	}
	darwin_mpss_say("mpss: ipa: from node %u port %u, %u bytes:%s%s\n", node, port, (unsigned)length, shown, length > 24 ? " ..." : "");
	if (!qmi_message_read(&m, data, length) || m.kind != QMI_RESPONSE || node != ipa_modem_node || port != ipa_modem_port) {
		return;
	}
	/*
	 * (the answer to the INIT_DRIVER sent last, by its transaction: a late answer to one sent before, to a service of the modem's
	 * that has gone and come back since, is not this one's)
	 */
	if (m.id == IPA_QMI_INIT_DRIVER && m.transaction == ipa_transaction && qmi_message_result(&m, &result, &error)) {
		darwin_mpss_tell("mpss: ipa: the modem %s our INIT_DRIVER (result %u, error %u)\n", result == 0 ? "ACCEPTS" : "REFUSES", result,
		    error);
		ipa_driver_ready = result == 0;
		ipa_init_complete();
	}
}

/* The modem's service has come, or gone. From the link's thread. */
static void
ipa_client_server(__unused void *context, bool arrived, uint32_t service, __unused uint32_t version, uint32_t instance, uint32_t node,
    uint32_t port)
{
	if (service != IPA_QMI_SERVICE || instance != 2) {
		return;
	}
	/* (a new INIT_DRIVER, and its answer and the indication after it, this service's: none of the last one's kept) */
	ipa_driver_ready = ipa_indication_sent = false;
	if (arrived) {
		ipa_modem_node = node;
		ipa_modem_port = port;
		ipa_init_driver();
	} else {
		ipa_modem_node = ipa_modem_port = 0;
		ipa_indication_wanted = false;
	}
}

/* ---- the service ------------------------------------------------------------------------------------------------- */

bool
darwin_ipa_qmi_start(struct darwin_qrtr_router *router, uint32_t memory_at)
{
	if (darwin_boot_option("modem_no_ipa_qmi")) {
		return false;
	}
	ipa_memory_at = memory_at;
	ipa_driver_ready = ipa_indication_sent = ipa_indication_wanted = false;
	if (ipa_host_port == NULL) {
		ipa_host_port = darwin_qrtr_open(&router->ops, ipa_host_receive, NULL, NULL);
	}
	if (ipa_client_port == NULL) {
		ipa_client_port = darwin_qrtr_open(&router->ops, ipa_client_receive, ipa_client_server, NULL);
		if (ipa_client_port != NULL) {
			darwin_qrtr_lookup(ipa_client_port, IPA_QMI_SERVICE, 1, 2);
		}
	}
	return ipa_host_port != NULL && ipa_client_port != NULL && darwin_qrtr_offer(ipa_host_port, IPA_QMI_SERVICE, IPA_HOST_INSTANCE);
}

void
darwin_ipa_qmi_stop(void)
{
	if (ipa_host_port != NULL) {
		darwin_qrtr_close(ipa_host_port);
		ipa_host_port = NULL;
	}
	if (ipa_client_port != NULL) {
		darwin_qrtr_close(ipa_client_port);
		ipa_client_port = NULL;
	}
	ipa_modem_node = ipa_modem_port = 0;
}

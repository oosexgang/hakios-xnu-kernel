/*
 * The modem put online: its device management service (QMI DMS, service 2).
 *
 * The modem starts in low power, or offline, and stays there until somebody asks for more, which on Android is the RIL's first act
 * (Set Operating Mode 0x2e). From offline it does not go straight online: Qualcomm's allow offline, low power, online (ModemManager and
 * qmicli users meet the same refusal, error 52, and go the long way), so that is tried when the short way is refused.
 */
#include <sys/types.h>
#include <libkern/libkern.h>
#include "kernel.h"
#include "mpss.h"
#include "qmi_client.h"
#include "time.h"

#define DMS_SERVICE             2
#define DMS_GET_OPERATING_MODE  0x002d
#define DMS_SET_OPERATING_MODE  0x002e
#define DMS_ONLINE              0
#define DMS_LOW_POWER           1
#define DMS_NOT_FROM_OFFLINE    52              /* the error of a step that is not allowed from where it is */

static void dms_answered(struct darwin_qmi_client *client, const struct qmi_message *m);
static struct darwin_qmi_client dms = { .name = "dms", .service = DMS_SERVICE, .answered = dms_answered };

/*
 * The one answer that is waited for, by its transaction: a late answer to the question of the mode, or to a request that timed out, is
 * not to be taken for the answer to the request to go online.
 */
static struct {
	volatile uint16_t transaction;
	volatile bool here;
	uint32_t result, error;
} waited;

/* What mode it is in and why: the answer to DMS_GET_OPERATING_MODE. */
static void
dms_tell_mode(const struct qmi_message *m)
{
	static const char *const modes[] = { "ONLINE", "LOW POWER", "factory test", "OFFLINE", "resetting", "shutting down",
		"PERSISTENT LOW POWER", "mode-only low power", "network test" };
	uint64_t mode = ~0ull, reason = ~0ull, restricted = ~0ull;

	(void)qmi_message_number(m, 0x01, 1, &mode);
	(void)qmi_message_number(m, 0x10, 2, &reason);          /* bits: the host's image, the PRI image, its version, memory full */
	(void)qmi_message_number(m, 0x11, 1, &restricted);      /* the hardware keeps it there (the W_DISABLE pin) */
	darwin_mpss_tell("mpss: dms: THE MODEM'S OPERATING MODE IS %u (%s); offline reason %#x%s; hardware restricted %u\n", (uint32_t)mode,
	    mode < countof(modes) ? modes[mode] : "?", (uint32_t)reason, reason == ~0ull ? " (not told)" : "", (uint32_t)restricted);
}

/* From the link's thread. */
static void
dms_answered(__unused struct darwin_qmi_client *client, const struct qmi_message *m)
{
	uint32_t result, error;

	if (m->kind != QMI_RESPONSE) {
		return;
	}
	(void)darwin_qmi_succeeded(m, &result, &error);
	darwin_mpss_say("mpss: dms: < message %#x, transaction %u: result %u, error %u\n", m->id, m->transaction, result, error);
	if (m->id == DMS_GET_OPERATING_MODE) {
		dms_tell_mode(m);
	}
	if (m->transaction == waited.transaction && !waited.here) {
		waited.result = result;
		waited.error = error;
		__atomic_store_n(&waited.here, true, __ATOMIC_RELEASE);
	}
}

/* A request of at most one TLV of a byte, and its answer waited for. False: not sent, or not answered in time. */
static bool
dms_transact(uint16_t id, const uint8_t *value, unsigned wait_ms)
{
	uint8_t packet[16];
	struct qmi_writer w;
	int error;

	waited.here = true;                     /* (what still comes is for nobody) */
	waited.transaction = darwin_qmi_request(&dms, &w, packet, sizeof(packet), id);
	waited.here = false;
	if (value != NULL) {
		qmi_write_tlv(&w, 1, *value, 1);
	}
	error = darwin_qmi_send(&dms, &w);
	if (error != 0) {
		darwin_mpss_say("mpss: dms: message %#x is NOT SENT (%d)\n", id, error);
		return false;
	}
	for (unsigned ms = 0; ms < wait_ms; ms++) {
		if (__atomic_load_n(&waited.here, __ATOMIC_ACQUIRE)) {
			return true;
		}
		sleep_ms(1);
	}
	return waited.here;
}

/* The mode it is in asked, for the log, and then another asked for. */
static bool
dms_set_mode(uint8_t mode)
{
	(void)dms_transact(DMS_GET_OPERATING_MODE, NULL, 3000);
	darwin_mpss_say("mpss: dms: about to ask for operating mode %u (0 online, 1 low power), at node %u port %u\n", mode, dms.node,
	    dms.number);
	waited.error = 0;
	if (!dms_transact(DMS_SET_OPERATING_MODE, &mode, 5000)) {
		darwin_mpss_say("mpss: dms: NO ANSWER within 5 s\n");
		return false;
	}
	darwin_mpss_tell("mpss: dms: mode %u: %s (result %u, error %u)\n", mode, waited.result == 0 ? "THE MODEM AGREES" :
	    "THE MODEM REFUSES", waited.result, waited.error);
	return waited.result == QMI_RESULT_SUCCESS;
}

bool
darwin_dms_online(void)
{
	if (!dms.there) {
		return false;
	}
	if (dms_set_mode(DMS_ONLINE)) {
		return true;
	}
	if (waited.error == DMS_NOT_FROM_OFFLINE && dms_set_mode(DMS_LOW_POWER)) {
		sleep_ms(2000);
		return dms_set_mode(DMS_ONLINE);
	}
	return false;
}

bool
darwin_dms_there(void)
{
	return dms.there;
}

bool
darwin_dms_start(struct darwin_qrtr_router *router)
{
	return darwin_qmi_open(&dms, &router->ops) == 0;
}

void
darwin_dms_stop(void)
{
	darwin_qmi_close(&dms);
}

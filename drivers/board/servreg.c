/*
 * The service registry's locator (Linux's pd-mapper): where the modem is told which of its domains a service is in.
 *
 * The modem's protection domains register their services with a registry whose locator (QMI service 64) is the application
 * processor's: asked for a service by name ("tms/servreg", "gps/gps_service"), it answers with the domains that provide it
 * ("msm/modem/root_pd") and their QMI instance. Linux's pd-mapper reads the table from the *.jsn files beside the firmware; here they
 * are read from /fw/image (the phone's own), each one domain with its services.
 */
#include <sys/param.h>
#include <kern/kalloc.h>
#include <libkern/libkern.h>
#include "kernel.h"
#include "mpss.h"
#include "qmi_message.h"
#include "text.h"

#define SERVREG_SERVICE         64
#define SERVREG_INSTANCE        257             /* what pd-mapper publishes: version 257 */
#define SERVREG_GET_DOMAIN_LIST 0x21
#define SERVREG_PFR             0x24            /* "a domain has failed", for the log: nothing is restarted here */

/* a question's and an answer's TLVs */
#define SERVREG_TLV_NAME        0x01
#define SERVREG_TLV_TOTAL       0x10            /* how many domains there are in all */
#define SERVREG_TLV_REVISION    0x11            /* the table's */
#define SERVREG_TLV_DOMAINS     0x12            /* their list */

static struct {
	char service[48];                       /* provider/service */
	char domain[48];                        /* soc/domain/subdomain */
	uint32_t instance;
} servreg_map[32];
static unsigned servreg_maps;

static struct darwin_qrtr_port *servreg_port;
static uint32_t servreg_asked;

/* ---- the table ------------------------------------------------------------------------------------------------ */

/*
 * The value after "key": in a JSON file of the registry's simple shape -- a text without its quotes, or a number's digits -- and where
 * the file goes on after it; NULL: there is none between `from' and `end'.
 */
static const char *
servreg_value(const char *from, const char *end, const char *key, char *out, size_t out_size)
{
	char quoted[48];
	const char *at, *close;

	snprintf(quoted, sizeof(quoted), "\"%s\"", key);
	at = strnstr(from, quoted, (size_t)(end - from));
	if (at == NULL) {
		return NULL;
	}
	at += strlen(quoted);
	while (at < end && (*at == ':' || *at == ' ' || *at == '\t' || *at == '\n' || *at == '\r')) {
		at++;
	}
	if (at >= end) {
		return NULL;
	}
	if (*at == '"') {
		for (close = ++at; close < end && *close != '"'; close++) {
		}
		if (close >= end) {
			return NULL;
		}
		snprintf(out, out_size, "%.*s", (int)(close - at), at);
		return close + 1;
	}
	for (close = at; close < end && ((*close >= '0' && *close <= '9') || *close == '-'); close++) {
	}
	snprintf(out, out_size, "%.*s", (int)(close - at), at);
	return close;
}

/* One file: a domain, and the services it provides. False: it is not of the shape this reads. */
static bool
servreg_read(const char *text, const char *end)
{
	char soc[24], domain[24], subdomain[24], instance[16], provider[24], service[24];

	if (servreg_value(text, end, "soc", soc, sizeof(soc)) == NULL ||
	    servreg_value(text, end, "domain", domain, sizeof(domain)) == NULL ||
	    servreg_value(text, end, "subdomain", subdomain, sizeof(subdomain)) == NULL ||
	    servreg_value(text, end, "qmi_instance_id", instance, sizeof(instance)) == NULL) {
		return false;
	}
	while (servreg_maps < countof(servreg_map) &&
	    (text = servreg_value(text, end, "provider", provider, sizeof(provider))) != NULL &&
	    servreg_value(text, end, "service", service, sizeof(service)) != NULL) {
		snprintf(servreg_map[servreg_maps].service, sizeof(servreg_map[0].service), "%s/%s", provider, service);
		snprintf(servreg_map[servreg_maps].domain, sizeof(servreg_map[0].domain), "%s/%s/%s", soc, domain, subdomain);
		servreg_map[servreg_maps].instance = (uint32_t)strtoul(instance, NULL, 10);
		servreg_maps++;
	}
	return true;
}

#define SERVREG_FILE_MOST       (64u << 10)     /* (they have a few hundred bytes) */

void
darwin_servreg_load(void)
{
	static const char *const files[] = { "modemr.jsn", "adspr.jsn", "adsps.jsn", "adspua.jsn", "battmgr.jsn", "cdspr.jsn", "wpssr.jsn" };
	unsigned read = 0;

	servreg_maps = 0;
	for (unsigned f = 0; f < countof(files); f++) {
		char name[64];
		struct darwin_firmware file;

		snprintf(name, sizeof(name), "image/%s", files[f]);
		if (!darwin_firmware_read(&file, "fw", name, SERVREG_FILE_MOST)) {
			continue;                       /* (not every phone has each of these domains) */
		}
		if (servreg_read((const char *)file.data, (const char *)file.data + file.size)) {
			read++;
		} else {
			darwin_mpss_say("mpss: servreg: fw/%s: not of the shape this reads\n", name);
		}
		darwin_firmware_release(&file);
	}
	darwin_mpss_say("mpss: servreg: %u services, from %u of %u files\n", servreg_maps, read, (unsigned)countof(files));
	for (unsigned i = 0; i < servreg_maps; i++) {
		darwin_mpss_say("mpss: servreg:   %s at %s, instance %u\n", servreg_map[i].service, servreg_map[i].domain,
		    servreg_map[i].instance);
	}
}

/* ---- questions ------------------------------------------------------------------------------------------------ */

/* The domains that provide the service of that name, into the answer. Returns how many there are. */
static unsigned
servreg_domains(struct qmi_writer *w, const char *wanted)
{
	unsigned found = 0;

	for (unsigned i = 0; i < servreg_maps; i++) {
		found += strcmp(servreg_map[i].service, wanted) == 0;
	}
	qmi_write_result(w, QMI_RESULT_SUCCESS, QMI_ERR_NONE);
	qmi_write_tlv(w, SERVREG_TLV_TOTAL, found, 2);
	qmi_write_tlv(w, SERVREG_TLV_REVISION, 1, 2);
	if (found == 0) {
		return 0;
	}
	/* each: its name, with a byte of length; its instance; and whether there is service data, and that */
	qmi_write_open(w, SERVREG_TLV_DOMAINS);
	qmi_write_number(w, found, 1);
	for (unsigned i = 0; i < servreg_maps; i++) {
		const size_t length = strlen(servreg_map[i].domain);

		if (strcmp(servreg_map[i].service, wanted) != 0) {
			continue;
		}
		qmi_write_number(w, length, 1);
		qmi_write_bytes(w, servreg_map[i].domain, length);
		qmi_write_number(w, servreg_map[i].instance, 4);
		qmi_write_number(w, 0, 1);              /* (no service data) */
		qmi_write_number(w, 0, 4);
	}
	qmi_write_close(w);
	return found;
}

/* A question to the locator, answered. From the link's thread. */
static void
servreg_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	/* (every entry of the table in one answer, which is more than there are of one name) */
	uint8_t answer[64 + sizeof(servreg_map[0].domain) * countof(servreg_map) + 10 * countof(servreg_map)];
	char wanted[64], shown[64];
	const uint8_t *value;
	struct qmi_message m;
	struct qmi_writer w;
	uint16_t size = 0;
	unsigned found;

	if (!qmi_message_read(&m, data, length) || m.kind != QMI_REQUEST) {
		return;
	}
	servreg_asked++;
	value = qmi_message_tlv(&m, SERVREG_TLV_NAME, &size);
	snprintf(wanted, sizeof(wanted), "%.*s", (int)MIN(size, sizeof(wanted) - 1), value != NULL ? (const char *)value : "");
	darwin_printable(shown, sizeof(shown), wanted, sizeof(wanted));
	qmi_write_begin(&w, answer, sizeof(answer), QMI_RESPONSE, m.transaction, m.id);
	switch (m.id) {
	case SERVREG_GET_DOMAIN_LIST:
		found = servreg_domains(&w, wanted);
		darwin_mpss_say("mpss: servreg: the modem asks where \"%s\" is: %u domain%s\n", shown, found, found == 1 ? "" : "s");
		break;
	case SERVREG_PFR:
		darwin_mpss_say("mpss: servreg: the modem reports a failure of \"%s\"\n", shown);
		qmi_write_result(&w, QMI_RESULT_SUCCESS, QMI_ERR_NONE);
		break;
	default:
		darwin_mpss_say("mpss: servreg: a request this does not know (%#x)\n", m.id);
		qmi_write_result(&w, QMI_RESULT_FAILURE, QMI_ERR_MALFORMED);
		break;
	}
	length = qmi_write_end(&w);
	if (length != 0) {
		darwin_qrtr_send(servreg_port, node, port, answer, length);
	}
}

/* ---- the service ----------------------------------------------------------------------------------------------- */

bool
darwin_servreg_start(struct darwin_qrtr_router *router)
{
	if (servreg_port == NULL) {
		servreg_port = darwin_qrtr_open(&router->ops, servreg_receive, NULL, NULL);
	}
	return servreg_port != NULL && darwin_qrtr_offer(servreg_port, SERVREG_SERVICE, SERVREG_INSTANCE);
}

void
darwin_servreg_stop(void)
{
	if (servreg_port != NULL) {
		darwin_qrtr_close(servreg_port);
		servreg_port = NULL;
	}
}

uint32_t
darwin_servreg_questions(void)
{
	return servreg_asked;
}

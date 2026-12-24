/*
 * The modem's data session: an address on the mobile network, and packets to and from it by way of the IPA.
 *
 * Before the session the modem is told where its data goes and how it is framed, in the order ModemManager follows for a modem behind the
 * IPA (its port for the "ipa" network driver):
 *
 *   1. DPM (Data Port Mapper, service 0x2f), Open Port 0x20: the hardware data port -- the embedded endpoint, interface 1, and the IPA
 *      endpoints it runs on. The modem's receiving end is our transmit endpoint and its transmitting end our receive endpoint, which is how
 *      Linux exports them (ipa_sysfs.c: modem/tx_endpoint_id, rx_endpoint_id) and ModemManager hands them over. Without this the modem
 *      knows no embedded port: WDA answers InvalidOperation, the mux bind Internal, the session InvalidOperation.
 *   2. WDA (0x1a), Set Data Format 0x20 on that port: raw IP in QMAP (v1: no checksum headers, as bsd/dev/board/modem/ipa.c programs the
 *   endpoints), at
 *      most 16 packets or 14 KB in what comes at once.
 *   3. WDS (1), Bind Mux Data Port 0xa2 and Set IP Family 0x4d.
 *   4. WDS, Start Network Interface 0x20, once NAS says that the network has the phone: IPv4, the SIM's default profile, which is what
 *      Android does for the default APN. Refused right after registration (error 70: the packet domain is not attached yet), it is asked for
 *      again every few seconds.
 *   5. WDS, Get Current Settings 0x2d: the address, the gateway, the netmask, DNS and MTU, which go to en1 (bsd/dev/board/modem/cell.c), the
 *   log and
 *      sysctl kern.darwin.cellular_ip, _gateway, _dns, _mtu, _data.
 *
 * Each step goes on when the one before has been answered; the first two are given up after 20 s. When the network ends the session
 * (Packet Service Status 0x22), or the modem's service goes, en1 is taken down and the session asked for anew.
 *
 *   modem_data_off=1           no data session
 *   modem_data_nobind=1        the session not tied to the IPA's endpoint
 *   modem_dpm_off=1            the data port not opened (1 above)
 *   modem_wda_off=1            its format not set (2 above)
 *   modem_apn=NAME             a session to that APN instead of the default profile
 */
#include <sys/param.h>
#include <sys/sysctl.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/board/ipa.h>
#include "kernel.h"
#include "mpss.h"
#include "option.h"
#include "qmi_client.h"
#include "time.h"

#define WDS_SERVICE             0x01
#define WDS_START_NETWORK       0x0020
#define WDS_PACKET_STATUS       0x0022
#define WDS_GET_SETTINGS        0x002d
#define WDS_SET_IP_FAMILY       0x004d
#define WDS_BIND_MUX_DATA_PORT  0x00a2
#define WDA_SERVICE             0x1a
#define WDA_SET_DATA_FORMAT     0x0020
#define DPM_SERVICE             0x2f
#define DPM_OPEN_PORT           0x0020

#define DATA_ENDPOINT_EMBEDDED  4               /* the IPA, "interface" 1: where the packets go (as ModemManager binds it) */
#define DATA_ENDPOINT_INTERFACE 1
#define DATA_MUX                1               /* the QMAP mux id (bsd/dev/board/modem/cell.c carries mux 1) */
#define DATA_RAW_IP             2
#define DATA_QMAP               5
#define DATA_IPV4               4
#define DATA_SETTINGS           0xa310          /* DNS, the address, the gateway, the MTU, the IP family */
#define DATA_NOT_ATTACHED       70
#define WDS_DISCONNECTED        1

#define DATA_SETUP_US           20000000ull     /* for the port and its format */
#define DATA_RETRY_US           6000000ull
#define DATA_START_US           120000000ull    /* for the answer to a session's start: a network takes its time, but not this much */

static void dpm_arrived(struct darwin_qmi_client *client);
static void dpm_answered(struct darwin_qmi_client *client, const struct qmi_message *m);
static void wda_answered(struct darwin_qmi_client *client, const struct qmi_message *m);
static void wds_answered(struct darwin_qmi_client *client, const struct qmi_message *m);
static void wds_left(struct darwin_qmi_client *client);
static void data_next(struct darwin_qmi_client *client);
static struct darwin_qmi_client
    dpm = { .name = "dpm", .service = DPM_SERVICE, .answered = dpm_answered, .arrived = dpm_arrived },
    wda = { .name = "wda", .service = WDA_SERVICE, .answered = wda_answered, .arrived = data_next },
    wds = { .name = "wds", .service = WDS_SERVICE, .answered = wds_answered, .arrived = data_next, .left = wds_left };

/*
 * Where the session has got to. Both the link's thread and the modem's take it further: what comes next is decided under the lock, and
 * sent without it, for the link's thread to go on while the other waits for room in the queue.
 */
static LCK_GRP_DECLARE(data_lock_group, "darwin-wds");
static LCK_MTX_DECLARE(data_lock, &data_lock_group);
static struct {
	bool registered;                        /* the network has the phone */
	bool mapped, format_sent, formatted;    /* answered, whatever the answer was; asked; answered */
	bool bound;                             /* asked for */
	bool starting;                          /* a session asked for, and not refused yet */
	bool started;                           /* ... and there: its settings have been asked for */
	bool up;                                /* ... and they are here */
	uint64_t began;                         /* now_us() when WDS was first seen; 0: not yet */
	uint64_t tried;                         /* ... when the last step was taken */
} data;

static int cellular_data, cellular_mtu;
static char cellular_ip[20], cellular_gateway[20], cellular_dns[44];
SYSCTL_DECL(_kern_darwin);
SYSCTL_INT(_kern_darwin, OID_AUTO, cellular_data, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_data, 0, "1: the data session is up");
SYSCTL_INT(_kern_darwin, OID_AUTO, cellular_mtu, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_mtu, 0, "the data session's MTU");
SYSCTL_STRING(_kern_darwin, OID_AUTO, cellular_ip, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_ip, 0, "the data session's IPv4 address");
SYSCTL_STRING(_kern_darwin, OID_AUTO, cellular_gateway, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_gateway, 0, "its gateway");
SYSCTL_STRING(_kern_darwin, OID_AUTO, cellular_dns, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_dns, 0, "its DNS servers, space-separated");

/* ---- the requests ------------------------------------------------------------------------------------------------------------ */

static void
data_write_endpoint(struct qmi_writer *w)
{
	qmi_write_number(w, DATA_ENDPOINT_EMBEDDED, 4);
	qmi_write_number(w, DATA_ENDPOINT_INTERFACE, 4);
}

/* (the numbers of the IPA's endpoints are bsd/dev/board/modem/ipa.c's; from the link's thread, when DPM is there) */
static void
dpm_arrived(__unused struct darwin_qmi_client *client)
{
	uint32_t to_modem = 2, from_modem = 16;
	uint8_t packet[48];
	struct qmi_writer w;

	darwin_ipa_modem_endpoints(&to_modem, &from_modem);
	(void)darwin_qmi_request(&dpm, &w, packet, sizeof(packet), DPM_OPEN_PORT);
	qmi_write_open(&w, 0x11);               /* the hardware data ports: how many, then each */
	qmi_write_number(&w, 1, 1);
	data_write_endpoint(&w);
	qmi_write_number(&w, to_modem, 4);
	qmi_write_number(&w, from_modem, 4);
	qmi_write_close(&w);
	darwin_mpss_tell("mpss: dpm: about to open the embedded data port (interface %u, the modem receives on IPA endpoint %u and sends on "
	    "%u)\n", DATA_ENDPOINT_INTERFACE, to_modem, from_modem);
	(void)darwin_qmi_send(&dpm, &w);
}

static void
wda_send_format(void)
{
	uint8_t packet[64];
	struct qmi_writer w;

	(void)darwin_qmi_request(&wda, &w, packet, sizeof(packet), WDA_SET_DATA_FORMAT);
	qmi_write_tlv(&w, 0x11, DATA_RAW_IP, 4);        /* the link layer */
	qmi_write_tlv(&w, 0x12, DATA_QMAP, 4);          /* packets joined on the way up */
	qmi_write_tlv(&w, 0x13, DATA_QMAP, 4);          /* ... and down: */
	qmi_write_tlv(&w, 0x15, 16, 4);                 /*     so many at most, */
	qmi_write_tlv(&w, 0x16, 0x3800, 4);             /*     and so many bytes */
	qmi_write_open(&w, 0x17);
	data_write_endpoint(&w);
	qmi_write_close(&w);
	darwin_mpss_tell("mpss: wda: about to set the data format of the embedded port: raw IP in QMAP, no checksum offload\n");
	(void)darwin_qmi_send(&wda, &w);
}

static void
wds_send_bind(void)
{
	uint8_t packet[32];
	struct qmi_writer w;

	(void)darwin_qmi_request(&wds, &w, packet, sizeof(packet), WDS_BIND_MUX_DATA_PORT);
	qmi_write_open(&w, 0x10);
	data_write_endpoint(&w);
	qmi_write_close(&w);
	qmi_write_tlv(&w, 0x11, DATA_MUX, 1);
	darwin_mpss_tell("mpss: wds: about to bind the client to mux %u of the embedded port (the IPA)\n", DATA_MUX);
	(void)darwin_qmi_send(&wds, &w);
}

static void
wds_send_start(void)
{
	char apn[64] = "";
	uint8_t packet[96];
	struct qmi_writer w;

	(void)darwin_qmi_request(&wds, &w, packet, sizeof(packet), WDS_START_NETWORK);
	qmi_write_tlv(&w, 0x19, DATA_IPV4, 1);
	if (PE_parse_boot_argn("modem_apn", apn, sizeof(apn)) && apn[0] != 0) {
		qmi_write_open(&w, 0x14);
		qmi_write_bytes(&w, apn, strnlen(apn, sizeof(apn)));
		qmi_write_close(&w);
	}
	darwin_mpss_tell("mpss: wds: about to start the data session (IPv4, %s%s)\n", apn[0] != 0 ? "APN " : "the default profile", apn);
	(void)darwin_qmi_send(&wds, &w);
}

static void
wds_ask_settings(void)
{
	uint8_t packet[16];
	struct qmi_writer w;

	(void)darwin_qmi_request(&wds, &w, packet, sizeof(packet), WDS_GET_SETTINGS);
	qmi_write_tlv(&w, 0x10, DATA_SETTINGS, 4);
	(void)darwin_qmi_send(&wds, &w);
}

/* ---- what comes next ------------------------------------------------------------------------------------------------------------ */

typedef void (*data_step_t)(void);

/* The next step, if it is time for one, and marked as taken. NULL: nothing to do now. Under the lock. */
static data_step_t
data_step(uint64_t now)
{
	if (wda.there && !data.format_sent && (data.mapped || darwin_boot_option("modem_dpm_off"))) {
		data.format_sent = true;
		return wda_send_format;
	}
	if (!wds.there || data.up) {
		return NULL;
	}
	if (data.began == 0) {
		data.began = now;
	}
	if (!data.bound) {
		/* (the port and its format first; a service that never comes is not waited for longer than they are) */
		const bool port = data.mapped || darwin_boot_option("modem_dpm_off");
		const bool format = data.formatted || !wda.there || darwin_boot_option("modem_wda_off");

		if (!(port && format) && now - data.began < DATA_SETUP_US) {
			return NULL;
		}
		data.bound = true;
		if (!darwin_boot_option("modem_data_nobind")) {
			data.tried = now;
			return wds_send_bind;
		}
	}
	if (now - data.tried < DATA_RETRY_US || (data.starting && !data.started && now - data.tried < DATA_START_US)) {
		return NULL;
	}
	if (data.started) {
		data.tried = now;
		return wds_ask_settings;        /* (they were asked for, and gave no address, or no answer) */
	}
	if (data.registered) {
		data.tried = now;
		data.starting = true;
		return wds_send_start;
	}
	return NULL;
}

void
darwin_wds_advance(void)
{
	data_step_t step;

	lck_mtx_lock(&data_lock);
	step = data_step(now_us());
	lck_mtx_unlock(&data_lock);
	if (step != NULL) {
		step();
	}
}

static void
data_next(__unused struct darwin_qmi_client *client)
{
	darwin_wds_advance();
}

void
darwin_wds_registered(bool registered)
{
	lck_mtx_lock(&data_lock);
	data.registered = registered;
	lck_mtx_unlock(&data_lock);
	darwin_wds_advance();
}

/* ---- the session up and down -------------------------------------------------------------------------------------------------------- */

static void
data_address(char *to, size_t size, uint32_t address)
{
	snprintf(to, size, "%u.%u.%u.%u", address >> 24, (address >> 16) & 0xff, (address >> 8) & 0xff, address & 0xff);
}

static void
data_up(const struct qmi_message *m)
{
	uint32_t ip = 0, gateway = 0, mask = 0, dns1 = 0, dns2 = 0, mtu = 0;
	char netmask[20], second[20];

	(void)qmi_message_u32(m, 0x1e, &ip);
	(void)qmi_message_u32(m, 0x20, &gateway);
	(void)qmi_message_u32(m, 0x21, &mask);
	(void)qmi_message_u32(m, 0x15, &dns1);
	(void)qmi_message_u32(m, 0x16, &dns2);
	(void)qmi_message_u32(m, 0x29, &mtu);
	if (ip == 0) {
		darwin_mpss_tell("mpss: wds: the data session has NO ADDRESS yet: asked again\n");
		return;
	}
	data_address(cellular_ip, sizeof(cellular_ip), ip);
	data_address(cellular_gateway, sizeof(cellular_gateway), gateway);
	data_address(netmask, sizeof(netmask), mask);
	cellular_dns[0] = 0;
	if (dns1 != 0) {
		data_address(cellular_dns, sizeof(cellular_dns), dns1);
	}
	if (dns2 != 0) {
		data_address(second, sizeof(second), dns2);
		strlcat(cellular_dns, dns1 != 0 ? " " : "", sizeof(cellular_dns));
		strlcat(cellular_dns, second, sizeof(cellular_dns));
	}
	cellular_mtu = (int)mtu;
	lck_mtx_lock(&data_lock);
	data.up = true;
	lck_mtx_unlock(&data_lock);
	darwin_mpss_tell("mpss: wds: THE DATA SESSION'S SETTINGS: address %s, gateway %s, netmask %s, DNS %s, MTU %u\n", cellular_ip,
	    cellular_gateway, netmask, cellular_dns, mtu);
	darwin_cell_session(true, ip, mask, gateway, dns1, dns2, mtu);          /* en1 (bsd/dev/board/modem/cell.c) */
	cellular_data = 1;
}

/* No session any more: en1 down, and another begun from its start, or, with `all' (the service itself is gone), from the binding. */
static void
data_down(bool all)
{
	bool was_up;

	lck_mtx_lock(&data_lock);
	was_up = data.up;
	data.starting = data.started = data.up = false;
	data.tried = now_us();
	if (all) {
		data.bound = false;
		data.began = 0;
	}
	lck_mtx_unlock(&data_lock);
	if (was_up) {
		darwin_cell_session(false, 0, 0, 0, 0, 0, 0);
	}
	cellular_data = cellular_mtu = 0;
	cellular_ip[0] = cellular_gateway[0] = cellular_dns[0] = 0;
}

static void
wds_left(__unused struct darwin_qmi_client *client)
{
	darwin_mpss_tell("mpss: wds: the data service is gone%s\n", data.up ? ", and the session with it" : "");
	data_down(true);
}

/* ---- the answers, from the link's thread ------------------------------------------------------------------------------------------------ */

static void
dpm_answered(__unused struct darwin_qmi_client *client, const struct qmi_message *m)
{
	uint32_t result, error;
	const bool open = darwin_qmi_succeeded(m, &result, &error);

	if (m->kind != QMI_RESPONSE || m->id != DPM_OPEN_PORT) {
		return;
	}
	darwin_mpss_tell("mpss: dpm: THE EMBEDDED DATA PORT %s: result %u error %u\n", open ? "IS OPEN" : "IS NOT OPENED", result, error);
	lck_mtx_lock(&data_lock);
	data.mapped = true;
	lck_mtx_unlock(&data_lock);
	darwin_wds_advance();
}

static void
wda_answered(__unused struct darwin_qmi_client *client, const struct qmi_message *m)
{
	uint32_t result, error, layer = 0, up = 0, down = 0;
	const bool set = darwin_qmi_succeeded(m, &result, &error);

	if (m->kind != QMI_RESPONSE || m->id != WDA_SET_DATA_FORMAT) {
		return;
	}
	(void)qmi_message_u32(m, 0x11, &layer);
	(void)qmi_message_u32(m, 0x12, &up);
	(void)qmi_message_u32(m, 0x13, &down);
	darwin_mpss_tell("mpss: wda: THE DATA FORMAT %s: result %u error %u; link layer %u (2: raw IP), aggregation up %u down %u (5: QMAP)\n",
	    set ? "IS SET" : "IS REFUSED", result, error, layer, up, down);
	lck_mtx_lock(&data_lock);
	data.formatted = true;
	lck_mtx_unlock(&data_lock);
	darwin_wds_advance();
}

static void
wds_started(const struct qmi_message *m, bool good, uint32_t result, uint32_t error)
{
	uint32_t handle = 0;
	uint64_t reason = ~0ull;

	lck_mtx_lock(&data_lock);
	data.started = good;
	data.starting = good;
	data.tried = now_us();
	lck_mtx_unlock(&data_lock);
	if (good) {
		(void)qmi_message_u32(m, 0x01, &handle);
		darwin_mpss_tell("mpss: wds: THE DATA SESSION IS STARTED (handle %#x); its settings asked for\n", handle);
		wds_ask_settings();
		return;
	}
	(void)qmi_message_number(m, 0x10, 2, &reason);
	darwin_mpss_tell("mpss: wds: the data session is refused for now: result %u, error %u%s, call end reason %u (will retry)\n", result,
	    error, error == DATA_NOT_ATTACHED ? " (invalid operation: the packet domain is not attached yet)" : "", (uint32_t)reason);
}

static void
wds_answered(__unused struct darwin_qmi_client *client, const struct qmi_message *m)
{
	uint32_t result, error;
	const bool good = darwin_qmi_succeeded(m, &result, &error);
	uint8_t packet[16];
	struct qmi_writer w;
	uint64_t status;

	if (m->kind == QMI_INDICATION) {
		/* (a session of ours that the network has ended; "disconnected" before there is one says nothing new) */
		if (m->id == WDS_PACKET_STATUS && data.started && qmi_message_number(m, 0x01, 1, &status) && status == WDS_DISCONNECTED) {
			darwin_mpss_tell("mpss: wds: THE NETWORK HAS ENDED THE DATA SESSION: another is asked for\n");
			data_down(false);
		}
		return;
	}
	switch (m->id) {
	case WDS_BIND_MUX_DATA_PORT:
		darwin_mpss_tell("mpss: wds: the client %s to mux %u of the embedded port (result %u, error %u); the session waits for "
		    "registration%s\n", good ? "is bound" : "IS NOT BOUND", DATA_MUX, result, error, good ? "" : " (started all the same)");
		(void)darwin_qmi_request(&wds, &w, packet, sizeof(packet), WDS_SET_IP_FAMILY);
		qmi_write_tlv(&w, 0x01, DATA_IPV4, 1);
		(void)darwin_qmi_send(&wds, &w);
		break;
	case WDS_SET_IP_FAMILY:
		darwin_mpss_tell("mpss: wds: the IP family (IPv4) %s (result %u, error %u)\n", good ? "is set" : "is not set", result, error);
		break;
	case WDS_START_NETWORK:
		wds_started(m, good, result, error);
		break;
	case WDS_GET_SETTINGS:
		if (data.started && !data.up) {
			data_up(m);
		}
		break;
	default:
		break;
	}
}

/* ---- begun and over ------------------------------------------------------------------------------------------------------------------------ */

bool
darwin_wds_start(struct darwin_qrtr_router *router)
{
	bool open;

	if (darwin_boot_option("modem_data_off")) {
		return true;
	}
	open = darwin_qmi_open(&wds, &router->ops) == 0;
	if (!darwin_boot_option("modem_dpm_off")) {
		open &= darwin_qmi_open(&dpm, &router->ops) == 0;
	}
	if (!darwin_boot_option("modem_wda_off")) {
		open &= darwin_qmi_open(&wda, &router->ops) == 0;
	}
	return open;
}

bool
darwin_wds_up(void)
{
	return data.up;
}

void
darwin_wds_stop(void)
{
	darwin_qmi_close(&wds);
	darwin_qmi_close(&wda);
	darwin_qmi_close(&dpm);
	data_down(true);
	lck_mtx_lock(&data_lock);
	data.registered = data.mapped = data.format_sent = data.formatted = false;
	lck_mtx_unlock(&data_lock);
}

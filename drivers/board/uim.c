/*
 * The SIM, and the network chosen for it, seen to once the modem is online: its user identity service (QMI UIM, 11) and its network
 * access service (QMI NAS, 3).
 *
 * Online, the modem reported no registration and no search until somebody had done what Android's telephony does (October 2024, this
 * phone, SIM in the second slot): the card's status asked for; the first logical slot, which is the primary subscription's, pointed at
 * the physical slot that has a card; the card's application made the one that subscription uses (its "provisioning session"); and
 * automatic registration asked for. Here that is done in this order as the answers come, and every one of them is in the log.
 *
 *   modem_sim_probe_off=1      none of it
 *   modem_sim_switch_off=1     the slots left as the modem has them
 *
 * What is asked goes from darwin_uim_advance(), which the modem's thread calls about every second; the answers come on the link's.
 */
#include <sys/param.h>
#include <sys/types.h>
#include <libkern/libkern.h>
#include "kernel.h"
#include "mpss.h"
#include "option.h"
#include "qmi_client.h"
#include "time.h"

#define UIM_SERVICE                     0x0b
#define UIM_GET_CARD_STATUS             0x002f
#define UIM_CHANGE_PROVISIONING_SESSION 0x0038
#define UIM_SWITCH_SLOT                 0x0046

#define NAS_SERVICE                     0x03
#define NAS_INITIATE_NETWORK_REGISTER   0x0022
#define NAS_GET_SYSTEM_SELECTION        0x0034
#define NAS_GET_SYSTEM_INFO             0x004d

#define UIM_CARD_PRESENT        1               /* a card's state */
#define UIM_APP_SIM             1               /* an application's type: 1 SIM, 2 USIM, 3 RUIM, 4 CSIM, 5 ISIM */
#define UIM_APP_USIM            2
#define UIM_APP_DETECTED        1               /* ... and its state */
#define UIM_APP_READY           7
#define UIM_NO_APPLICATION      0xffff          /* no application is the primary subscription's */
#define UIM_AID_MAX             32              /* an application's identifier on the card, bytes */

#define UIM_WITHOUT_ONLINE_US   40000000ull     /* asked after so long even if the modem is not online */
#define UIM_SETTLE_US           2000000ull      /* a modem just online is given a moment */
#define UIM_AFTER_SWITCH_US     6000000ull      /* ... and one whose slots have been switched */
#define UIM_AFTER_PROVISION_US  3000000ull      /* ... and one whose application has been named */
#define UIM_WATCH_US            10000000ull     /* how often the card and the service are looked at */

static void uim_answered(struct darwin_qmi_client *client, const struct qmi_message *m);
static void selection_answered(struct darwin_qmi_client *client, const struct qmi_message *m);
static struct darwin_qmi_client uim = { .name = "uim", .service = UIM_SERVICE, .answered = uim_answered };
static struct darwin_qmi_client selection = { .name = "nas", .service = NAS_SERVICE, .answered = selection_answered };

/* where this has got to; the first two are the link's thread's, the rest the modem's, which reads those */
static struct {
	volatile bool switched, provisioned;
	volatile bool register_again;                   /* the application has been named: the network is asked for anew */
	uint64_t began, probe_at, watch_at, register_at;        /* now_us(); 0: not due */
	bool probed, probed_again;
} sim;

/* ---- the card ------------------------------------------------------------------------------------------------------------- */

/* A message's value read from its first byte on: what is past its end is 0, and `short_of' says that it was asked for. */
struct uim_reader {
	const uint8_t *from;
	size_t at, size;
	bool short_of;
};

static uint8_t
uim_next(struct uim_reader *r)
{
	if (r->at >= r->size) {
		r->short_of = true;
		return 0;
	}
	return r->from[r->at++];
}

static const uint8_t *
uim_skip(struct uim_reader *r, size_t n)
{
	const uint8_t *const at = r->from + r->at;

	if (n > r->size - r->at) {
		r->short_of = true;
		r->at = r->size;
		return NULL;
	}
	r->at += n;
	return at;
}

/* What the status of the cards comes to. */
struct uim_cards {
	uint16_t primary;                               /* the primary subscription's application: its number, and its slot << 8 */
	bool first_present;                             /* there is a card in logical slot 1 */
	unsigned ready_slot;                            /* the first slot with a card that is ready, from 1; 0: none */
	const uint8_t *aid;                             /* a SIM's or USIM's in logical slot 1, which may be provisioned; NULL: none */
	uint8_t aid_size;
};

/* One application (libqmi: "UIM Card Status"): what it is, how far it is, and its PIN. */
static void
uim_application(struct uim_reader *r, unsigned slot, unsigned number, bool present, struct uim_cards *cards)
{
	static const char *const states[] = { "unknown", "detected", "PIN1 WANTED", "PUK1 wanted", "personalization", "PIN1 blocked",
		"illegal", "READY" };
	const uint8_t type = uim_next(r), state = uim_next(r);
	uint8_t aid_size, pin, retries;
	const uint8_t *aid;

	(void)uim_skip(r, 4);                           /* the personalization: its state, its feature, two counts of retries */
	aid_size = uim_next(r);
	aid = uim_skip(r, aid_size);
	(void)uim_next(r);                              /* whether the card's own PIN is used for PIN1 */
	pin = uim_next(r);
	retries = uim_next(r);
	(void)uim_skip(r, 4);                           /* PUK1's retries; PIN2: its state, its retries, PUK2's */
	if (r->short_of) {
		return;
	}
	darwin_mpss_tell("mpss: uim:   application %u: type %u, state %u (%s), PIN1 state %u (0 unknown, 1 enabled not verified, 2 enabled "
	    "verified, 3 disabled, 4 blocked, 5 permanently blocked), retries %u\n", number, type, state, state < countof(states) ?
	    states[state] : "?", pin, retries);
	if (present && state == UIM_APP_READY && cards->ready_slot == 0) {
		cards->ready_slot = slot + 1;
	}
	/* (one that is only "detected" as well: without a provisioning session it is never initialized, and stays so) */
	if (slot == 0 && present && (state == UIM_APP_READY || state == UIM_APP_DETECTED) && (type == UIM_APP_USIM || type == UIM_APP_SIM) &&
	    aid_size != 0 && aid_size <= UIM_AID_MAX) {
		cards->aid = aid;
		cards->aid_size = aid_size;
	}
}

/* The status: four numbers of 16 bits that name applications, then the slots, each with its applications. */
static struct uim_cards
uim_cards_read(const uint8_t *value, uint16_t size)
{
	static const char *const states[] = { "ABSENT", "PRESENT", "ERROR" };
	struct uim_reader r = { .from = value, .size = size };
	struct uim_cards cards = { .primary = (uint16_t)qmi_number(value, 2) };
	unsigned slots;

	darwin_mpss_tell("mpss: uim: the primary GW application is slot %u application %u (0xff: none)\n", cards.primary >> 8,
	    cards.primary & 0xff);
	(void)uim_skip(&r, 8);
	slots = uim_next(&r);
	for (unsigned slot = 0; slot < slots; slot++) {
		const uint8_t card = uim_next(&r), upin = uim_next(&r);
		uint8_t error, applications;

		(void)uim_skip(&r, 2);                  /* UPIN's retries, and its PUK's */
		error = uim_next(&r);
		applications = uim_next(&r);
		if (r.short_of) {
			break;
		}
		darwin_mpss_tell("mpss: uim: SLOT %u: THE CARD IS %s (%u), UPIN state %u, error %u, %u applications\n", slot + 1,
		    card < countof(states) ? states[card] : "?", card, upin, error, applications);
		if (slot == 0) {
			cards.first_present = card == UIM_CARD_PRESENT;
		}
		for (unsigned a = 0; a < applications && !r.short_of; a++) {
			uim_application(&r, slot, a, card == UIM_CARD_PRESENT, &cards);
		}
	}
	return cards;
}

/* The application of logical slot 1 made the primary subscription's: session type 0 (primary GW), activated. */
static void
uim_provision(const struct uim_cards *cards)
{
	uint8_t packet[64];
	struct qmi_writer w;

	(void)darwin_qmi_request(&uim, &w, packet, sizeof(packet), UIM_CHANGE_PROVISIONING_SESSION);
	qmi_write_tlv(&w, 0x01, 1 << 8 | 0, 2);
	qmi_write_open(&w, 0x10);
	qmi_write_number(&w, 1, 1);                     /* the slot */
	qmi_write_number(&w, cards->aid_size, 1);
	qmi_write_bytes(&w, cards->aid, cards->aid_size);
	qmi_write_close(&w);
	darwin_mpss_tell("mpss: uim: THE SIM'S APPLICATION IN SLOT 1 IS MADE THE PRIMARY ONE (its name on the card has %u bytes)\n",
	    cards->aid_size);
	sim.provisioned = true;                         /* (before it is sent: the answer may be here before the call is back) */
	if (darwin_qmi_send(&uim, &w) != 0) {
		sim.provisioned = false;
	}
}

/* Logical slot 1 pointed at a physical one, as Android does for its two slots. */
static void
uim_switch(unsigned physical)
{
	uint8_t packet[32];
	struct qmi_writer w;

	(void)darwin_qmi_request(&uim, &w, packet, sizeof(packet), UIM_SWITCH_SLOT);
	qmi_write_tlv(&w, 0x01, 1, 1);
	qmi_write_tlv(&w, 0x02, physical, 4);
	darwin_mpss_tell("mpss: uim: LOGICAL SLOT 1 IS POINTED AT PHYSICAL SLOT %u, where the card is ready\n", physical);
	sim.switched = true;
	if (darwin_qmi_send(&uim, &w) != 0) {
		sim.switched = false;
	}
}

/* From the link's thread. */
static void
uim_answered(__unused struct darwin_qmi_client *client, const struct qmi_message *m)
{
	uint32_t result, error;
	const bool good = darwin_qmi_succeeded(m, &result, &error);
	struct uim_cards cards;
	const uint8_t *value;
	uint16_t size;

	if (m->kind == QMI_RESPONSE && m->id == UIM_SWITCH_SLOT) {
		darwin_mpss_tell("mpss: uim: the slot's switch: result %u, error %u\n", result, error);
	} else if (m->kind == QMI_RESPONSE && m->id == UIM_CHANGE_PROVISIONING_SESSION) {
		darwin_mpss_tell("mpss: uim: the application's change: result %u, error %u%s\n", result, error, good ? "" :
		    " (asked again when the card is looked at next)");
		if (good) {
			sim.register_again = true;
		} else {
			sim.provisioned = false;
		}
	} else if (m->kind == QMI_RESPONSE && m->id == UIM_GET_CARD_STATUS) {
		value = qmi_message_tlv(m, 0x10, &size);
		if (value == NULL || size < 9) {
			darwin_mpss_say("mpss: uim: no card's status: result %u, error %u\n", result, error);
			return;
		}
		cards = uim_cards_read(value, size);
		if (cards.primary == UIM_NO_APPLICATION && cards.aid != NULL && !sim.provisioned) {
			uim_provision(&cards);
		}
		if (!cards.first_present && cards.ready_slot > 1 && !sim.switched && !darwin_boot_option("modem_sim_switch_off")) {
			uim_switch(cards.ready_slot);
		}
	}
}

/* ---- the network -------------------------------------------------------------------------------------------------------------- */

/* What the modem may choose from. */
static void
selection_tell(const struct qmi_message *m)
{
	uint64_t mode = ~0ull, choice = ~0ull, emergency = ~0ull, roaming = ~0ull, domain = ~0ull;

	(void)qmi_message_number(m, 0x11, 2, &mode);
	(void)qmi_message_number(m, 0x16, 1, &choice);
	(void)qmi_message_number(m, 0x10, 1, &emergency);
	(void)qmi_message_number(m, 0x14, 1, &roaming);
	(void)qmi_message_number(m, 0x1c, 4, &domain);
	darwin_mpss_tell("mpss: nas: SYSTEM SELECTION: mode preference %#x (bits: 1 CDMA, 2 EVDO, 4 GSM, 8 UMTS, 0x10 LTE, 0x40 TD-SCDMA), "
	    "network selection %u (0 automatic, 1 manual), emergency mode %u, roaming %u, service domain %#x (0 CS, 1 PS, 2 both)\n",
	    (uint32_t)mode, (uint32_t)choice, (uint32_t)emergency, (uint32_t)roaming, (uint32_t)domain);
}

/* Each radio's service (0 none, 1 limited, 2 available, 3 limited regional, 4 power save), and why a SIM is refused. */
static void
selection_tell_system(const struct qmi_message *m)
{
	static const struct { uint8_t type; const char *name; } radios[] = { { 0x12, "GSM" }, { 0x13, "WCDMA" }, { 0x14, "LTE" } };
	uint32_t refused = ~0u;
	char line[160] = "";
	size_t at = 0;

	for (unsigned i = 0; i < countof(radios); i++) {
		uint16_t size;
		const uint8_t *const v = qmi_message_tlv(m, radios[i].type, &size);

		if (v != NULL && size >= 3) {
			at += (size_t)scnprintf(line + at, sizeof(line) - at, "%s service %u (true %u, data path %u); ", radios[i].name, v[0],
			    v[1], v[2]);
		}
	}
	(void)qmi_message_u32(m, 0x27, &refused);
	darwin_mpss_tell("mpss: nas: SYSTEM INFO: %sSIM reject %u (0 available, 1 not available, 2 CS invalid, 3 CS and PS invalid, "
	    "4 PS invalid)\n", line, refused);
}

static void
selection_answered(__unused struct darwin_qmi_client *client, const struct qmi_message *m)
{
	uint32_t result, error;

	if (m->kind != QMI_RESPONSE) {
		return;
	}
	if (!darwin_qmi_succeeded(m, &result, &error)) {
		darwin_mpss_say("mpss: nas: message %#x is refused: result %u, error %u\n", m->id, result, error);
	} else if (m->id == NAS_GET_SYSTEM_SELECTION) {
		selection_tell(m);
	} else if (m->id == NAS_INITIATE_NETWORK_REGISTER) {
		darwin_mpss_tell("mpss: nas: the modem registers by itself from here on\n");
	} else if (m->id == NAS_GET_SYSTEM_INFO) {
		selection_tell_system(m);
	}
}

static void
selection_register(void)
{
	uint8_t packet[16];
	struct qmi_writer w;

	(void)darwin_qmi_request(&selection, &w, packet, sizeof(packet), NAS_INITIATE_NETWORK_REGISTER);
	qmi_write_tlv(&w, 0x01, 1, 1);                  /* automatically */
	(void)darwin_qmi_send(&selection, &w);
}

/* ---- the modem's thread ---------------------------------------------------------------------------------------------------------- */

static void
uim_probe(uint64_t now)
{
	darwin_mpss_say("mpss: uim: the card's status, the network's selection and automatic registration asked for\n");
	(void)darwin_qmi_ask(&uim, UIM_GET_CARD_STATUS);
	(void)darwin_qmi_ask(&selection, NAS_GET_SYSTEM_SELECTION);
	selection_register();
	sim.watch_at = now + UIM_WATCH_US;
}

/* Whether a time has come; once it has, it is no more. */
static bool
uim_due(uint64_t *at, uint64_t now)
{
	if (*at == 0 || now < *at) {
		return false;
	}
	*at = 0;
	return true;
}

void
darwin_uim_advance(bool online)
{
	const uint64_t now = now_us();

	if (!uim.there || !selection.there) {
		return;
	}
	if (!sim.probed && (online || now - sim.began > UIM_WITHOUT_ONLINE_US)) {
		sim.probed = true;
		sim.probe_at = now + UIM_SETTLE_US;
	}
	if (sim.switched && !sim.probed_again && sim.probe_at == 0) {
		sim.probed_again = true;
		sim.probe_at = now + UIM_AFTER_SWITCH_US;
	}
	if (uim_due(&sim.probe_at, now)) {
		uim_probe(now);
	}
	if (sim.register_again) {
		sim.register_again = false;
		sim.register_at = now + UIM_AFTER_PROVISION_US;
	}
	if (uim_due(&sim.register_at, now)) {
		selection_register();
		darwin_mpss_say("mpss: nas: automatic registration asked for again, for the application just named\n");
	}
	if (uim_due(&sim.watch_at, now)) {
		sim.watch_at = now + UIM_WATCH_US;
		(void)darwin_qmi_ask(&uim, UIM_GET_CARD_STATUS);
		(void)darwin_qmi_ask(&selection, NAS_GET_SYSTEM_INFO);
	}
}

bool
darwin_uim_start(struct darwin_qrtr_router *router)
{
	if (darwin_boot_option("modem_sim_probe_off")) {
		return true;
	}
	__builtin_memset(&sim, 0, sizeof(sim));
	sim.began = now_us();
	return darwin_qmi_open(&uim, &router->ops) == 0 && darwin_qmi_open(&selection, &router->ops) == 0;
}

void
darwin_uim_stop(void)
{
	darwin_qmi_close(&uim);
	darwin_qmi_close(&selection);
}

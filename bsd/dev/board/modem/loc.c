/*
 * QMI LOC client: the modem's GNSS receiver (sys/board/loc.h). Wire IDs and TLVs follow Qualcomm's
 * location_service_v02.h. Requests get a response with only a result TLV; what was asked for comes as
 * indications (a position report and the satellites about once a second while a session runs).
 *
 * Before a session it does what Android's location HAL on this phone does (seen with strace on its QRTR
 * socket): the receiver is given a rough position from Wi-Fi (Inject Position, source Wi-Fi), told how
 * to work (Set Operation Mode) and asked for the satellites as well (GNSS SV Info). With nothing of that,
 * a session here had the modem report cell-based guesses and no satellite, where Android on the same spot
 * had thirteen satellites tracked within ten seconds. The engine lock and the modem's other settings are
 * left as they are.
 */
#include <sys/board/loc.h>
#include <sys/systm.h>
#include <sys/board/qrtr.h>

#define QMI_LOC                 16
#define LOC_REGISTER_EVENTS     0x0021
#define LOC_START               0x0022
#define LOC_STOP                0x0023
#define LOC_POSITION_REPORT     0x0024
#define LOC_SV_INFO             0x0025
#define LOC_EVENT_XTRA_WANTED   0x0029
#define LOC_ENGINE_STATE        0x002b
#define LOC_INJECT_ORBITS       0x0035          /* the older form, refused here (not supported) */
#define LOC_INJECT_XTRA         0x00a7
#define LOC_GET_XTRA_SOURCE     0x0036
#define LOC_GET_XTRA_VALIDITY   0x0037
#define LOC_INJECT_UTC_TIME     0x0038
#define LOC_INJECT_POSITION     0x0039
#define LOC_SET_OPERATION_MODE  0x004a

#define LOC_EVENT_POSITION_REPORT       (1ull << 0)
#define LOC_EVENT_GNSS_SV_INFO          (1ull << 1)
#define LOC_EVENT_XTRA_REQUEST          (1ull << 5)
#define LOC_EVENT_ENGINE_STATE          (1ull << 7)
#define LOC_EVENT_FIX_SESSION_STATE     (1ull << 8)

/* Android uses MS-based (2) and falls back by itself; this port has no assistance server to offer */
#define LOC_OPER_MODE_STANDALONE        4

/* qmiLocSvInfoStructT_v02 on the wire: validMask u32, system u32, gnssSvId u16, healthStatus u8, svStatus u32,
 * svInfoMask u8, elevation, azimuth, snr (floats) */
/* qmiLocPosTechMaskT_v02: 0x1 satellites, 0x2 cell, 0x4 Wi-Fi, 0x8 sensors, 0x10 reference location, 0x20 an injected position */
#define LOC_TECHNOLOGY_SATELLITE        0x1u

#define LOC_SV_INFO_SIZE                28
#define LOC_SV_VALID_SYSTEM             0x01u
#define LOC_SV_VALID_PROCESS_STATUS     0x08u
#define LOC_SV_VALID_SNR                0x80u
#define LOC_SV_STATUS_TRACK             3

#define LOC_SESSION_ID          1

/* the largest XTRA part a request carries (QMI_LOC_MAX_PREDICTED_ORBITS_PART_LEN_V02) */
#define LOC_XTRA_PART_MAX       1024

static uint16_t
le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t
le64(const uint8_t *p)
{
	return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32;
}

/*
 * A Server List TLV: the number of servers (one byte), then each URL as a string of a length byte and its characters.
 * A list that does not fit that to its last URL is not taken at all (the servers known stay); a URL longer than the
 * state keeps is left out of it.
 */
static void
loc_xtra_servers(struct darwin_loc_xtra *x, const uint8_t *value, uint16_t size)
{
	char server[DARWIN_LOC_XTRA_SERVERS][DARWIN_LOC_XTRA_URL];
	unsigned count, at = 1, kept = 0;

	if (size < 1) return;
	count = value[0];
	for (unsigned i = 0; i < count; i++) {
		unsigned length;

		if (at >= size) return;
		length = value[at];
		if (at + 1 + length > size) return;
		if (length != 0 && length < DARWIN_LOC_XTRA_URL && kept < DARWIN_LOC_XTRA_SERVERS) {
			memcpy(server[kept], value + at + 1, length);
			server[kept][length] = 0;
			kept++;
		}
		at += 1 + length;
	}
	if (kept != 0) {
		memcpy(x->server, server, sizeof(server[0]) * kept);
		for (unsigned i = kept; i < DARWIN_LOC_XTRA_SERVERS; i++) x->server[i][0] = 0;
		x->servers = kept;
	}
}

int
darwin_loc_apply(struct darwin_loc_state *state, const void *frame, size_t length)
{
	const uint8_t *data = frame;
	struct darwin_loc_state next;
	uint16_t message, payload_size;
	bool report, have_lat = false, have_lon = false, have_hacc = false, changed = false;

	if (state == NULL || data == NULL || length < 7) return -1;
	if (data[0] != 2 && data[0] != 4) return 0;
	message = le16(data + 3);
	payload_size = le16(data + 5);
	if ((size_t)payload_size != length - 7) return -1;
	next = *state;
	report = data[0] == 4 && message == LOC_POSITION_REPORT;
	if (report) {
		/* a report stands alone: nothing of the last one is carried over */
		next.fix = (struct darwin_gnss_fix){ .version = 2 };
		next.reports++;
		next.technology = 0;
		changed = true;
	}
	for (size_t at = 7; at < length;) {
		uint8_t type;
		uint16_t size;
		const uint8_t *value;

		if (length - at < 3) return -1;
		type = data[at];
		size = le16(data + at + 1);
		at += 3;
		if (size > length - at) return -1;
		value = data + at;
		at += size;
		if (data[0] == 2 && type == 2 && size == 4) {
			/* a response's result: result, error */
			if (le16(value) != 0 && (int32_t)le16(value + 2) != next.last_error) {
				next.last_error = le16(value + 2);
				changed = true;
			}
			if (le16(value) != 0 && (message == LOC_INJECT_XTRA || message == LOC_INJECT_ORBITS)) {
				/* an XTRA part refused outright: no indication comes for it */
				next.xtra.refused++;
				next.xtra.refused_error = le16(value + 2);
				changed = true;
			}
		} else if (data[0] == 4 && message == LOC_ENGINE_STATE && type == 1 && size == 4) {
			next.engine = (int32_t)le32(value);
			changed = next.engine != state->engine;
		} else if (data[0] == 4 && (message == LOC_INJECT_XTRA || message == LOC_INJECT_ORBITS || message == LOC_GET_XTRA_SOURCE ||
		    message == LOC_GET_XTRA_VALIDITY || message == LOC_EVENT_XTRA_WANTED)) {
			struct darwin_loc_xtra *x = &next.xtra;

			if (message == LOC_EVENT_XTRA_WANTED && type == 1 && size == 8) {
				/* the receiver's own request: Allowed Sizes first, then (0x10) the servers */
				x->max_file = le32(value);
				x->max_part = le32(value + 4);
			} else if (message == LOC_EVENT_XTRA_WANTED && type == 0x10) {
				loc_xtra_servers(x, value, size);
			} else if (type == 1 && size == 4) {
				if (message == LOC_INJECT_XTRA || message == LOC_INJECT_ORBITS) x->part_status = (int32_t)le32(value);
				else if (message == LOC_GET_XTRA_VALIDITY) x->validity_status = (int32_t)le32(value);
			} else if ((message == LOC_INJECT_XTRA || message == LOC_INJECT_ORBITS) && type == 0x10 && size == 2) {
				x->part_number = le16(value);
			} else if (message == LOC_GET_XTRA_VALIDITY && type == 0x10 && size == 10) {
				x->valid_from = le64(value);
				x->valid_hours = le16(value + 8);
			} else if (message == LOC_GET_XTRA_SOURCE && type == 0x10 && size == 8) {
				x->max_file = le32(value);
				x->max_part = le32(value + 4);
			} else if (message == LOC_GET_XTRA_SOURCE && type == 0x11) {
				loc_xtra_servers(x, value, size);
			}
			changed = true;
		} else if (data[0] == 4 && type == 1 && size == 4 &&
		    (message == LOC_SET_OPERATION_MODE || message == LOC_INJECT_POSITION || message == LOC_INJECT_UTC_TIME)) {
			/* the outcome of a request comes as an indication with its status */
			int32_t status = (int32_t)le32(value);
			if (message == LOC_SET_OPERATION_MODE) next.mode_status = status;
			else if (message == LOC_INJECT_POSITION) next.position_status = status;
			else next.time_status = status;
			changed = true;
		} else if (data[0] == 4 && message == LOC_SV_INFO && type == 0x10 && size >= 1 &&
		    size == 1 + (size_t)value[0] * LOC_SV_INFO_SIZE) {
			struct darwin_loc_sky sky = { .listed = value[0] };
			for (unsigned i = 0; i < value[0]; i++) {
				const uint8_t *sv = value + 1 + i * LOC_SV_INFO_SIZE;
				uint32_t valid = le32(sv), system = le32(sv + 4), snr = le32(sv + 24);
				/* a positive float's bits order as the numbers do */
				if ((valid & LOC_SV_VALID_SNR) && snr != 0 && !(snr & 0x80000000u)) {
					sky.heard++;
					if (snr > sky.best_snr) sky.best_snr = snr;
					if ((valid & LOC_SV_VALID_SYSTEM) && system < 8) sky.by_system[system]++;
				}
				if ((valid & LOC_SV_VALID_PROCESS_STATUS) && le32(sv + 11) == LOC_SV_STATUS_TRACK) sky.tracked++;
			}
			next.sky = sky;
			next.sky_reports++;
			next.sky_tlv_size = size;
			changed = true;
		} else if (data[0] == 4 && message == LOC_SV_INFO && type == 0x10) {
			/* a list laid out otherwise than this file knows: said, not read */
			next.sky_reports++;
			next.sky_tlv_size = size;
			next.sky = (struct darwin_loc_sky){0};
			changed = true;
		} else if (report) {
			switch (type) {
			case 0x01: if (size == 4) next.fix.session_status = le32(value); break;
			case 0x10: if (size == 8) { next.fix.lat = le64(value); have_lat = true; } break;
			case 0x11: if (size == 8) { next.fix.lon = le64(value); have_lon = true; } break;
			case 0x12: if (size == 4) { next.fix.hacc = le32(value); have_hacc = true; } break;
			case 0x18: if (size == 4) { next.fix.speed = le32(value); next.fix.has |= DARWIN_GNSS_HAS_SPEED; } break;
			case 0x1a: if (size == 4) { next.fix.alt = le32(value); next.fix.has |= DARWIN_GNSS_HAS_ALT; } break;
			case 0x1c: if (size == 4) { next.fix.vacc = le32(value); next.fix.has |= DARWIN_GNSS_HAS_VACC; } break;
			case 0x20: if (size == 4) { next.fix.course = le32(value); next.fix.has |= DARWIN_GNSS_HAS_COURSE; } break;
			case 0x23: if (size == 4) next.technology = le32(value); break;
			case 0x25: if (size == 8) { next.fix.utc_ms = (int64_t)le64(value); next.fix.has |= DARWIN_GNSS_HAS_UTC; } break;
			case 0x2c: if (size >= 1) next.fix.satellites = value[0]; break;
			default: break;
			}
		}
	}
	if (data[0] == 4 && (message == LOC_INJECT_XTRA || message == LOC_INJECT_ORBITS)) {
		next.xtra_answers++;
		next.xtra.parts_taken += next.xtra.part_status == 0;
	}
	if (data[0] == 4 && message == LOC_EVENT_XTRA_WANTED) next.xtra.requests++;
	if (report) {
		/*
		 * A position only when the report has one, and only for success or an intermediate report
		 * while the receiver converges. The numbers' ranges are the reader's to check (no floating
		 * point here); an uncertainty that is zero, negative or not a number is refused by its bits.
		 */
		uint32_t h = next.fix.hacc;
		bool hacc_ok = have_hacc && h != 0 && !(h & 0x80000000u) && (h & 0x7f800000u) != 0x7f800000u;
		/*
		 * And only a position the satellites took part in (technology bit 0): before the receiver has any,
		 * its reports give back the rough position it was given (Wi-Fi, 0x24) or a cell's -- which are
		 * locationd's own, and no GNSS fix.
		 */
		next.fix.valid = have_lat && have_lon && hacc_ok && (next.technology & LOC_TECHNOLOGY_SATELLITE) &&
		    (next.fix.session_status == 0 || next.fix.session_status == 1);
		if (next.fix.valid) next.fixes++;
	}
	if (!changed) return 0;
	*state = next;
	return 1;
}

static void
loc_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	struct darwin_loc_client *client = context;

	if (!client->connected || node != client->peer_node || port != client->peer_port) return;
	client->answers++;
	if (darwin_loc_apply(&client->state, data, length) == 1 && client->changed != NULL)
		client->changed(client->context, &client->state);
}

static void
loc_server(void *context, bool arrived, uint32_t service, uint32_t revision, uint32_t instance,
    uint32_t node, uint32_t port)
{
	struct darwin_loc_client *client = context;

	(void)revision;
	(void)instance;
	if (service != QMI_LOC) return;
	if (arrived && !client->connected) {
		client->connected = true;
		client->peer_node = node;
		client->peer_port = port;
		printf("loc: the modem's location service is there (node %u port %u)\n", node, port);
	} else if (!arrived && client->connected && node == client->peer_node && port == client->peer_port) {
		client->connected = false;
		client->running = false;
		client->state.fix.valid = 0;
		if (client->changed != NULL) client->changed(client->context, &client->state);
	}
}

/* One request: header (type 0, transaction, message, length) and the TLVs already laid out. */
static int
loc_send(struct darwin_loc_client *client, uint16_t message, const uint8_t *tlvs, size_t size)
{
	uint8_t frame[7 + 32 + LOC_XTRA_PART_MAX];   /* (an XTRA part with its TLVs is the largest request) */

	if (size > sizeof(frame) - 7) return -1;
	client->transaction++;
	if (client->transaction == 0) client->transaction++;
	frame[0] = 0;
	frame[1] = (uint8_t)client->transaction;
	frame[2] = (uint8_t)(client->transaction >> 8);
	frame[3] = (uint8_t)message;
	frame[4] = (uint8_t)(message >> 8);
	frame[5] = (uint8_t)size;
	frame[6] = (uint8_t)(size >> 8);
	if (size != 0) memcpy(frame + 7, tlvs, size);
	return client->transport->send(client->port, client->peer_node, client->peer_port, frame, 7 + size);
}

static size_t
put_tlv(uint8_t *at, uint8_t type, uint64_t value, unsigned size)
{
	at[0] = type;
	at[1] = (uint8_t)size;
	at[2] = 0;
	for (unsigned i = 0; i < size; i++) at[3 + i] = (uint8_t)(value >> (8 * i));
	return 3 + size;
}

int
darwin_loc_client_open(struct darwin_loc_client *client, const struct darwin_qrtr_ops *transport,
    void (*changed)(void *, const struct darwin_loc_state *), void *context)
{
	int error;

	if (client == NULL || transport == NULL || transport->open == NULL || transport->lookup == NULL ||
	    transport->send == NULL || transport->close == NULL) return -1;
	*client = (struct darwin_loc_client){0};
	client->state.mode_status = client->state.position_status = client->state.time_status = -1;
	client->state.xtra.version = 1;
	client->state.xtra.validity_status = client->state.xtra.part_status = -1;
	client->transport = transport;
	client->changed = changed;
	client->context = context;
	client->port = transport->open(transport, loc_receive, loc_server, client);
	if (client->port == NULL) return -1;
	error = transport->lookup(client->port, QMI_LOC, 0, 0);
	if (error != 0) {
		darwin_loc_client_close(client);
		return error;
	}
	return 0;
}

int
darwin_loc_client_start(struct darwin_loc_client *client)
{
	uint8_t tlvs[48];
	size_t n = 0;
	int error;

	if (client == NULL || client->port == NULL || !client->connected) return -1;
	n += put_tlv(tlvs + n, 0x01, LOC_EVENT_POSITION_REPORT | LOC_EVENT_GNSS_SV_INFO | LOC_EVENT_ENGINE_STATE |
	    LOC_EVENT_FIX_SESSION_STATE | LOC_EVENT_XTRA_REQUEST, 8);
	/*
	 * Who registers, as Android's HAL says it (TLVs newer than location_service_v02.h of 2016, taken from its
	 * request): a client name 0x10 ("MHAL"), a client type 0x11 (1), no position request notices 0x12. (GNSS SV
	 * Info, which Android gets about once a second, has not come to this client either way: still to be found.)
	 */
	n += put_tlv(tlvs + n, 0x10, 0x4c41484d, 4);
	n += put_tlv(tlvs + n, 0x11, 1, 4);
	n += put_tlv(tlvs + n, 0x12, 0, 1);
	error = loc_send(client, LOC_REGISTER_EVENTS, tlvs, n);
	if (error != 0) return error;
	n = put_tlv(tlvs, 0x01, LOC_OPER_MODE_STANDALONE, 4);
	error = loc_send(client, LOC_SET_OPERATION_MODE, tlvs, n);
	if (error != 0) return error;
	n = 0;
	n += put_tlv(tlvs + n, 0x01, LOC_SESSION_ID, 1);
	n += put_tlv(tlvs + n, 0x10, 1, 4);         /* fix recurrence: periodic */
	n += put_tlv(tlvs + n, 0x11, 3, 4);         /* horizontal accuracy: high */
	n += put_tlv(tlvs + n, 0x12, 1, 4);         /* intermediate reports: on (positions while it converges) */
	n += put_tlv(tlvs + n, 0x13, 1000, 4);      /* minimum interval between reports, ms */
	error = loc_send(client, LOC_START, tlvs, n);
	if (error == 0) client->running = true;
	return error;
}

int
darwin_loc_client_hint(struct darwin_loc_client *client, const struct darwin_gnss_hint *hint)
{
	uint8_t tlvs[64];
	size_t n = 0;
	int error;

	if (client == NULL || client->port == NULL || !client->connected || hint == NULL || hint->version != 1) return -1;
	if (hint->kind == DARWIN_GNSS_HINT_TIME) {
		/* Inject UTC Time: timeUtc (ms since 1970), timeUnc (ms) */
		n += put_tlv(tlvs + n, 0x01, (uint64_t)hint->utc_ms, 8);
		n += put_tlv(tlvs + n, 0x02, hint->unc_ms, 4);
		error = loc_send(client, LOC_INJECT_UTC_TIME, tlvs, n);
		if (error == 0) client->state.times_given++;
		return error;
	}
	if (hint->kind != DARWIN_GNSS_HINT_POSITION) return -1;
	/*
	 * Inject Position as Android sends it: latitude 0x10, longitude 0x11, circular horizontal uncertainty
	 * 0x12, its confidence 0x13 (68%), the time it was so 0x1b, the source 0x1d.
	 */
	n += put_tlv(tlvs + n, 0x10, hint->lat, 8);
	n += put_tlv(tlvs + n, 0x11, hint->lon, 8);
	n += put_tlv(tlvs + n, 0x12, hint->hacc, 4);
	n += put_tlv(tlvs + n, 0x13, 68, 1);
	if (hint->utc_ms > 0) n += put_tlv(tlvs + n, 0x1b, (uint64_t)hint->utc_ms, 8);
	n += put_tlv(tlvs + n, 0x1d, hint->source, 4);
	error = loc_send(client, LOC_INJECT_POSITION, tlvs, n);
	if (error == 0) client->state.positions_given++;
	return error;
}

int
darwin_loc_client_stop(struct darwin_loc_client *client)
{
	uint8_t tlvs[8];
	size_t n;
	int error;

	if (client == NULL || client->port == NULL || !client->connected) return -1;
	n = put_tlv(tlvs, 0x01, LOC_SESSION_ID, 1);
	error = loc_send(client, LOC_STOP, tlvs, n);
	client->running = false;
	client->state.fix.valid = 0;
	return error;
}

int
darwin_loc_client_xtra_query(struct darwin_loc_client *client)
{
	int error;

	if (client == NULL || client->port == NULL || !client->connected) return -1;
	error = loc_send(client, LOC_GET_XTRA_VALIDITY, NULL, 0);
	if (error != 0) return error;
	return loc_send(client, LOC_GET_XTRA_SOURCE, NULL, 0);
}

/*
 * Inject XTRA Data: Total Size 0x01, Total Parts 0x02, Part Number 0x03, the part 0x04 (its length in two bytes, then the
 * bytes), Format 0x10 (0: Qualcomm's XTRA) -- the TLVs of the older Inject Predicted Orbits Data, which this modem
 * refuses. The receiver answers each part with an indication; the next part goes after it.
 */
int
darwin_loc_client_xtra_part(struct darwin_loc_client *client, uint32_t whole_size, uint16_t parts, uint16_t part,
    const uint8_t *data, uint16_t size)
{
	uint8_t tlvs[32 + LOC_XTRA_PART_MAX];
	size_t n = 0;

	if (client == NULL || client->port == NULL || !client->connected || data == NULL || size == 0 ||
	    size > LOC_XTRA_PART_MAX || part == 0 || part > parts) return -1;
	n += put_tlv(tlvs + n, 0x01, whole_size, 4);
	n += put_tlv(tlvs + n, 0x02, parts, 2);
	n += put_tlv(tlvs + n, 0x03, part, 2);
	tlvs[n++] = 0x04;
	tlvs[n++] = (uint8_t)(size + 2);
	tlvs[n++] = (uint8_t)((size + 2) >> 8);
	tlvs[n++] = (uint8_t)size;
	tlvs[n++] = (uint8_t)(size >> 8);
	memcpy(tlvs + n, data, size);
	n += size;
	n += put_tlv(tlvs + n, 0x10, 0, 4);
	return loc_send(client, LOC_INJECT_XTRA, tlvs, n);
}

void
darwin_loc_client_close(struct darwin_loc_client *client)
{
	if (client != NULL && client->port != NULL) {
		client->transport->close(client->port);
		client->port = NULL;
		client->connected = false;
		client->running = false;
	}
}

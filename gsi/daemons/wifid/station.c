/*
 * darwin-wifid: the wpa_supplicant spoken to for the kernel. Commands go to it one at a time and are answered (control()); what
 * happens on its own comes as events (next_event(), event()). The kernel's requests (gsi_wifi.h) are answered with them: scans,
 * joins, the link's quality. A network's name is never said in the log, nor a passphrase.
 *
 * Nothing here is Linux's or Android's own, so that the build machine can try it: workbench/wifid_test.c plays both sides.
 */
#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include "wifid.h"

#define NOISE_FLOOR             (-95)   /* what is said where the radio does not tell its noise (as kernel/lx) */
#define SCAN_FRESH_S            60      /* access points the wpa_supplicant last heard longer ago are not passed on */
#define HEARD_MOST              128     /* (as sta.c's list) */
#ifndef CONTROL_WAIT_MS
#define CONTROL_WAIT_MS         10000   /* a command's answer is waited for this long (the test: less) */
#endif

/* ---- the control interface ---------------------------------------------------------------------------------------- */

/*
 * The next answer on the control interface into REPLY (NUL-ended): its length, or -1 when none comes. The interface has no
 * numbers to tell one command's answer from another's: they come in the order of the commands. One that came too late would be
 * read as the next command's, that one's as the one's after, and so for good. So after a wait in vain the next command goes out
 * only behind a PING whose PONG has come: every answer before that is an old one.
 */
static bool behind;

static int
answer(char *reply, size_t room)
{
	struct pollfd p = { .fd = command_socket, .events = POLLIN };
	ssize_t n;

	if (poll(&p, 1, CONTROL_WAIT_MS) != 1 || (n = recv(command_socket, reply, room - 1, 0)) < 0) {
		reply[0] = 0;
		behind = true;
		return -1;
	}
	reply[n] = 0;
	return (int)n;
}

/* a command on the control interface, its reply into REPLY (NUL-ended); its length, or -1 */
int
control(const char *command, char *reply, size_t room)
{
	int n;

	reply[0] = 0;
	if (command_socket < 0) {
		return -1;
	}
	if (behind) {
		if (send(command_socket, "PING", 4, 0) < 0) {
			return -1;
		}
		do {
			if (answer(reply, room) < 0) {
				return -1;
			}
		} while (strncmp(reply, "PONG", 4) != 0);
		behind = false;
	}
	if (send(command_socket, command, strlen(command), 0) < 0) {
		return -1;
	}
	do {
		n = answer(reply, room);
	} while (n >= 4 && strncmp(reply, "PONG", 4) == 0);     /* (of a PING before, that was not waited for either) */
	return n;
}

/* a new wpa_supplicant's: nothing is owed on it */
void
control_new(void)
{
	behind = false;
}

bool
control_ok(const char *command)
{
	char reply[64];

	return control(command, reply, sizeof(reply)) >= 2 && strncmp(reply, "OK", 2) == 0;
}

/* ---- what the wpa_supplicant says --------------------------------------------------------------------------------- */

/* the value of KEY= in a reply of lines KEY=VALUE, into OUT; false where there is no such line */
static bool
value_of(const char *text, const char *key, char *out, size_t room)
{
	const size_t k = strlen(key);

	for (const char *line = text; line != NULL && *line != 0; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
		if (strncmp(line, key, k) == 0 && line[k] == '=') {
			const char *v = line + k + 1, *end = strchr(v, '\n');
			size_t n = end != NULL ? (size_t)(end - v) : strlen(v);

			n = n < room - 1 ? n : room - 1;
			memcpy(out, v, n);
			out[n] = 0;
			return true;
		}
	}
	return false;
}

static long
number_of(const char *text, const char *key, long otherwise)
{
	char v[32];

	return value_of(text, key, v, sizeof(v)) ? strtol(v, NULL, 0) : otherwise;
}

static bool
address_from(const char *text, uint8_t out[6])
{
	unsigned b[6];

	if (sscanf(text, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
		return false;
	}
	for (int i = 0; i < 6; i++) {
		out[i] = (uint8_t)b[i];
	}
	return true;
}

static int
hex_digit(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* (BSS's fields: id, bssid, freq, beacon_int, capabilities, level, age, ie, ssid) */
#define BSS_MASK                "0x169f"

/* one access point as the wpa_supplicant has it (a reply of BSS); false if it is not one */
static bool
bss_from(const char *text, struct gsi_wifi_bss *b)
{
	char v[GSI_WIFI_ELEMENTS_MOST * 2 + 8];
	unsigned n = 0;

	memset(b, 0, sizeof(*b));
	if (!value_of(text, "bssid", v, sizeof(v)) || !address_from(v, b->bssid)) {
		return false;
	}
	b->frequency = (uint16_t)number_of(text, "freq", 0);
	b->beacon_interval = (uint16_t)number_of(text, "beacon_int", 100);
	b->capability = (uint16_t)number_of(text, "capabilities", 0);
	b->rssi = (int16_t)number_of(text, "level", -100);
	b->age_ms = (uint32_t)number_of(text, "age", 0) * 1000;
	/* (the elements in hex: a reply cut short at the end of its room is cut at a whole element below) */
	if (value_of(text, "ie", v, sizeof(v))) {
		for (const char *p = v; p[0] != 0 && p[1] != 0 && n < GSI_WIFI_ELEMENTS_MOST; p += 2) {
			const int hi = hex_digit(p[0]), lo = hex_digit(p[1]);

			if (hi < 0 || lo < 0) {
				break;
			}
			b->elements[n++] = (uint8_t)(hi << 4 | lo);
		}
	}
	/* whole elements only, and the name from the first (element 0), as the beacon has it */
	unsigned whole = 0;
	while (whole + 2 <= n && whole + 2 + b->elements[whole + 1] <= n) {
		if (b->elements[whole] == 0 && b->ssid_length == 0 && b->elements[whole + 1] <= 32) {
			b->ssid_length = b->elements[whole + 1];
			memcpy(b->ssid, &b->elements[whole + 2], b->ssid_length);
		}
		whole += 2 + b->elements[whole + 1];
	}
	b->elements_length = (uint16_t)whole;
	return true;
}

/* the next event within TIMEOUT_MS, its "<N>" taken off, into LINE; false: none (or the wpa_supplicant is gone) */
bool
next_event(char *line, size_t room, int timeout_ms)
{
	struct pollfd p = { .fd = event_socket, .events = POLLIN };
	char text[1024];
	ssize_t n;

	if (event_socket < 0 || poll(&p, 1, timeout_ms) != 1 || (n = recv(event_socket, text, sizeof(text) - 1, 0)) <= 0) {
		return false;
	}
	text[n] = 0;
	const char *s = text[0] == '<' && strchr(text, '>') != NULL ? strchr(text, '>') + 1 : text;
	snprintf(line, room, "%s", s);
	return true;
}

/* what has happened up to now, seen to before a request that waits for an event of its own */
static void
events_now(void)
{
	char line[1024];

	while (next_event(line, sizeof(line), 0)) {
		event(line);
	}
}

/* the event's name and nothing of what follows it (a network's name may) */
static void
event_said(const char *line)
{
	static unsigned said;
	char name[64];
	const char *reason = strstr(line, "reason=");
	size_t n = strcspn(line, " ");

	/*
	 * (not the ones that come all the time: the states it goes through, what it hears, and the "connection ... completed
	 * (auth)" Android's wpa_supplicant sends again on every SIGNAL_POLL)
	 */
	if (strncmp(line, "CTRL-EVENT-", 11) != 0 || strncmp(line, "CTRL-EVENT-BSS-", 15) == 0 ||
	    strncmp(line, "CTRL-EVENT-SCAN-", 16) == 0 || strncmp(line, "CTRL-EVENT-STATE-CHANGE", 23) == 0 ||
	    strncmp(line, "CTRL-EVENT-DSCP-POLICY", 22) == 0 || strncmp(line, "CTRL-EVENT-SUBNET-STATUS", 24) == 0 ||
	    strncmp(line, "CTRL-EVENT-NETWORK-ADDED", 24) == 0 || strstr(line, "completed (auth)") != NULL || said++ > 400) {
		return;
	}
	snprintf(name, sizeof(name), "%.*s", (int)(n < 60 ? n : 60), line);
	if (reason != NULL) {
		say("%s (%.*s)\n", name, (int)strcspn(reason, " "), reason);
	} else {
		say("%s\n", name);
	}
}

/* ---- the kernel's requests -------------------------------------------------------------------------------------- */

bool joined;
static bool leaving;
static uint8_t joined_bssid[6];
static struct gsi_wifi_joined current;

void
tell(uint32_t op, uint32_t seq, int32_t a0, const void *body, uint32_t length)
{
	struct {
		struct gsi_wifi_msg m;
		uint8_t body[GSI_WIFI_BODY_MOST];
	} q;

	if (kernel < 0) {
		return;
	}
	memset(&q.m, 0, sizeof(q.m));
	q.m = (struct gsi_wifi_msg){ .magic = GSI_WIFI_MAGIC, .op = op, .seq = seq, .length = length, .a = { a0 } };
	if (length > 0) {
		memcpy(q.body, body, length);
	}
	if (send(kernel, &q, sizeof(q.m) + length, MSG_NOSIGNAL) < 0 && errno == EPIPE) {
		exit(0);
	}
	if (op == GSI_WIFI_STANDING) {
		wipe(q.body, length);
	}
}

static int
radio_kind(const struct gsi_wifi_bss *b, const char *width)
{
	int kind = GSI_WIFI_RATE_LEGACY;

	if (strstr(width, "no HT") != NULL) {
		return GSI_WIFI_RATE_LEGACY;
	}
	for (unsigned at = 0; at + 2 <= b->elements_length; at += 2 + b->elements[at + 1]) {
		const uint8_t id = b->elements[at];

		if (id == 255 && b->elements[at + 1] >= 1 && b->elements[at + 2] == 35) {
			return GSI_WIFI_RATE_HE;
		}
		if (id == 191 && kind < GSI_WIFI_RATE_VHT) {
			kind = GSI_WIFI_RATE_VHT;
		} else if (id == 45 && kind < GSI_WIFI_RATE_HT) {
			kind = GSI_WIFI_RATE_HT;
		}
	}
	return kind;
}

void
quality_now(struct gsi_wifi_quality *q)
{
	char reply[512], width[32] = "";
	long noise;

	memset(q, 0, sizeof(*q));
	if (control("SIGNAL_POLL", reply, sizeof(reply)) <= 0 || strncmp(reply, "FAIL", 4) == 0) {
		*q = current.quality;
		return;
	}
	q->rssi = (int16_t)number_of(reply, "RSSI", current.quality.rssi);
	noise = number_of(reply, "NOISE", 9999);
	q->noise = (int16_t)(noise < 0 && noise > -150 ? noise : NOISE_FLOOR);
	q->tx_kbps = (uint32_t)number_of(reply, "LINKSPEED", 0) * 1000;
	q->frequency = (uint16_t)number_of(reply, "FREQUENCY", current.bss.frequency);
	value_of(reply, "WIDTH", width, sizeof(width));
	q->tx_mhz = (uint16_t)(atoi(width) > 0 ? atoi(width) : 20);
	q->tx_kind = (uint8_t)radio_kind(&current.bss, width);
}

/* what the network joined is, from the wpa_supplicant: the access point, and how it is heard */
static void
joined_now(void)
{
	char reply[4096], v[32], command[64];

	if (control("STATUS", reply, sizeof(reply)) > 0 && value_of(reply, "bssid", v, sizeof(v))) {
		address_from(v, joined_bssid);
	}
	snprintf(command, sizeof(command), "BSS %02x:%02x:%02x:%02x:%02x:%02x MASK=" BSS_MASK, joined_bssid[0],
	    joined_bssid[1], joined_bssid[2], joined_bssid[3], joined_bssid[4], joined_bssid[5]);
	if (control(command, reply, sizeof(reply)) <= 0 || !bss_from(reply, &current.bss)) {
		memcpy(current.bss.bssid, joined_bssid, 6);
	}
	quality_now(&current.quality);
	current.bss.rssi = current.quality.rssi;
}

static int
do_power(bool on)
{
	if (!on) {
		if (joined) {
			leaving = true;
			control_ok("DISCONNECT");
		}
		control_ok("REMOVE_NETWORK all");
		joined = false;
		return interface_flags(false) ? GSI_WIFI_E_OK : GSI_WIFI_E_IO;
	}
	return interface_flags(true) ? GSI_WIFI_E_OK : GSI_WIFI_E_IO;
}

static void
hex_of(char *out, const uint8_t *bytes, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		sprintf(out + 2 * i, "%02x", bytes[i]);
	}
	out[2 * n] = 0;
}

int
do_scan(uint32_t seq, const struct gsi_wifi_scan *s)
{
	char command[512], reply[4096], line[1024];
	int at;
	unsigned count = 0;
	uint64_t until;
	bool done = false;

	at = snprintf(command, sizeof(command), "SCAN");
	if (s->frequency_count > 0) {
		at += snprintf(command + at, sizeof(command) - at, " freq=");
		for (unsigned i = 0; i < s->frequency_count && i < 64 && at < (int)sizeof(command) - 80; i++) {
			at += snprintf(command + at, sizeof(command) - at, "%s%u", i ? "," : "", s->frequencies[i]);
		}
	}
	if (s->passive) {
		at += snprintf(command + at, sizeof(command) - at, " passive=1");
	}
	if (s->ssid_length > 0 && s->ssid_length <= 32) {
		at += snprintf(command + at, sizeof(command) - at, " ssid ");
		hex_of(command + at, s->ssid, s->ssid_length);
	}
	events_now();                   /* (the end of a scan before this one is not this one's) */
	if (control(command, reply, sizeof(reply)) < 0) {
		return GSI_WIFI_E_DOWN;
	}
	if (strncmp(reply, "FAIL-BUSY", 9) != 0 && strncmp(reply, "OK", 2) != 0 && control("SCAN", reply, sizeof(reply)) >= 0 &&
	    strncmp(reply, "FAIL-BUSY", 9) != 0 && strncmp(reply, "OK", 2) != 0) {
		say("a scan is refused (%.40s)\n", reply);
		return GSI_WIFI_E_IO;
	}
	for (until = now_ms() + 20000; !done && now_ms() < until;) {
		if (!next_event(line, sizeof(line), left_ms(until))) {
			continue;
		}
		if (strncmp(line, "CTRL-EVENT-SCAN-RESULTS", 23) == 0) {
			done = true;
		} else if (strncmp(line, "CTRL-EVENT-SCAN-FAILED", 22) == 0) {
			say("a scan failed (%.60s)\n", line);
			return GSI_WIFI_E_IO;
		} else {
			event(line);            /* (the network may be lost, or another access point taken, while the radio scans) */
		}
	}
	if (!done) {
		return GSI_WIFI_E_TIMEOUT;
	}
	/* every access point it knows of, one at a time (a reply has 4096 bytes of room) */
	snprintf(command, sizeof(command), "BSS FIRST MASK=" BSS_MASK);
	while (count < HEARD_MOST && control(command, reply, sizeof(reply)) > 0 && reply[0] != 0 &&
	    strncmp(reply, "FAIL", 4) != 0) {
		struct gsi_wifi_bss b;
		const long id = number_of(reply, "id", -1);

		if (bss_from(reply, &b) && b.age_ms <= SCAN_FRESH_S * 1000) {
			tell(GSI_WIFI_BSS, seq, 0, &b, (uint32_t)(sizeof(b) - GSI_WIFI_ELEMENTS_MOST + b.elements_length));
			count++;
		}
		if (id < 0) {
			break;
		}
		snprintf(command, sizeof(command), "BSS NEXT-%ld MASK=" BSS_MASK, id);
	}
	if (by_hand) {
		say("a scan: %u access points\n", count);
	}
	return GSI_WIFI_E_OK;
}

int
do_join(uint32_t seq, const struct gsi_wifi_join *j)
{
	char command[256], reply[64], line[1024], hex[80];
	int error = GSI_WIFI_E_TIMEOUT;
	unsigned rejected = 0, not_found = 0;
	long id;

	if (j->ssid_length == 0 || j->ssid_length > 32 || j->passphrase_length > 64) {
		return GSI_WIFI_E_INVALID;
	}
	leaving = true;
	control_ok("DISCONNECT");
	control_ok("REMOVE_NETWORK all");
	/*
	 * (what is still to be read is the network's before: Android's wpa_supplicant says CTRL-EVENT-CONNECTED on every
	 * SIGNAL_POLL too, and one of those would be taken for this join's)
	 */
	joined = false;
	events_now();
	leaving = false;
	memset(&current, 0, sizeof(current));
	memset(joined_bssid, 0, sizeof(joined_bssid));
	if (control("ADD_NETWORK", reply, sizeof(reply)) <= 0 || (id = strtol(reply, NULL, 10)) < 0 || !isdigit((unsigned char)reply[0])) {
		return GSI_WIFI_E_IO;
	}
	hex_of(hex, j->ssid, j->ssid_length);
	snprintf(command, sizeof(command), "SET_NETWORK %ld ssid %s", id, hex);
	bool ok = control_ok(command);
	snprintf(command, sizeof(command), "SET_NETWORK %ld scan_ssid 1", id);
	ok &= control_ok(command);
	if (memcmp(j->bssid, "\0\0\0\0\0\0", 6) != 0) {
		snprintf(command, sizeof(command), "SET_NETWORK %ld bssid %02x:%02x:%02x:%02x:%02x:%02x", id, j->bssid[0],
		    j->bssid[1], j->bssid[2], j->bssid[3], j->bssid[4], j->bssid[5]);
		ok &= control_ok(command);
	}
	if (j->security == GSI_WIFI_OPEN) {
		snprintf(command, sizeof(command), "SET_NETWORK %ld key_mgmt NONE", id);
		ok &= control_ok(command);
	} else if (j->passphrase_length >= 8 && j->passphrase_length <= 63) {
		/* (WPA3 too: SAE takes the passphrase itself; where the driver has no SAE it is left out) */
		snprintf(command, sizeof(command), "SET_NETWORK %ld key_mgmt WPA-PSK WPA-PSK-SHA256 SAE", id);
		if (!control_ok(command)) {
			snprintf(command, sizeof(command), "SET_NETWORK %ld key_mgmt WPA-PSK WPA-PSK-SHA256", id);
			ok &= control_ok(command);
		}
		snprintf(command, sizeof(command), "SET_NETWORK %ld psk \"%.*s\"", id, j->passphrase_length, j->passphrase);
		ok &= control_ok(command);
		snprintf(command, sizeof(command), "SET_NETWORK %ld sae_password \"%.*s\"", id, j->passphrase_length,
		    j->passphrase);
		(void)control_ok(command);
		snprintf(command, sizeof(command), "SET_NETWORK %ld ieee80211w 1", id);
		(void)control_ok(command);
	} else if (j->has_pmk || j->passphrase_length == 64) {
		char key[65];

		if (j->has_pmk) {
			hex_of(key, j->pmk, 32);
		} else {
			snprintf(key, sizeof(key), "%.64s", j->passphrase);
		}
		snprintf(command, sizeof(command), "SET_NETWORK %ld key_mgmt WPA-PSK WPA-PSK-SHA256", id);
		ok &= control_ok(command);
		snprintf(command, sizeof(command), "SET_NETWORK %ld psk %s", id, key);
		ok &= control_ok(command);
		snprintf(command, sizeof(command), "SET_NETWORK %ld ieee80211w 1", id);
		(void)control_ok(command);
		wipe(key, sizeof(key));
	} else {
		ok = false;
	}
	wipe(command, sizeof(command));
	snprintf(command, sizeof(command), "SELECT_NETWORK %ld", id);
	if (!ok || !control_ok(command)) {
		control_ok("REMOVE_NETWORK all");
		return ok ? GSI_WIFI_E_IO : GSI_WIFI_E_INVALID;
	}
	for (uint64_t until = now_ms() + 40000; now_ms() < until;) {
		if (!next_event(line, sizeof(line), left_ms(until))) {
			if (supplicant > 0 && waitpid(supplicant, NULL, WNOHANG) == supplicant) {
				supplicant = 0;
				return GSI_WIFI_E_DOWN;
			}
			continue;
		}
		event_said(line);
		if (strncmp(line, "CTRL-EVENT-CONNECTED", 20) == 0) {
			error = GSI_WIFI_E_OK;
			break;
		}
		if (strncmp(line, "CTRL-EVENT-SSID-TEMP-DISABLED", 29) == 0) {
			error = strstr(line, "reason=WRONG_KEY") != NULL ? GSI_WIFI_E_KEY : GSI_WIFI_E_REFUSED;
			break;
		}
		if ((strncmp(line, "CTRL-EVENT-ASSOC-REJECT", 23) == 0 || strncmp(line, "CTRL-EVENT-AUTH-REJECT", 22) == 0) &&
		    ++rejected >= 3) {
			error = GSI_WIFI_E_REFUSED;
			break;
		}
		if (strncmp(line, "CTRL-EVENT-NETWORK-NOT-FOUND", 28) == 0 && ++not_found >= 3) {
			error = GSI_WIFI_E_NOTFOUND;
			break;
		}
	}
	if (error != GSI_WIFI_E_OK) {
		control_ok("REMOVE_NETWORK all");
		return error;
	}
	joined = true;
	joined_now();
	tell(GSI_WIFI_JOINED, seq, 0, &current, sizeof(current));
	return GSI_WIFI_E_OK;
}

int
do_leave(void)
{
	leaving = true;
	control_ok("DISCONNECT");
	control_ok("REMOVE_NETWORK all");
	joined = false;
	return GSI_WIFI_E_OK;
}

void
request(const struct gsi_wifi_msg *m, const uint8_t *body)
{
	struct gsi_wifi_quality q;
	int error;

	switch (m->op) {
	case GSI_WIFI_POWER:
		tell(GSI_WIFI_DONE, m->seq, do_power(m->a[0] != 0), NULL, 0);
		break;
	case GSI_WIFI_SCAN:
		error = m->length >= sizeof(struct gsi_wifi_scan) ? do_scan(m->seq, (const struct gsi_wifi_scan *)(const void *)body) :
		    GSI_WIFI_E_INVALID;
		tell(GSI_WIFI_DONE, m->seq, error, NULL, 0);
		break;
	case GSI_WIFI_JOIN:
		error = m->length >= sizeof(struct gsi_wifi_join) ? do_join(m->seq, (const struct gsi_wifi_join *)(const void *)body) :
		    GSI_WIFI_E_INVALID;
		say("a join: %d\n", error);
		tell(GSI_WIFI_DONE, m->seq, error, NULL, 0);
		break;
	case GSI_WIFI_LEAVE:
		tell(GSI_WIFI_DONE, m->seq, do_leave(), NULL, 0);
		break;
	case GSI_WIFI_COUNTRY:
		do_country(m->seq, m->a[0]);
		break;
	case GSI_WIFI_QUALITY:
		if (joined) {
			quality_now(&q);
			current.quality = q;
		} else {
			memset(&q, 0, sizeof(q));
		}
		tell(GSI_WIFI_DONE, m->seq, GSI_WIFI_E_OK, &q, sizeof(q));
		break;
	default:
		tell(GSI_WIFI_DONE, m->seq, GSI_WIFI_E_INVALID, NULL, 0);
		break;
	}
}

/* an event that came while nothing was asked */
void
event(const char *line)
{
	event_said(line);
	if (strncmp(line, "CTRL-EVENT-DISCONNECTED", 23) == 0) {
		if (joined && !leaving) {
			/* (forgotten: what is joined next is Darwin's to say, not the wpa_supplicant's) */
			joined = false;
			control_ok("REMOVE_NETWORK all");
			tell(GSI_WIFI_LOST, 0, GSI_WIFI_E_RESET, NULL, 0);
		}
		leaving = false;
	} else if (strncmp(line, "CTRL-EVENT-CONNECTED", 20) == 0 && joined) {
		/*
		 * Another access point of the network (a roam): what is joined told again. The access point is the event's own
		 * ("... onnection to <bssid> completed"), not asked for: Android's wpa_supplicant answers every SIGNAL_POLL
		 * (joined_now()) with a "CTRL-EVENT-CONNECTED - connection to ... completed (auth)" -- asked on each, it was a
		 * loop that never let go, the kernel's requests unanswered.
		 */
		const char *to = strstr(line, "onnection to ");
		uint8_t now[6];

		if (to != NULL && address_from(to + 13, now) && memcmp(now, joined_bssid, 6) != 0) {
			joined_now();
			tell(GSI_WIFI_JOINED, 0, 0, &current, sizeof(current));
		}
	}
}

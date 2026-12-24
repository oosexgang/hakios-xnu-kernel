/*
 * darwin-wifid's talk with the wpa_supplicant for the kernel (gsi/daemons/wifid/station.c), compiled as it is. The test is both of
 * them: a wpa_supplicant that answers in the order it was asked, late when it is told to, and says its events when they come,
 * and the kernel at the other end of the socket.
 *
 *   wifid_test SCENARIO            one scenario a process
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "wifid.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- the rest of darwin-wifid ---- */

char ifname[IFNAMSIZ] = "wlan0", how[32];
bool by_hand;
int kernel = -1, command_socket = -1, event_socket = -1;
pid_t supplicant;

uint64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}
int
left_ms(uint64_t until)
{
	const uint64_t now = now_ms();

	/* (a wait for what never comes: a second is enough here) */
	return until > now ? (until - now > 1000 ? 1000 : (int)(until - now)) : 0;
}
bool interface_flags(bool up) { (void)up; return true; }
void do_country(uint32_t seq, int32_t asked) { (void)seq, (void)asked; }

/* ---- the wpa_supplicant ---- */

static int its_commands, its_events, its_kernel;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char asked[256][256];                    /* the commands it got */
static unsigned asked_count;
static const char *late;                        /* the command that is answered only LATE_MS later */
#define LATE_MS (CONTROL_WAIT_MS * 3 / 2)
static const char *on_scan[8], *on_select[8];   /* its events as it is told to scan, and to join */
static const char *bss[4];                      /* what it hears: BSS FIRST, and NEXT */
static const char *status = "bssid=02:00:00:00:00:01\nwpa_state=COMPLETED\n";

static void
says(const char *event)
{
	send(its_events, event, strlen(event), 0);
}

static void *
runs(void *unused)
{
	char c[512], number[16];
	unsigned at = 0;
	ssize_t n;

	(void)unused;
	while ((n = recv(its_commands, c, sizeof(c) - 1, 0)) > 0) {
		const char *answer = "OK\n";

		c[n] = 0;
		pthread_mutex_lock(&lock);
		snprintf(asked[asked_count++ % 256], sizeof(asked[0]), "%s", c);
		pthread_mutex_unlock(&lock);
		if (late != NULL && strncmp(c, late, strlen(late)) == 0) {
			late = NULL;
			usleep(LATE_MS * 1000);
		}
		if (strcmp(c, "PING") == 0) {
			answer = "PONG\n";
		} else if (strcmp(c, "ADD_NETWORK") == 0) {
			static int networks;

			snprintf(number, sizeof(number), "%d\n", networks++);
			answer = number;
		} else if (strcmp(c, "STATUS") == 0) {
			answer = status;
		} else if (strcmp(c, "SIGNAL_POLL") == 0) {
			/* (as Android's says it, on every one) */
			says("<3>CTRL-EVENT-CONNECTED - connection to 02:00:00:00:00:01 completed (auth) [id=0]");
			answer = "RSSI=-50\nLINKSPEED=433\nNOISE=9999\nFREQUENCY=5180\nWIDTH=80 MHz\n";
		} else if (strncmp(c, "BSS ", 4) == 0) {
			at = strncmp(c, "BSS NEXT", 8) == 0 ? at + 1 : 0;
			answer = at < 4 && bss[at] != NULL ? bss[at] : "";
		}
		send(its_commands, answer, strlen(answer), 0);
		if (strncmp(c, "SCAN", 4) == 0 || strncmp(c, "SELECT_NETWORK", 14) == 0) {
			const char **events = c[1] == 'C' ? on_scan : on_select;

			for (unsigned i = 0; i < 8 && events[i] != NULL; i++) {
				says(events[i]);
			}
		}
	}
	return NULL;
}

/* whether it was asked for a command that begins so */
static bool
was_asked(const char *command)
{
	bool found = false;

	pthread_mutex_lock(&lock);
	for (unsigned i = 0; i < asked_count && i < 256; i++) {
		found |= strncmp(asked[i], command, strlen(command)) == 0;
	}
	pthread_mutex_unlock(&lock);
	return found;
}

/* ---- the kernel ---- */

static struct {
	struct gsi_wifi_msg m;
	union {
		uint8_t body[GSI_WIFI_BODY_MOST];
		struct gsi_wifi_bss bss;
		struct gsi_wifi_joined joined;
		struct gsi_wifi_quality quality;
	};
} got;

/* the next message of darwin-wifid's of kind OP, those before it passed over; false: there is none */
static bool
told(uint32_t op)
{
	while (recv(its_kernel, &got, sizeof(got), MSG_DONTWAIT) > 0) {
		if (got.m.op == op) {
			return true;
		}
	}
	return false;
}

static void
kernel_asks(uint32_t op, const void *body, uint32_t length)
{
	static uint32_t seq;
	const struct gsi_wifi_msg m = { .magic = GSI_WIFI_MAGIC, .op = op, .seq = ++seq, .length = length, .a = { 1 } };

	request(&m, body);
}

static struct gsi_wifi_join
network(const char *name, const char *passphrase)
{
	struct gsi_wifi_join j = { .ssid_length = (uint8_t)strlen(name), .security = passphrase ? GSI_WIFI_PSK : GSI_WIFI_OPEN };

	memcpy(j.ssid, name, j.ssid_length);
	if (passphrase != NULL) {
		j.passphrase_length = (uint8_t)strlen(passphrase);
		memcpy(j.passphrase, passphrase, j.passphrase_length);
	}
	return j;
}

#define CONNECTED       "<3>CTRL-EVENT-CONNECTED - Connection to 02:00:00:00:00:01 completed [id=0 id_str=]"
#define HOME_BSS        "id=1\nbssid=02:00:00:00:00:01\nfreq=5180\nbeacon_int=100\ncapabilities=0x1111\nlevel=-50\nage=1\n" \
	                "ie=0004686f6d652d0102\nssid=home\n"

static int
join(const char *name, const char *passphrase)
{
	const struct gsi_wifi_join j = network(name, passphrase);

	kernel_asks(GSI_WIFI_JOIN, &j, sizeof(j));
	/* (GSI_WIFI_JOINED, when there is one, comes before the answer) */
	int32_t error = -1;
	while (recv(its_kernel, &got, sizeof(got), MSG_DONTWAIT) > 0) {
		if (got.m.op == GSI_WIFI_DONE) {
			error = got.m.a[0];
		}
	}
	return error;
}

/* ---- scenarios ---- */

/* what is heard, one access point at a time: the name out of its elements, whole elements only, the old ones left out */
static void
scan(void)
{
	const struct gsi_wifi_scan s = { .frequency_count = 2, .frequencies = { 2412, 5180 }, .ssid_length = 2, .ssid = "ab" };

	on_scan[0] = "<3>CTRL-EVENT-SCAN-STARTED ";
	on_scan[1] = "<3>CTRL-EVENT-SCAN-RESULTS ";
	bss[0] = HOME_BSS;
	bss[1] = "id=2\nbssid=02:00:00:00:00:02\nfreq=2412\nlevel=-70\nage=61\nie=000161\n";
	bss[2] = "id=3\nbssid=02:00:00:00:00:03\nfreq=2412\nlevel=-80\nage=0\nie=00ff61\n";
	kernel_asks(GSI_WIFI_SCAN, &s, sizeof(s));
	CHECK(was_asked("SCAN freq=2412,5180 ssid 6162"), "%s", asked[0]);
	CHECK(told(GSI_WIFI_BSS) && got.bss.ssid_length == 4 && memcmp(got.bss.ssid, "home", 4) == 0 && got.bss.elements_length == 9 &&
	    got.bss.frequency == 5180 && got.bss.rssi == -50 && got.bss.capability == 0x1111, "the first: %u bytes of elements",
	    got.bss.elements_length);
	CHECK(told(GSI_WIFI_BSS) && got.bss.bssid[5] == 3 && got.bss.ssid_length == 0 && got.bss.elements_length == 0,
	    "the one heard 61 s ago is left out, and an element longer than the rest is none");
	CHECK(told(GSI_WIFI_DONE) && got.m.a[0] == GSI_WIFI_E_OK, "done");
}

/* the end of a scan of the wpa_supplicant's own, not read yet, is not the end of the one the kernel asks for */
static void
scan_before(void)
{
	const struct gsi_wifi_scan s = { 0 };

	says("<3>CTRL-EVENT-SCAN-RESULTS ");
	on_scan[0] = "<3>CTRL-EVENT-SCAN-FAILED ret=-16";
	kernel_asks(GSI_WIFI_SCAN, &s, sizeof(s));
	CHECK(told(GSI_WIFI_DONE) && got.m.a[0] == GSI_WIFI_E_IO, "its own scan failed: %d", got.m.a[0]);
}

/* the access point sends the station away while the radio scans */
static void
scan_lost(void)
{
	const struct gsi_wifi_scan s = { 0 };

	bss[0] = HOME_BSS;
	on_select[0] = CONNECTED;
	CHECK(join("home", NULL) == GSI_WIFI_E_OK && joined, "joined");
	on_scan[0] = "<3>CTRL-EVENT-DISCONNECTED bssid=02:00:00:00:00:01 reason=4";
	on_scan[1] = "<3>CTRL-EVENT-SCAN-RESULTS ";
	kernel_asks(GSI_WIFI_SCAN, &s, sizeof(s));
	CHECK(!joined && told(GSI_WIFI_LOST), "the kernel is told that the network is lost");
}

/* a join: what is asked for, and what the kernel is told */
static void
joins(void)
{
	bss[0] = HOME_BSS;
	on_select[0] = CONNECTED;
	const struct gsi_wifi_join j = network("home", "pass \"word\"");

	kernel_asks(GSI_WIFI_JOIN, &j, sizeof(j));
	CHECK(was_asked("SET_NETWORK 0 ssid 686f6d65") && was_asked("SET_NETWORK 0 psk \"pass \"word\"\"") &&
	    was_asked("SET_NETWORK 0 key_mgmt WPA-PSK WPA-PSK-SHA256 SAE") && was_asked("SELECT_NETWORK 0"), "what is asked for");
	CHECK(told(GSI_WIFI_JOINED) && got.joined.bss.bssid[5] == 1 && got.joined.bss.ssid_length == 4 && got.joined.quality.rssi == -50 &&
	    got.joined.quality.tx_kbps == 433000 && got.joined.quality.tx_mhz == 80, "joined");
	CHECK(told(GSI_WIFI_DONE) && got.m.a[0] == GSI_WIFI_E_OK, "done");
	/* another access point of the network, the same one again, and the network lost */
	status = "bssid=02:00:00:00:00:09\n";
	event("CTRL-EVENT-CONNECTED - Connection to 02:00:00:00:00:09 completed [id=0 id_str=]");
	CHECK(told(GSI_WIFI_JOINED), "a roam is told");
	event("CTRL-EVENT-CONNECTED - connection to 02:00:00:00:00:09 completed (auth) [id=0]");
	CHECK(!told(GSI_WIFI_JOINED), "and only once");
	event("CTRL-EVENT-DISCONNECTED bssid=02:00:00:00:00:09 reason=3");
	CHECK(told(GSI_WIFI_LOST) && !joined, "lost");
	CHECK(join("home", "short") == GSI_WIFI_E_INVALID && join("", NULL) == GSI_WIFI_E_INVALID, "no such passphrase, no such name");
	on_select[0] = "<3>CTRL-EVENT-SSID-TEMP-DISABLED id=0 ssid=\"home\" auth_failures=1 duration=10 reason=WRONG_KEY";
	CHECK(join("home", "wrong password") == GSI_WIFI_E_KEY && was_asked("REMOVE_NETWORK all"), "the wrong passphrase");
}

/* the link's quality asked for just before another network is joined: its "connected" is not the new one's */
static void
join_after_quality(void)
{
	bss[0] = HOME_BSS;
	on_select[0] = CONNECTED;
	CHECK(join("home", NULL) == GSI_WIFI_E_OK, "joined");
	kernel_asks(GSI_WIFI_QUALITY, NULL, 0);
	on_select[0] = "<3>CTRL-EVENT-SSID-TEMP-DISABLED id=1 ssid=\"other\" auth_failures=1 duration=10 reason=WRONG_KEY";
	const int error = join("other", "wrong password");
	CHECK(error == GSI_WIFI_E_KEY && !joined, "the other network's passphrase is wrong: %d", error);
}

/* the wpa_supplicant says nothing of the access point it joined: nothing of the network before is told for it */
static void
joined_unknown(void)
{
	bss[0] = HOME_BSS;
	on_select[0] = CONNECTED;
	CHECK(join("home", NULL) == GSI_WIFI_E_OK, "joined");
	bss[0] = NULL;
	status = "wpa_state=COMPLETED\n";
	const struct gsi_wifi_join j = network("other", NULL);
	kernel_asks(GSI_WIFI_JOIN, &j, sizeof(j));
	CHECK(told(GSI_WIFI_JOINED) && got.joined.bss.ssid_length == 0 && got.joined.bss.bssid[5] == 0, "the network \"%.*s\" is told",
	    got.joined.bss.ssid_length, got.joined.bss.ssid);
}

/* an answer that comes too late is nobody else's */
static void
late_answer(void)
{
	char reply[256];

	late = "STATUS";
	CHECK(control("STATUS", reply, sizeof(reply)) == -1, "not in time");
	CHECK(control("SIGNAL_POLL", reply, sizeof(reply)) > 0 && strncmp(reply, "RSSI=", 5) == 0, "its own answer, not \"%.20s\"", reply);
	CHECK(control("ADD_NETWORK", reply, sizeof(reply)) > 0 && reply[0] == '0', "and the next its own, not \"%.20s\"", reply);
	/* so late that even the PING after it is not waited for */
	late = "STATUS";
	CHECK(control("STATUS", reply, sizeof(reply)) == -1, "not in time");
	late = "PING";
	usleep(LATE_MS * 1000);
	CHECK(control("SIGNAL_POLL", reply, sizeof(reply)) == -1, "nor the PING");
	CHECK(control("SIGNAL_POLL", reply, sizeof(reply)) > 0 && strncmp(reply, "RSSI=", 5) == 0, "its own, not \"%.20s\"", reply);
	CHECK(control("ADD_NETWORK", reply, sizeof(reply)) > 0 && reply[0] == '1', "its own, not \"%.20s\"", reply);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "scan", scan }, { "scan_before", scan_before }, { "scan_lost", scan_lost }, { "joins", joins },
		{ "join_after_quality", join_after_quality }, { "joined_unknown", joined_unknown }, { "late_answer", late_answer },
	};
	int pair[2], room = 1 << 20;
	pthread_t thread;

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
			continue;
		}
		if (strcmp(argv[1], scenarios[i].name) != 0) {
			continue;
		}
		socketpair(AF_UNIX, SOCK_DGRAM, 0, pair);
		command_socket = pair[0], its_commands = pair[1];
		socketpair(AF_UNIX, SOCK_DGRAM, 0, pair);
		event_socket = pair[0], its_events = pair[1];
		socketpair(AF_UNIX, SOCK_DGRAM, 0, pair);
		kernel = pair[0], its_kernel = pair[1];
		setsockopt(kernel, SOL_SOCKET, SO_SNDBUF, &room, sizeof(room));
		setsockopt(its_kernel, SOL_SOCKET, SO_RCVBUF, &room, sizeof(room));
		pthread_create(&thread, NULL, runs, NULL);
		scenarios[i].run();
		fprintf(stderr, "%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
		return failures != 0;
	}
	return argc < 2 ? 0 : 2;
}

/*
 * darwin-installer's network (net.h).
 *
 * The address is asked for over a packet socket, as there is none to ask from. The clock: a phone's own may start in 1970
 * where Android's framework, which sets it, does not run, and no certificate of a server's is valid then; it is set by
 * Apple's time server (SNTP). What is downloaded is checked by its sums in any case, whatever the time was said to be.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fib_rules.h>
#include <linux/if_packet.h>
#include <linux/rtnetlink.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/route.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "net.h"

#define say(...)        fprintf(stderr, "darwin-installer: " __VA_ARGS__)

uint64_t
now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_BOOTTIME, &ts);
	return (uint64_t)ts.tv_sec;
}

/* ---- darwin-wifid ----------------------------------------------------------------------------------------------- */

bool
net_start(struct net *n, const char *wifid)
{
	int sv[2];

	memset(n, 0, sizeof(*n));
	n->fd = -1;
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
		return false;
	}
	n->pid = fork();
	if (n->pid == 0) {
		const int hi = fcntl(sv[1], F_DUPFD, 100);

		for (int fd = 3; fd < 100; fd++) {
			close(fd);
		}
		if (hi < 0 || dup2(hi, GSI_WIFI_WIFID_FD) != GSI_WIFI_WIFID_FD) {
			_exit(127);
		}
		close(hi);
		execl(wifid, "darwin-wifid", (char *)NULL);
		_exit(127);
	}
	close(sv[1]);
	if (n->pid < 0) {
		close(sv[0]);
		return false;
	}
	n->fd = sv[0];
	return true;
}

/*
 * The main table of routes, where the ioctls below put theirs, is asked before any other. Of itself a kernel does so; Android's
 * netd has rules of its own instead, that end in "unreachable". The image has no netd, a phone this is tried on by hand does.
 */
static void
rule(bool on)
{
	struct {
		struct nlmsghdr h;
		struct fib_rule_hdr r;
		struct rtattr a;
		uint32_t priority;
	} m = {
		.h = { .nlmsg_len = sizeof(m), .nlmsg_type = on ? RTM_NEWRULE : RTM_DELRULE,
			.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | (on ? NLM_F_CREATE | NLM_F_EXCL : 0) },
		.r = { .family = AF_INET, .table = RT_TABLE_MAIN, .action = FR_ACT_TO_TBL },
		.a = { .rta_len = RTA_LENGTH(4), .rta_type = FRA_PRIORITY },
		.priority = 1,
	};
	struct {
		struct nlmsghdr h;
		struct nlmsgerr e;
		uint8_t more[256];
	} answer;
	const int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	const struct timeval second = { .tv_sec = 1 };

	if (s < 0) {
		return;
	}
	(void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &second, sizeof(second));
	if (send(s, &m, sizeof(m), 0) == (ssize_t)sizeof(m) && recv(s, &answer, sizeof(answer), 0) >= (ssize_t)(sizeof(answer.h) + sizeof(answer.e)) &&
	    answer.h.nlmsg_type == NLMSG_ERROR && answer.e.error != 0 && on && answer.e.error != -EEXIST) {
		say("a rule for the routes: %s\n", strerror(-answer.e.error));
	}
	close(s);
}

/* (it stops its wpa_supplicant when this end is gone; darwin-launcher starts one of its own after) */
void
net_stop(struct net *n)
{
	if (n->fd >= 0) {
		close(n->fd);
		n->fd = -1;
	}
	if (n->pid > 0) {
		int i;

		rule(false);
		for (i = 0; i < 60 && waitpid(n->pid, NULL, WNOHANG) == 0; i++) {
			usleep(100000);
		}
		if (i == 60) {
			kill(n->pid, SIGKILL);
			waitpid(n->pid, NULL, 0);
		}
		n->pid = 0;
	}
}

uint32_t
net_ask(struct net *n, uint32_t op, const void *body, uint32_t length)
{
	struct {
		struct gsi_wifi_msg m;
		uint8_t body[GSI_WIFI_BODY_MOST];
	} q;
	const size_t bytes = sizeof(q.m) + length;

	memset(&q.m, 0, sizeof(q.m));
	q.m.magic = GSI_WIFI_MAGIC;
	q.m.op = op;
	q.m.seq = ++n->seq;
	q.m.length = length;
	memcpy(q.body, body, length);
	const bool sent = n->fd >= 0 && send(n->fd, &q, bytes, MSG_NOSIGNAL) == (ssize_t)bytes;
	wipe(&q, sizeof(q));
	return sent ? n->seq : 0;
}

bool
net_message(struct net *n, struct gsi_wifi_msg *m, uint8_t body[GSI_WIFI_BODY_MOST])
{
	struct {
		struct gsi_wifi_msg m;
		uint8_t body[GSI_WIFI_BODY_MOST];
	} q;
	ssize_t got;

	if (n->fd < 0) {
		return false;
	}
	got = recv(n->fd, &q, sizeof(q), MSG_DONTWAIT);
	if (got == 0 || (got < 0 && errno != EAGAIN && errno != EINTR)) {
		say("darwin-wifid is gone\n");
		close(n->fd);
		n->fd = -1;
		n->gone = true;
		return false;
	}
	if (got < (ssize_t)sizeof(q.m) || q.m.magic != GSI_WIFI_MAGIC || q.m.length > (size_t)got - sizeof(q.m)) {
		return false;
	}
	*m = q.m;
	memset(body, 0, GSI_WIFI_BODY_MOST);
	memcpy(body, q.body, q.m.length);
	switch (m->op) {
	case GSI_WIFI_READY:
		memcpy(&n->radio, body, sizeof(n->radio));
		n->radio.name[sizeof(n->radio.name) - 1] = 0;
		n->ready = true;
		n->gone = false;
		break;
	case GSI_WIFI_GONE:
		n->gone = true;
		break;
	case GSI_WIFI_LOST:
		n->lost = true;
		break;
	}
	return true;
}

void
net_heard(struct ui *u, const struct gsi_wifi_bss *b)
{
	struct ui_network *n = NULL;

	/* (a hidden one has no name, or one of zeroes) */
	if (b->ssid_length == 0 || b->ssid_length > 32 || b->ssid[0] == 0) {
		return;
	}
	for (int i = 0; i < u->count && n == NULL; i++) {
		if (u->networks[i].ssid_length == b->ssid_length && memcmp(u->networks[i].ssid, b->ssid, b->ssid_length) == 0) {
			n = &u->networks[i];
		}
	}
	if (n == NULL) {
		if (u->count == UI_NETWORKS_MOST) {
			return;
		}
		n = &u->networks[u->count++];
		memset(n, 0, sizeof(*n));
		n->ssid_length = b->ssid_length;
		memcpy(n->ssid, b->ssid, b->ssid_length);
		n->rssi = b->rssi;
	}
	n->rssi = b->rssi > n->rssi ? b->rssi : n->rssi;
	n->secure |= (b->capability & 0x10) != 0;       /* (the privacy bit) */
}

static int
stronger(const void *a, const void *b)
{
	return ((const struct ui_network *)b)->rssi - ((const struct ui_network *)a)->rssi;
}

void
net_sort(struct ui *u)
{
	qsort(u->networks, (size_t)u->count, sizeof(u->networks[0]), stronger);
}

/* ---- the address ------------------------------------------------------------------------------------------------ */

/* KIND asked, an ANSWER to it waited for; what came instead, or 0 */
static int
exchange(int s, const struct net *n, int kind, uint32_t transaction, struct lease *l)
{
	struct sockaddr_ll all = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_IP), .sll_ifindex = n->radio.index,
		                   .sll_halen = 6, .sll_addr = { 255, 255, 255, 255, 255, 255 } };
	uint8_t packet[DHCP_MOST];
	const int length = dhcp_make(packet, kind, transaction, n->radio.address, l);
	const uint64_t until = now_s() + 4;

	if (sendto(s, packet, (size_t)length, 0, (struct sockaddr *)&all, sizeof(all)) != length) {
		say("DHCP: %s\n", strerror(errno));
		return 0;
	}
	while (now_s() < until) {
		struct pollfd p = { .fd = s, .events = POLLIN };
		struct lease got;

		if (poll(&p, 1, 500) != 1) {
			continue;
		}
		const ssize_t bytes = recv(s, packet, sizeof(packet), 0);
		const int is = bytes > 0 ? dhcp_read(packet, (int)bytes, transaction, n->radio.address, &got) : 0;

		if (is == DHCP_NAK || is == (kind == DHCP_DISCOVER ? DHCP_OFFER : DHCP_ACK)) {
			if (is != DHCP_NAK) {
				*l = got;
			}
			return is;
		}
	}
	return 0;
}

static bool
lease_get(struct net *n, struct lease *l)
{
	const int s = socket(AF_PACKET, SOCK_DGRAM | SOCK_CLOEXEC, htons(ETH_P_IP));
	struct sockaddr_ll me = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_IP), .sll_ifindex = n->radio.index };
	uint32_t transaction;
	bool ok = false;

	if (s < 0 || bind(s, (struct sockaddr *)&me, sizeof(me)) != 0) {
		say("DHCP: a packet socket: %s\n", strerror(errno));
		if (s >= 0) {
			close(s);
		}
		return false;
	}
	*l = n->lease;
	for (int i = 0; i < 5 && !ok; i++) {
		(void)getrandom(&transaction, sizeof(transaction), 0);
		/* (one had already is asked for again; refused, a new one) */
		if (l->address == 0 && exchange(s, n, DHCP_DISCOVER, transaction, l) != DHCP_OFFER) {
			memset(l, 0, sizeof(*l));
			continue;
		}
		ok = exchange(s, n, DHCP_REQUEST, transaction, l) == DHCP_ACK && l->address != 0;
		if (!ok) {
			memset(l, 0, sizeof(*l));
		}
	}
	close(s);
	return ok;
}

static struct sockaddr
inet(uint32_t address)
{
	union {
		struct sockaddr_in in;
		struct sockaddr any;
	} u = { .in = { .sin_family = AF_INET, .sin_addr.s_addr = address } };

	return u.any;
}

static bool
lease_put(const struct net *n, const struct lease *l)
{
	const int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct ifreq r;
	struct rtentry way;
	bool ok;

	rule(true);
	memset(&r, 0, sizeof(r));
	snprintf(r.ifr_name, sizeof(r.ifr_name), "%s", n->radio.name);
	r.ifr_addr = inet(l->address);
	ok = s >= 0 && ioctl(s, SIOCSIFADDR, &r) == 0;
	r.ifr_netmask = inet(l->mask != 0 ? l->mask : htonl(0xffffff00));
	ok = ok && ioctl(s, SIOCSIFNETMASK, &r) == 0;
	if (ok) {
		memset(&way, 0, sizeof(way));
		way.rt_dst = way.rt_genmask = inet(0);
		way.rt_gateway = inet(l->router != 0 ? l->router : l->server);
		way.rt_flags = RTF_UP | RTF_GATEWAY;
		way.rt_dev = r.ifr_name;
		ok = ioctl(s, SIOCADDRT, &way) == 0 || errno == EEXIST;
	}
	if (!ok) {
		say("the address: %s\n", strerror(errno));
	}
	if (s >= 0) {
		close(s);
	}
	return ok;
}

/* ---- the time --------------------------------------------------------------------------------------------------- */

/* NAME's first IPv4 address by the network's own server; 0: none */
static uint32_t
resolve(const char *name, uint32_t server)
{
	uint8_t q[512] = { 0x44, 0x57, 1, 0, 0, 1 }, *p = q + 12;
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = server };
	struct timeval wait = { .tv_sec = 3 };
	const int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	uint32_t found = 0;
	ssize_t n = 0;

	for (const char *from = name; *from != 0;) {
		const size_t part = strcspn(from, ".");

		*p++ = (uint8_t)part;
		memcpy(p, from, part);
		p += part;
		from += part + (from[part] == '.');
	}
	*p++ = 0, *p++ = 0, *p++ = 1, *p++ = 0, *p++ = 1;
	if (s < 0) {
		return 0;
	}
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
	if (connect(s, (struct sockaddr *)&to, sizeof(to)) == 0 && send(s, q, (size_t)(p - q), 0) == p - q) {
		n = recv(s, q, sizeof(q), 0);
	}
	close(s);
	/* (the answers, after the question this sent: names end in a zero or a pointer) */
	for (ssize_t at = p - q; at + 12 <= n;) {
		while (at < n && q[at] != 0 && q[at] < 0xc0) {
			at += q[at] + 1;
		}
		at += at < n && q[at] >= 0xc0 ? 2 : 1;
		if (at + 10 > n) {
			break;
		}
		const int type = q[at] << 8 | q[at + 1], length = q[at + 8] << 8 | q[at + 9];

		at += 10;
		if (type == 1 && length == 4 && at + 4 <= n) {
			memcpy(&found, q + at, 4);
			break;
		}
		at += length;
	}
	return found;
}

static bool
clock_set(const struct net *n)
{
	const time_t built = BUILT;     /* (seconds: before it, no clock is right) */
	bool asked = false;

	if (time(NULL) >= built) {
		return true;
	}
	for (int i = 0; i < 6; i++) {
		uint8_t q[48] = { 0x23 };       /* (version 4, a client) */
		struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(123) };
		struct timeval wait = { .tv_sec = 2 };
		const int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		const uint32_t dns = n->lease.dns[i % 3] != 0 ? n->lease.dns[i % 3] : n->lease.dns[0];

		if (s < 0) {
			return false;
		}
		to.sin_addr.s_addr = resolve("time.apple.com", dns);
		setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
		if (to.sin_addr.s_addr != 0 && connect(s, (struct sockaddr *)&to, sizeof(to)) == 0 &&
		    send(s, q, sizeof(q), 0) == sizeof(q) && recv(s, q, sizeof(q), 0) == sizeof(q) && (q[0] & 7) == 4 && q[1] != 0) {
			const uint32_t since_1900 = (uint32_t)q[40] << 24 | (uint32_t)q[41] << 16 | (uint32_t)q[42] << 8 | q[43];
			const struct timeval now = { .tv_sec = (time_t)(uint32_t)(since_1900 - 2208988800u) };

			asked = now.tv_sec >= built && settimeofday(&now, NULL) == 0;
			say("the clock was not set: %s\n", asked ? "set by time.apple.com" : strerror(errno));
		}
		close(s);
		if (asked) {
			return true;
		}
	}
	return false;
}

bool
net_address(struct net *n, char *why, size_t room)
{
	struct lease l;

	if (!lease_get(n, &l)) {
		snprintf(why, room, "The network gave the phone no address (DHCP).");
		return false;
	}
	if (l.dns[0] == 0) {
		l.dns[0] = l.router;
	}
	if ((l.address != n->lease.address || l.mask != n->lease.mask || l.router != n->lease.router) && !lease_put(n, &l)) {
		snprintf(why, room, "The phone did not take the address the network gave it.");
		return false;
	}
	n->lease = l;
	n->renew = now_s() + (l.seconds < 120 ? 60 : l.seconds > 86400 ? 43200 : l.seconds / 2);
	if (!clock_set(n)) {
		snprintf(why, room, "The phone's clock is not set, and time.apple.com does not answer: is the network on the internet?");
		return false;
	}
	return true;
}

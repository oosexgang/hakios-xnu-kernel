/*
 * darwin-wifid: the country whose rules the radio keeps to, read off nl80211 and asked for.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "wifid.h"

/* ---- the radio's regulatory country, as Linux has it ------------------------------------------------------------ */

static void
nl_put(char *at, unsigned *used, uint16_t type, const void *data, uint16_t length)
{
	struct nlattr *a = (struct nlattr *)(void *)(at + *used);

	a->nla_type = type;
	a->nla_len = (uint16_t)(NLA_HDRLEN + length);
	memcpy(at + *used + NLA_HDRLEN, data, length);
	*used += NLA_ALIGN(a->nla_len);
}

/* One generic netlink request and the first message of its answer: its attributes' start and length, or -1 */
static int
nl_ask(int fd, uint16_t family, uint8_t command, const char *attributes, unsigned length, char *reply, size_t room,
    char **first)
{
	struct {
		struct nlmsghdr n;
		struct genlmsghdr g;
		char attributes[64];
	} q;
	struct nlmsghdr *n = (struct nlmsghdr *)(void *)reply;
	ssize_t got;

	memset(&q, 0, sizeof(q));
	q.n.nlmsg_len = (uint32_t)(NLMSG_LENGTH(GENL_HDRLEN) + length);
	q.n.nlmsg_type = family;
	q.n.nlmsg_flags = NLM_F_REQUEST;
	q.n.nlmsg_seq = 1;
	q.g.cmd = command;
	q.g.version = 1;
	memcpy(q.attributes, attributes, length);
	if (send(fd, &q, q.n.nlmsg_len, 0) < 0 || (got = recv(fd, reply, room, 0)) < (ssize_t)NLMSG_LENGTH(GENL_HDRLEN) ||
	    !NLMSG_OK(n, (unsigned)got) || n->nlmsg_type == NLMSG_ERROR) {
		return -1;
	}
	*first = (char *)NLMSG_DATA(n) + GENL_HDRLEN;
	return (int)(n->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN));
}

static const struct nlattr *
nl_find(const char *at, int length, uint16_t type)
{
	while (length >= NLA_HDRLEN) {
		const struct nlattr *a = (const struct nlattr *)(const void *)at;

		if (a->nla_len < NLA_HDRLEN || a->nla_len > length) {
			break;
		}
		if ((a->nla_type & NLA_TYPE_MASK) == type) {
			return a;
		}
		at += NLA_ALIGN(a->nla_len);
		length -= NLA_ALIGN(a->nla_len);
	}
	return NULL;
}

/*
 * The country whose rules the radio keeps to: nl80211's GET_REG asked of the radio's own wiphy, which a radio with rules
 * of its own (the Snapdragons' is "self-managed") keeps apart from the world's "00" that Linux has otherwise -- as
 * `iw reg get` shows it. Android's Wi-Fi sets it from the cell network and where the phone is; the radio keeps it until
 * it is set again. Two capitals, or false (no wiphy, no rules of its own, or the world's).
 */
bool
radio_country(char out[2])
{
	char path[96], text[16], reply[4096], attributes[32], *first;
	unsigned used = 0;
	uint32_t phy;
	uint16_t family;
	const struct nlattr *a;
	struct timeval wait = { .tv_sec = 2 };
	int fd, length;
	bool found = false;
	FILE *f;

	snprintf(path, sizeof(path), "/sys/class/net/%s/phy80211/index", ifname);
	if ((f = fopen(path, "re")) == NULL) {
		return false;
	}
	if (fgets(text, sizeof(text), f) == NULL) {
		fclose(f);
		return false;
	}
	fclose(f);
	phy = (uint32_t)strtoul(text, NULL, 10);
	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC)) < 0) {
		return false;
	}
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
	nl_put(attributes, &used, CTRL_ATTR_FAMILY_NAME, "nl80211", sizeof("nl80211"));
	length = nl_ask(fd, GENL_ID_CTRL, CTRL_CMD_GETFAMILY, attributes, used, reply, sizeof(reply), &first);
	if (length > 0 && (a = nl_find(first, length, CTRL_ATTR_FAMILY_ID)) != NULL) {
		memcpy(&family, (const char *)a + NLA_HDRLEN, sizeof(family));
		used = 0;
		nl_put(attributes, &used, NL80211_ATTR_WIPHY, &phy, sizeof(phy));
		length = nl_ask(fd, family, NL80211_CMD_GET_REG, attributes, used, reply, sizeof(reply), &first);
		if (length > 0 && (a = nl_find(first, length, NL80211_ATTR_REG_ALPHA2)) != NULL && a->nla_len >= NLA_HDRLEN + 2) {
			const char *code = (const char *)a + NLA_HDRLEN;

			if (isupper((unsigned char)code[0]) && isupper((unsigned char)code[1])) {
				out[0] = code[0];
				out[1] = code[1];
				found = true;
			}
		}
	}
	close(fd);
	return found;
}

/*
 * The country Darwin's locale settled on, for the radio (GSI_WIFI_COUNTRY): asked of the radio's driver as Android's Wi-Fi asks
 * it (the wpa_supplicant's DRIVER COUNTRY, which the Snapdragons' and Broadcom's drivers take; else nl80211's request
 * of the world's rules, SET country), then the radio's country read back until it is the one asked for, a second at most.
 * The answer's body: what the radio keeps to now.
 */
void
do_country(uint32_t seq, int32_t asked)
{
	char code[3] = { (char)(asked >> 8 & 0xff), (char)(asked & 0xff), 0 }, command[32], now[2] = { 0, 0 };
	int error = GSI_WIFI_E_IO;

	if (!isupper((unsigned char)code[0]) || !isupper((unsigned char)code[1])) {
		tell(GSI_WIFI_DONE, seq, GSI_WIFI_E_INVALID, NULL, 0);
		return;
	}
	if (radio_country(now) && memcmp(now, code, 2) == 0) {
		tell(GSI_WIFI_DONE, seq, GSI_WIFI_E_OK, now, sizeof(now));
		return;
	}
	snprintf(command, sizeof(command), "DRIVER COUNTRY %s", code);
	if (!control_ok(command)) {
		snprintf(command, sizeof(command), "SET country %s", code);
		(void)control_ok(command);
	}
	for (int i = 0; i < 10; i++) {
		if (radio_country(now) && memcmp(now, code, 2) == 0) {
			error = GSI_WIFI_E_OK;
			break;
		}
		usleep(100 * 1000);
	}
	say("the country asked for: %s; the radio keeps to %c%c\n", error == GSI_WIFI_E_OK ? "taken" : "NOT taken",
	    now[0] != 0 ? now[0] : '?', now[1] != 0 ? now[1] : '?');
	tell(GSI_WIFI_DONE, seq, error, now[0] != 0 ? now : NULL, now[0] != 0 ? sizeof(now) : 0);
}

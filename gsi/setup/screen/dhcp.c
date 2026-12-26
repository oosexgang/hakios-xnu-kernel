/*
 * darwin-installer's DHCP: the packets (dhcp.h).
 */
#include <string.h>

#include "dhcp.h"

#define UDP     20                      /* where the UDP header is, after an IPv4 header without options */
#define BOOTP   (UDP + 8)
#define OPTIONS (BOOTP + 240)
#define FIXED   300                     /* (some servers do not answer a message shorter than BOOTP's) */

static const uint8_t cookie[4] = { 99, 130, 83, 99 };

static uint16_t
sum(const uint8_t *p, int n)
{
	uint32_t s = 0;

	for (int i = 0; i < n; i++) {
		s += (uint32_t)p[i] << (i & 1 ? 0 : 8);
	}
	while (s >> 16) {
		s = (s & 0xffff) + (s >> 16);
	}
	return (uint16_t)~s;
}

static void
put16(uint8_t *p, unsigned v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static unsigned
get16(const uint8_t *p)
{
	return (unsigned)p[0] << 8 | p[1];
}

int
dhcp_make(uint8_t *packet, int kind, uint32_t transaction, const uint8_t mac[6], const struct lease *l)
{
	uint8_t *b = packet + BOOTP, *o = packet + OPTIONS;
	int length;

	memset(packet, 0, BOOTP + FIXED);
	b[0] = 1;                       /* a request, over Ethernet */
	b[1] = 1;
	b[2] = 6;
	memcpy(b + 4, &transaction, 4);
	b[10] = 0x80;                   /* (answered to everybody: this interface has no address yet) */
	memcpy(b + 28, mac, 6);
	memcpy(b + 236, cookie, 4);
	*o++ = 53, *o++ = 1, *o++ = (uint8_t)kind;
	*o++ = 61, *o++ = 7, *o++ = 1;
	memcpy(o, mac, 6);
	o += 6;
	if (kind == DHCP_REQUEST) {
		*o++ = 50, *o++ = 4;
		memcpy(o, &l->address, 4);
		o += 4;
		*o++ = 54, *o++ = 4;
		memcpy(o, &l->server, 4);
		o += 4;
	}
	*o++ = 55, *o++ = 4, *o++ = 1, *o++ = 3, *o++ = 6, *o++ = 51;
	*o++ = 255;
	length = (int)(o - packet);
	length = length < BOOTP + FIXED ? BOOTP + FIXED : length;

	packet[0] = 0x45;
	put16(packet + 2, (unsigned)length);
	packet[8] = 64;
	packet[9] = 17;
	memset(packet + 16, 0xff, 4);
	put16(packet + 10, sum(packet, UDP));
	put16(packet + UDP, 68);
	put16(packet + UDP + 2, 67);
	put16(packet + UDP + 4, (unsigned)(length - UDP));      /* (no checksum: IPv4 lets UDP go without) */
	return length;
}

int
dhcp_read(const uint8_t *p, int n, uint32_t transaction, const uint8_t mac[6], struct lease *l)
{
	const int header = n >= 20 ? (p[0] & 15) * 4 : 0;
	const uint8_t *u, *b;
	int left, kind = 0;

	if (n < 20 || p[0] >> 4 != 4 || header < 20 || p[9] != 17 || (get16(p + 6) & 0x3fff) != 0 ||
	    (int)get16(p + 2) > n || (int)get16(p + 2) < header + 8 + 240 || sum(p, header) != 0) {
		return 0;
	}
	u = p + header;
	b = u + 8;
	left = (int)get16(u + 4) - 8 - 240;
	if (get16(u) != 67 || get16(u + 2) != 68 || left < 0 || header + 8 + 240 + left > (int)get16(p + 2) || b[0] != 2 ||
	    memcmp(b + 4, &transaction, 4) != 0 || memcmp(b + 28, mac, 6) != 0 || memcmp(b + 236, cookie, 4) != 0) {
		return 0;
	}
	memset(l, 0, sizeof(*l));
	memcpy(&l->address, b + 16, 4);
	for (const uint8_t *o = b + 240, *end = o + left; o < end && *o != 255;) {
		if (*o == 0) {
			o++;
			continue;
		}
		if (end - o < 2 || end - o - 2 < o[1]) {
			return 0;
		}
		const int length = o[1];
		const uint8_t *v = o + 2;

		if (*o == 53 && length == 1) {
			kind = v[0];
		} else if (*o == 1 && length == 4) {
			memcpy(&l->mask, v, 4);
		} else if (*o == 3 && length >= 4) {
			memcpy(&l->router, v, 4);
		} else if (*o == 54 && length == 4) {
			memcpy(&l->server, v, 4);
		} else if (*o == 51 && length == 4) {
			l->seconds = (uint32_t)get16(v) << 16 | get16(v + 2);
		} else if (*o == 6) {
			memcpy(l->dns, v, (size_t)(length > 12 ? 12 : length & ~3));
		}
		o = v + length;
	}
	return kind;
}

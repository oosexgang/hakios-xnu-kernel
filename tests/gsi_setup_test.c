/*
 * darwin-installer's parts that need no phone (gsi/setup/screen): its DHCP against packets made here, damaged ones among them, and
 * its screens -- each drawn at the sizes of three panels and of odd ones, what is written on them inside the picture, a key
 * for every character a passphrase may have, and each found where it is drawn.
 *
 *   cc -std=gnu11 -Igsi/setup/screen -o t tests/gsi_setup_test.c -lm && ./t
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../gsi/setup/screen/dhcp.c"
#include "../gsi/setup/screen/ui.c"

static int failed, checks;
#define CHECK(ok) do { checks++; if (!(ok)) { failed++; printf("%s:%d: %s\n", __FILE__, __LINE__, #ok); } } while (0)

static const uint8_t mac[6] = { 2, 1, 2, 3, 4, 5 };
#define TRANSACTION 0x12345678u

/* a server's answer: KIND, with OPTIONS after it */
static int
answer(uint8_t *p, int kind, const uint8_t *options, int n)
{
	const uint8_t yours[4] = { 192, 168, 1, 77 };
	const uint32_t t = TRANSACTION;
	const int length = OPTIONS + 3 + n + 1;

	memset(p, 0, DHCP_MOST);
	p[0] = 0x45;
	put16(p + 2, (unsigned)length);
	p[8] = 64;
	p[9] = 17;
	put16(p + 10, sum(p, 20));
	put16(p + 20, 67);
	put16(p + 22, 68);
	put16(p + 24, (unsigned)(length - 20));
	p[BOOTP] = 2;
	memcpy(p + BOOTP + 4, &t, 4);
	memcpy(p + BOOTP + 16, yours, 4);
	memcpy(p + BOOTP + 28, mac, 6);
	memcpy(p + BOOTP + 236, cookie, 4);
	p[OPTIONS] = 53;
	p[OPTIONS + 1] = 1;
	p[OPTIONS + 2] = (uint8_t)kind;
	memcpy(p + OPTIONS + 3, options, (size_t)n);
	p[length - 1] = 255;
	return length;
}

static void
dhcp(void)
{
	static const uint8_t options[] = { 1, 4, 255, 255, 255, 0, 3, 8, 192, 168, 1, 1, 192, 168, 1, 2, 0, 0, 54, 4, 192, 168, 1, 3,
		                           51, 4, 0, 1, 0x51, 0x80, 6, 16, 1, 1, 1, 1, 8, 8, 8, 8, 9, 9, 9, 9, 4, 4, 4, 4, 15, 3, 'l', 'a', 'n' };
	uint8_t p[DHCP_MOST], q[DHCP_MOST];
	struct lease l = { 0 }, m;
	int n = dhcp_make(p, DHCP_DISCOVER, TRANSACTION, mac, &l);

	CHECK(n == 20 + 8 + 300 && sum(p, 20) == 0 && get16(p + 2) == (unsigned)n && get16(p + 24) == (unsigned)n - 20);
	CHECK(p[16] == 255 && get16(p + 20) == 68 && get16(p + 22) == 67 && p[OPTIONS + 2] == DHCP_DISCOVER);
	/* (one's own question, heard back, is no answer) */
	CHECK(dhcp_read(p, n, TRANSACTION, mac, &m) == 0);

	n = answer(p, DHCP_OFFER, options, sizeof(options));
	CHECK(dhcp_read(p, n, TRANSACTION, mac, &m) == DHCP_OFFER);
	CHECK(memcmp(&m.address, "\xc0\xa8\x01\x4d", 4) == 0 && memcmp(&m.mask, "\xff\xff\xff\0", 4) == 0);
	CHECK(memcmp(&m.router, "\xc0\xa8\x01\x01", 4) == 0 && memcmp(&m.server, "\xc0\xa8\x01\x03", 4) == 0);
	CHECK(m.seconds == 86400 && memcmp(m.dns, "\1\1\1\1\x8\x8\x8\x8\x9\x9\x9\x9", 12) == 0);
	CHECK(dhcp_read(p, n, TRANSACTION + 1, mac, &m) == 0);
	CHECK(dhcp_read(p, n, TRANSACTION, (const uint8_t[6]){ 2, 1, 2, 3, 4, 6 }, &m) == 0);
	/* (padding after the packet, as Ethernet gives a short one) */
	CHECK(dhcp_read(p, n + 20, TRANSACTION, mac, &m) == DHCP_OFFER);

	CHECK(dhcp_read(p, n, TRANSACTION, mac, &m) == DHCP_OFFER);
	n = dhcp_make(q, DHCP_REQUEST, TRANSACTION, mac, &m);
	CHECK(q[OPTIONS + 2] == DHCP_REQUEST);
	CHECK(memcmp(q + OPTIONS + 12, "\x32\4\xc0\xa8\x01\x4d\x36\4\xc0\xa8\x01\x03", 12) == 0);
	CHECK(n == 20 + 8 + 300);

	/* cut anywhere, and any byte another: refused or read, never past its end (the copy ends where the packet does) */
	n = answer(p, DHCP_ACK, options, sizeof(options));
	for (int cut = 0; cut < n; cut++) {
		uint8_t *c = malloc((size_t)cut + 1);

		memcpy(c, p, (size_t)cut);
		CHECK(dhcp_read(c, cut, TRANSACTION, mac, &m) == 0);
		free(c);
	}
	for (int at = 0; at < n; at++) {
		for (int v = 0; v < 256; v += 5) {
			uint8_t *c = malloc((size_t)n);

			memcpy(c, p, (size_t)n);
			c[at] = (uint8_t)v;
			if (at < 20) {
				put16(c + 10, 0);
				put16(c + 10, sum(c, 20));
			}
			(void)dhcp_read(c, n, TRANSACTION, mac, &m);
			free(c);
		}
	}
}

/* something is drawn, and nothing at the picture's sides: what is written there would be cut */
static void
drawn(struct ui *u)
{
	long lit = 0, side = 0;

	ui_draw(u);
	for (int y = 0; y < u->h; y++) {
		for (int x = 0; x < u->w; x++) {
			const uint32_t p = u->px[y * u->w + x];

			lit += p != 0;
			side += (x == 0 || x == u->w - 1) && (p & 0xff) > 0x18;        /* (darker: the keys' ground) */
		}
	}
	CHECK(lit > u->w && side == 0);
	for (int i = 0; i < u->nspots; i++) {
		const int x = (u->spots[i].x0 + u->spots[i].x1) / 2, y = (u->spots[i].y0 + u->spots[i].y1) / 2;

		CHECK(x >= 0 && x < u->w && y >= 0 && y < u->h && ui_at(u, x, y) == u->spots[i].what);
	}
}

static int
has(const struct ui *u, int what)
{
	for (int i = 0; i < u->nspots; i++) {
		if (u->spots[i].what == what) {
			return 1;
		}
	}
	return 0;
}

static void
screens(int w, int h)
{
	struct ui u = { .w = w, .h = h, .load = 10.4, .room = 13.9 };
	char seen[128] = "";

	u.px = malloc((size_t)w * (size_t)h * 4);
	strcpy(u.name, "iOS 27.2 (24B119)");
	strcpy(u.title, "Joining the Network");
	drawn(&u);
	CHECK(has(&u, UI_NEXT) && has(&u, UI_OFF));
	u.screen = UI_NETWORKS;
	drawn(&u);
	CHECK(!has(&u, UI_DOWN));
	for (u.count = 0; u.count < UI_NETWORKS_MOST; u.count++) {
		struct ui_network *n = &u.networks[u.count];

		n->ssid_length = (uint8_t)(1 + u.count % 32);
		memset(n->ssid, u.count % 3 == 0 ? 'W' : u.count % 3 == 1 ? 0xd0 : 'i', n->ssid_length);
		n->rssi = (int16_t)(-40 - u.count);
		n->secure = u.count & 1;
	}
	drawn(&u);
	CHECK(has(&u, UI_NETWORK) && has(&u, UI_DOWN) && !has(&u, UI_UP));
	u.first = UI_NETWORKS_MOST - 1;
	drawn(&u);
	CHECK(has(&u, UI_NETWORK + UI_NETWORKS_MOST - 1) && !has(&u, UI_DOWN) && has(&u, UI_UP));

	u.screen = UI_PASSWORD;
	u.chosen = 31;
	memset(u.password, 'W', 7);
	drawn(&u);
	CHECK(!has(&u, UI_JOIN));
	memset(u.password, 'W', 63);
	for (int i = 0; i < 6; i++) {
		u.show = i & 1;
		u.shift = i == 1;
		u.symbols = i / 2;
		drawn(&u);
		CHECK(has(&u, UI_JOIN) && has(&u, UI_BACK) && has(&u, UI_DELETE) && has(&u, UI_SHIFT) && has(&u, UI_SYMBOLS));
		for (int c = ' '; c <= '~'; c++) {
			seen[c] |= (char)has(&u, UI_KEY + c);
		}
	}
	for (int c = ' '; c <= '~'; c++) {
		CHECK(seen[c]);
	}
	u.screen = UI_WORK;
	for (int i = 0; i <= 10; i++) {
		u.done = i / 10.;
		drawn(&u);
	}
	u.screen = UI_ERROR;
	memset(u.text, 'W', sizeof(u.text) - 1);        /* (one word wider than the panel) */
	drawn(&u);
	CHECK(has(&u, UI_RETRY));
	free(u.px);
}

int
main(void)
{
	static const int sizes[][2] = { { 1080, 2400 }, { 720, 1600 }, { 1600, 2560 }, { 2560, 1600 }, { 540, 960 }, { 1440, 3200 } };

	dhcp();
	for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		screens(sizes[i][0], sizes[i][1]);
	}
	printf("gsi_setup_test: %d checks, %d failed\n", checks, failed);
	return failed != 0;
}

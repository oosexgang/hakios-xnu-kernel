/*
 * darwin-installer's parts that need no phone (gsi/setup/screen): its DHCP against packets made here, damaged ones among them, and
 * its screens -- each drawn at the sizes of three panels and of odd ones, what is written on them inside the picture, a key
 * for every character a passphrase may have, and each found where it is drawn; and what is read of a phone, from files made here.
 *
 *   cc -std=gnu11 -Igsi/setup/screen -o t tests/gsi_setup_test.c -lm && ./t DIR
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../gsi/setup/screen/dhcp.c"
#include "../gsi/setup/screen/ui.c"
#include "../gsi/setup/screen/phone.c"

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

/* the menus, in every language, with values as wide as they come */
static void
menus(struct ui *u)
{
	for (uint8_t l = 0; l < UI_LANG_COUNT; l++) {
		u->lang = l;
		for (int full = 0; full < 2; full++) {
			for (int i = 0; i < UI_PHONE_COUNT; i++) {
				memset(u->phone[i].value, full ? 'W' : 0, sizeof(u->phone[i].value) - 1);
			}
			u->had_gb = full ? 14.6 : 0;
			u->battery = full ? 7 : -1;
			u->screen = UI_WELCOME;
			drawn(u);
			u->screen = UI_PHONE;
			drawn(u);
			CHECK(has(u, UI_BACK));
			u->screen = UI_POWER;
			drawn(u);
			CHECK(has(u, UI_BACK) && has(u, UI_RESTART) && has(u, UI_OFF) && has(u, UI_ERASE_PICK) == full);
			u->screen = UI_ERASE;
			drawn(u);
			CHECK(has(u, UI_BACK) && has(u, UI_ERASE_DO));
		}
	}
	u->lang = UI_LANG_EN;
	u->screen = UI_WELCOME;
}

static void
put(const char *root, const char *path, const char *text)
{
	char name[512];

	snprintf(name, sizeof(name), "%s%s", root, path);
	for (char *p = name + strlen(root); (p = strchr(p, '/')) != NULL; p++) {
		*p = 0;
		(void)mkdir(name, 0755);
		*p = '/';
	}
	FILE *const f = fopen(name, "w");
	CHECK(f != NULL && fputs(text, f) >= 0 && fclose(f) == 0);
}

/* two phones as they say what they are, and one that says nothing */
static void
phones(const char *dir)
{
	static const struct { const char *said, *name; } gpus[] = {
		{ "Adreno642Lv1", "Adreno 642L" }, { "Adreno660v2", "Adreno 660" }, { "Adreno (TM) 730", "Adreno 730" }, { "adreno", "Adreno" },
		{ "Mali-G57 2 cores r0p1 0x9093", "Mali-G57" }, { "powervr", "powervr" },
	};
	struct ui u = { .w = 1080, .h = 2400, .lang = UI_LANG_EN };
	char root[256], s[48];

	for (unsigned i = 0; i < sizeof(gpus) / sizeof(gpus[0]); i++) {
		phone_gpu_name(gpus[i].said, s, sizeof(s));
		CHECK(strcmp(s, gpus[i].name) == 0);
	}
	CHECK(phone_memory_gb(7576340) == 8 && phone_memory_gb(1900000) == 2 && phone_memory_gb(11400000) == 12);

	snprintf(root, sizeof(root), "%s/phone-none", dir);
	phone_read(&u, root);
	CHECK(u.battery == -1 && u.phone[UI_PHONE_MODEL].value[0] == 0 && u.phone[UI_PHONE_GPU].value[0] == 0 &&
	    u.phone[UI_PHONE_BATTERY].value[0] == 0 && strcmp(u.phone[UI_PHONE_SCREEN].value, "1080 × 2400") == 0);

	snprintf(root, sizeof(root), "%s/phone-one", dir);
	put(root, "/prop/ro.product.vendor.marketname", "POCO X5 Pro 5G\n");
	put(root, "/prop/ro.product.vendor.brand", "poco\n");
	put(root, "/prop/ro.soc.manufacturer", "QTI\n");
	put(root, "/prop/ro.soc.model", "SM7325\n");
	put(root, "/sys/class/kgsl/kgsl-3d0/gpu_model", "Adreno642Lv1\n");
	put(root, "/proc/meminfo", "MemTotal:        7576340 kB\nMemFree: 1 kB\n");
	put(root, "/sys/class/power_supply/pen/type", "Battery\n");
	put(root, "/sys/class/power_supply/pen/scope", "Device\n");
	put(root, "/sys/class/power_supply/pen/capacity", "3\n");
	put(root, "/sys/class/power_supply/usb/type", "USB\n");
	put(root, "/sys/class/power_supply/battery/type", "Battery\n");
	put(root, "/sys/class/power_supply/battery/capacity", "82\n");
	put(root, "/sys/class/power_supply/battery/status", "Discharging\n");
	phone_read(&u, root);
	CHECK(strcmp(u.phone[UI_PHONE_MODEL].value, "POCO X5 Pro 5G") == 0);
	CHECK(strcmp(u.phone[UI_PHONE_CHIP].value, "Qualcomm SM7325") == 0);
	CHECK(strcmp(u.phone[UI_PHONE_GPU].value, "Adreno 642L") == 0);
	CHECK(strcmp(u.phone[UI_PHONE_MEMORY].value, "8 GB") == 0);
	CHECK(u.battery == 82 && !u.charging && u.phone[UI_PHONE_BATTERY].state == UI_PLAIN);
	put(root, "/sys/class/power_supply/battery/status", "Charging\n");
	put(root, "/sys/class/power_supply/battery/capacity", "9\n");
	phone_battery(&u, root);
	CHECK(u.battery == 9 && u.charging && u.phone[UI_PHONE_BATTERY].state == UI_GOOD);

	snprintf(root, sizeof(root), "%s/phone-two", dir);
	put(root, "/prop/ro.product.vendor.model", "M2006C3LG\n");
	put(root, "/prop/ro.product.vendor.brand", "Redmi\n");
	put(root, "/prop/ro.board.platform", "mt6765\n");
	put(root, "/prop/ro.hardware.egl", "powervr\n");
	phone_read(&u, root);
	CHECK(strcmp(u.phone[UI_PHONE_MODEL].value, "Redmi M2006C3LG") == 0 && strcmp(u.phone[UI_PHONE_CHIP].value, "mt6765") == 0);
}

static void
screens(int w, int h)
{
	struct ui u = { .w = w, .h = h, .load = 10.4, .room = 13.9 };
	char seen[128] = "", seen_network[UI_NETWORKS_MOST] = "";

	u.px = malloc((size_t)w * (size_t)h * 4);
	u.free_gb = 38.4;
	strcpy(u.name, "iOS 27.2 (24B119)");
	strcpy(u.title, "Joining the Network");
	drawn(&u);
	CHECK(has(&u, UI_NEXT) && has(&u, UI_LANG_PICK) && has(&u, UI_PHONE_PICK) && has(&u, UI_POWER_PICK) && !has(&u, UI_OFF));
	menus(&u);
	u.screen = UI_LANGUAGE;
	for (uint8_t l = 0; l < UI_LANG_COUNT; l++) {
		u.lang = l;
		drawn(&u);
		CHECK(has(&u, UI_NEXT) && has(&u, UI_BACK) && has(&u, UI_LANG_OPT) && has(&u, UI_LANG_OPT + 1) && has(&u, UI_LANG_OPT + 2));
	}
	u.lang = UI_LANG_RU;
	u.screen = UI_WELCOME;
	drawn(&u);
	CHECK(has(&u, UI_NEXT) && has(&u, UI_LANG_PICK));
	u.lang = UI_LANG_UK;
	u.ipsw_ready = 1;
	drawn(&u);
	CHECK(has(&u, UI_NEXT));
	u.lang = UI_LANG_EN;
	u.ipsw_ready = 0;
	u.screen = UI_NETWORKS;
	drawn(&u);
	CHECK(!ui_drag(&u, 0, -500) && has(&u, UI_BACK) && has(&u, UI_SCAN));
	for (u.count = 0; u.count < UI_NETWORKS_MOST; u.count++) {
		struct ui_network *n = &u.networks[u.count];

		n->ssid_length = (uint8_t)(1 + u.count % 32);
		memset(n->ssid, u.count % 3 == 0 ? 'W' : u.count % 3 == 1 ? 0xd0 : 'i', n->ssid_length);
		n->rssi = (int16_t)(-40 - u.count);
		n->secure = u.count & 1;
	}
	drawn(&u);
	CHECK(has(&u, UI_NETWORK) && !has(&u, UI_NETWORK + UI_NETWORKS_MOST - 1));
	/* (moved by a finger: no further than its ends, every network reached on the way) */
	CHECK(!ui_drag(&u, 0, 300));
	for (int moved = 0, step = h / 4; moved < UI_NETWORKS_MOST * h; moved += step) {
		for (int i = 0; i < UI_NETWORKS_MOST; i++) {
			seen_network[i] |= (char)has(&u, UI_NETWORK + i);
		}
		if (!ui_drag(&u, u.scroll, -step)) {
			break;
		}
		drawn(&u);
		CHECK(has(&u, UI_BACK) && has(&u, UI_SCAN));
	}
	for (int i = 0; i < UI_NETWORKS_MOST; i++) {
		CHECK(seen_network[i]);
	}
	CHECK(has(&u, UI_NETWORK + UI_NETWORKS_MOST - 1) && !has(&u, UI_NETWORK));
	CHECK(ui_drag(&u, 0, 0) && u.scroll == 0);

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
		u.step = i / 5;
		drawn(&u);
		CHECK(has(&u, UI_STOP));
	}
	u.screen = UI_ERROR;
	memset(u.text, 'W', sizeof(u.text) - 1);        /* (one word wider than the panel) */
	drawn(&u);
	CHECK(has(&u, UI_RETRY) && has(&u, UI_WIFI_PICK) && has(&u, UI_PHONE_PICK) && has(&u, UI_POWER_PICK));
	free(u.px);
}

int
main(int argc, char **argv)
{
	static const int sizes[][2] = { { 1080, 2400 }, { 720, 1600 }, { 1600, 2560 }, { 2560, 1600 }, { 540, 960 }, { 1440, 3200 } };

	dhcp();
	if (argc > 1) {
		phones(argv[1]);
	}
	for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		screens(sizes[i][0], sizes[i][1]);
	}
	printf("gsi_setup_test: %d checks, %d failed\n", checks, failed);
	return failed != 0;
}

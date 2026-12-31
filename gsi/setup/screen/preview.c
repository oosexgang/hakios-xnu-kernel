/*
 * darwin-installer's screens as pictures (binary PPM), to be looked at where there is no phone, and what a finger finds on them:
 *
 *   cc -o preview preview.c ui.c -lm && ./preview DIR [WIDTH HEIGHT]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui.h"

static void
picture(struct ui *u, const char *dir, const char *name)
{
	char path[1024];
	FILE *f;

	ui_draw(u);
	snprintf(path, sizeof(path), "%s/%s.ppm", dir, name);
	if ((f = fopen(path, "wb")) == NULL) {
		perror(path);
		exit(1);
	}
	fprintf(f, "P6 %d %d 255\n", u->w, u->h);
	for (int i = 0; i < u->w * u->h; i++) {
		const unsigned char rgb[3] = { (unsigned char)(u->px[i] >> 16), (unsigned char)(u->px[i] >> 8), (unsigned char)u->px[i] };

		fwrite(rgb, 3, 1, f);
	}
	fclose(f);
}

/* every character of a passphrase can be typed, and no key is under another */
static int
keys(struct ui *u)
{
	char seen[128] = "";
	int bad = 0;

	u->screen = UI_PASSWORD;
	for (int layout = 0; layout < 4; layout++) {
		u->shift = layout == 1;
		u->symbols = layout < 2 ? 0 : layout - 1;
		ui_draw(u);
		for (int i = 0; i < u->nspots; i++) {
			const int x = (u->spots[i].x0 + u->spots[i].x1) / 2, y = (u->spots[i].y0 + u->spots[i].y1) / 2;

			if (ui_at(u, x, y) != u->spots[i].what || x < 0 || x >= u->w || y < 0 || y >= u->h) {
				printf("layout %d: spot %d (%#x) is not found where it is\n", layout, i, (unsigned)u->spots[i].what);
				bad = 1;
			}
			if (u->spots[i].what >= UI_KEY) {
				seen[u->spots[i].what - UI_KEY] = 1;
			}
		}
	}
	for (int c = ' '; c <= '~'; c++) {
		if (!seen[c]) {
			printf("no key for '%c'\n", c);
			bad = 1;
		}
	}
	return bad;
}

int
main(int argc, char **argv)
{
	struct ui u = { .w = argc > 3 ? atoi(argv[2]) : 1080, .h = argc > 3 ? atoi(argv[3]) : 2400, .load = 10.4, .room = 14.2 };
	static const struct { const char *name; int rssi, secure; } some[] = {
		{ "Home", -48, 1 }, { "Home 5 GHz", -58, 1 }, { "Cafe", -66, 0 }, { "a name as long as names may be..", -75, 1 },
		{ "Office", -80, 1 },
	};

	if (argc < 2) {
		return 2;
	}
	u.px = malloc((size_t)u.w * (size_t)u.h * 4);
	u.free_gb = 38.4;
	strcpy(u.name, "iOS 27.2 (24B119)");
	u.battery = 82;
	strcpy(u.phone[UI_PHONE_MODEL].value, "Xiaomi POCO X5 Pro 5G");
	strcpy(u.phone[UI_PHONE_CHIP].value, "Qualcomm SM7325");
	strcpy(u.phone[UI_PHONE_GPU].value, "Adreno 642L");
	strcpy(u.phone[UI_PHONE_MEMORY].value, "8 GB");
	strcpy(u.phone[UI_PHONE_SCREEN].value, "1080 × 2400");
	strcpy(u.phone[UI_PHONE_BATTERY].value, "82%");
	strcpy(u.phone[UI_PHONE_LINUX].value, "5.4.233-qgki-g1a2b3c4d5e6f");
	u.lang = UI_LANG_RU;
	u.screen = UI_WELCOME;
	picture(&u, argv[1], "01-welcome-ru");
	u.held = UI_PHONE_PICK;
	u.lang = UI_LANG_EN;
	u.battery = 12;
	u.ipsw_ready = 1;
	picture(&u, argv[1], "02-welcome-en");
	u.held = 0;
	u.ipsw_ready = 0;
	u.lang = UI_LANG_RU;
	u.screen = UI_PHONE;
	picture(&u, argv[1], "03-phone");
	u.screen = UI_LANGUAGE;
	picture(&u, argv[1], "04-language");
	u.had_gb = 6.3;
	u.screen = UI_POWER;
	picture(&u, argv[1], "05-power");
	u.screen = UI_ERASE;
	picture(&u, argv[1], "06-erase");
	u.screen = UI_NETWORKS;
	for (int i = 0; i < 24; i++) {
		struct ui_network *n = &u.networks[u.count++];

		n->ssid_length = (uint8_t)strlen(some[i % 5].name);
		memcpy(n->ssid, some[i % 5].name, n->ssid_length);
		n->rssi = (int16_t)some[i % 5].rssi;
		n->secure = (uint8_t)some[i % 5].secure;
	}
	u.scroll = 130;
	u.held = UI_NETWORK + 5;
	picture(&u, argv[1], "07-networks");
	u.screen = UI_PASSWORD;
	u.held = UI_KEY + 'g';
	u.show = 1;
	strcpy(u.password, "correct horse");
	strcpy(u.text, "Неверный пароль.");
	picture(&u, argv[1], "08-password");
	u.held = 0;
	u.screen = UI_WORK;
	u.done = .72;
	u.step = 0;
	strcpy(u.title, "Загрузка iOS");
	strcpy(u.text, "Осталось около 12 мин.");
	strcpy(u.detail, "11.4 МБ/с");
	picture(&u, argv[1], "09-work");
	u.screen = UI_ERROR;
	strcpy(u.title, "Недостаточно памяти");
	strcpy(u.text, "Нужно ещё 6 ГБ свободного места. Выделите в DSU 24 ГБ или больше.");
	picture(&u, argv[1], "10-error");
	return keys(&u);
}

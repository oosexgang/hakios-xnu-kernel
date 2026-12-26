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
	strcpy(u.name, "iOS 27.2 (24B119)");
	picture(&u, argv[1], "1-welcome");
	u.screen = UI_WAIT;
	strcpy(u.title, "Starting Wi-Fi");
	picture(&u, argv[1], "2-wait");
	u.screen = UI_NETWORKS;
	for (int i = 0; i < 24; i++) {
		struct ui_network *n = &u.networks[u.count++];

		n->ssid_length = (uint8_t)strlen(some[i % 5].name);
		memcpy(n->ssid, some[i % 5].name, n->ssid_length);
		n->rssi = (int16_t)some[i % 5].rssi;
		n->secure = (uint8_t)some[i % 5].secure;
	}
	u.held = UI_NETWORK + 1;
	picture(&u, argv[1], "3-networks");
	u.screen = UI_PASSWORD;
	u.held = UI_KEY + 'g';
	u.show = 1;
	strcpy(u.password, "correct horse");
	strcpy(u.text, "The password is not right.");
	picture(&u, argv[1], "4-password");
	u.symbols = 1;
	picture(&u, argv[1], "5-symbols");
	u.screen = UI_WORK;
	u.done = .37;
	strcpy(u.title, "Downloading iOS");
	strcpy(u.text, "4.2 of 10.4 GB, about 12 minutes left");
	picture(&u, argv[1], "6-work");
	u.screen = UI_ERROR;
	strcpy(u.title, "That did not work");
	strcpy(u.text, "there is not the room: 6 GB more are needed, 3 are free");
	picture(&u, argv[1], "7-error");
	return keys(&u);
}

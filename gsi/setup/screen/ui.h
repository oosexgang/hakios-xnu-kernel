/*
 * darwin-installer's screens (ui.c): drawn whole into memory, 32 bits a pixel (blue in the low byte), at any size. Nothing
 * here knows a phone: preview.c draws the same ones into picture files.
 */
#ifndef _GSI_SETUP_UI_H_
#define _GSI_SETUP_UI_H_

#include <stdint.h>

enum ui_screen { UI_WELCOME, UI_WAIT, UI_NETWORKS, UI_PASSWORD, UI_WORK, UI_ERROR };

/* what a finger can be on */
enum {
	UI_NONE, UI_NEXT, UI_BACK, UI_SHOW, UI_JOIN, UI_RETRY, UI_OFF, UI_SHIFT, UI_SYMBOLS, UI_DELETE, UI_UP, UI_DOWN,
	UI_NETWORK = 0x40,              /* ... and the one's number */
	UI_KEY = 0x100,                 /* ... and the character */
};

#define UI_NETWORKS_MOST 48
struct ui_network {
	uint8_t         ssid[32], ssid_length;
	int16_t         rssi;
	uint8_t         secure;
};

struct ui {
	uint32_t        *px;
	int             w, h;

	enum ui_screen  screen;
	int             held;                   /* what the finger is on now */
	char            name[64];               /* "iOS 27.2 (24B119)" */
	double          load, room;             /* GB to be downloaded, and needed on the phone */
	struct ui_network networks[UI_NETWORKS_MOST];
	int             count, first;           /* how many, and the one the list begins with */
	int             chosen;
	char            password[64];
	int             shift, symbols, show;
	char            title[64], text[512];   /* UI_WAIT, UI_ERROR; UI_PASSWORD's text: what was wrong */
	double          done;                   /* UI_WORK: 0 to 1; title, text */

	struct { short x0, y0, x1, y1; int what; } spots[80];
	int             nspots;
};

void ui_draw(struct ui *u);
/* what is at X, Y of what was drawn last */
int ui_at(const struct ui *u, int x, int y);

#endif /* _GSI_SETUP_UI_H_ */

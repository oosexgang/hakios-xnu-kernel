/*
 * darwin-installer's screens (ui.c): drawn whole into memory, 32 bits a pixel (blue in the low byte), at any size. Nothing
 * here knows a phone: preview.c draws the same ones into picture files.
 */
#ifndef _GSI_SETUP_UI_H_
#define _GSI_SETUP_UI_H_

#include <stdint.h>

enum ui_screen { UI_WELCOME, UI_WAIT, UI_NETWORKS, UI_PASSWORD, UI_WORK, UI_ERROR, UI_LANGUAGE, UI_PHONE, UI_POWER, UI_ERASE };

enum ui_lang {
	UI_LANG_EN = 0,
	UI_LANG_RU = 1,
	UI_LANG_UK = 2,
	UI_LANG_COUNT
};

/* what a finger can be on */
enum {
	UI_NONE, UI_NEXT, UI_BACK, UI_SHOW, UI_JOIN, UI_RETRY, UI_OFF, UI_SHIFT, UI_SYMBOLS, UI_DELETE,
	UI_SCAN, UI_LANG_PICK, UI_PHONE_PICK, UI_POWER_PICK, UI_WIFI_PICK, UI_RESTART, UI_ERASE_PICK, UI_ERASE_DO, UI_STOP,
	UI_LANG_OPT = 0x20,             /* ... and the language number (0..UI_LANG_COUNT-1) */
	UI_NETWORK = 0x40,              /* ... and the one's number */
	UI_KEY = 0x100,                 /* ... and the character */
};

/* what UI_PHONE tells of the phone (phone.c), and what is to be said of each */
enum { UI_PHONE_MODEL, UI_PHONE_CHIP, UI_PHONE_GPU, UI_PHONE_MEMORY, UI_PHONE_SCREEN, UI_PHONE_BATTERY, UI_PHONE_LINUX, UI_PHONE_COUNT };
enum { UI_PLAIN, UI_GOOD, UI_POOR };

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
	uint8_t         lang;                   /* enum ui_lang */
	uint8_t         ipsw_ready;             /* local restore.ipsw or downloaded cache ready */
	int             held;                   /* what the finger is on now */
	char            name[96];               /* "iOS 27.2 (24B119)" */
	double          load, room, free_gb;    /* GB to download, required, and available on /data */
	double          had_gb;                 /* GB of an installation begun before */
	struct { char value[48]; uint8_t state; } phone[UI_PHONE_COUNT];        /* "": not known, and not shown */
	int             battery, charging;      /* percent, or -1: not known */
	struct ui_network networks[UI_NETWORKS_MOST];
	int             count;
	float           scroll;                 /* how far the list is moved up, in points (ui_drag()) */
	int             chosen;
	char            password[64];
	int             shift, symbols, show;
	char            title[128], text[512];  /* UI_WAIT, UI_ERROR; UI_PASSWORD's text: what was wrong */
	char            detail[128];            /* UI_WORK: speed / stage extra info */
	double          done;                   /* UI_WORK: 0 to 1; title, text */
	int             step;                   /* UI_WORK: 0 the download, 1 the preparation, 2 the comparison */

	struct { short x0, y0, x1, y1; int what; } spots[80];
	int             nspots;
	int             clip0, clip1;           /* rows of pixels drawn in; ui_draw() sets them */
};

void ui_draw(struct ui *u);
/* what is at X, Y of what was drawn last */
int ui_at(const struct ui *u, int x, int y);
/* the list moved by a finger that went PIXELS down since it stood at FROM points; whether it moved */
int ui_drag(struct ui *u, float from, int pixels);

#endif /* _GSI_SETUP_UI_H_ */

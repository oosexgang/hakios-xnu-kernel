/*
 * darwin-installer's screens (ui.h). Lengths are in points, 390 to the width of a phone, as the letters are distance
 * fields that are sharp at any size (the ones the UEFI's screen is written with).
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "ui.h"
#include "font.h"
#include "banner.h"

#define BLACK   0x000000u
#define CARD    0x1c1c1eu
#define LINE    0x38383au
#define KEY     0x4a4a4cu
#define KEY2    0x2c2c2eu
#define WHITE   0xffffffu
#define GRAY    0x98989fu
#define BLUE    0x0a84ffu
#define RED     0xff453au

struct at {
	float s, x, w, h;       /* pixels a point; the column's left edge, and its width and the screen's height in points */
};

static struct at
layout(const struct ui *u)
{
	struct at a = { .s = (float)u->w / 390 };

	/* (a tablet, or a phone on its side: a phone's column in the middle) */
	if ((float)u->w * 1.6f > (float)u->h) {
		a.s = fminf((float)u->h / 780, (float)u->w / 390);
	}
	a.w = 390;
	a.x = ((float)u->w - a.w * a.s) / 2;
	a.h = (float)u->h / a.s;
	return a;
}

static inline uint32_t
mix(uint32_t under, uint32_t over, float a)
{
	const uint32_t k = (uint32_t)(a * 256);
	const uint32_t rb = ((under & 0xff00ffu) * (256 - k) + (over & 0xff00ffu) * k) >> 8 & 0xff00ffu;
	const uint32_t g = ((under & 0xff00u) * (256 - k) + (over & 0xff00u) * k) >> 8 & 0xff00u;

	return rb | g;
}

static inline void
dot(struct ui *u, int x, int y, uint32_t rgb, float a)
{
	if (x >= 0 && y >= 0 && x < u->w && y < u->h && a > 0) {
		uint32_t *p = &u->px[(size_t)y * (size_t)u->w + (size_t)x];

		*p = a >= 1 ? rgb : mix(*p, rgb, a);
	}
}

/* a box with round corners, in points of the column */
static void
box(struct ui *u, const struct at *a, float x, float y, float w, float h, float r, uint32_t rgb)
{
	const float x0 = a->x + x * a->s, y0 = y * a->s, x1 = x0 + w * a->s, y1 = y0 + h * a->s;
	const float hw = (x1 - x0) / 2, hh = (y1 - y0) / 2, cx = x0 + hw, cy = y0 + hh;

	r = fminf(r * a->s, fminf(hw, hh));
	for (int py = (int)y0; py <= (int)y1; py++) {
		for (int px = (int)x0; px <= (int)x1; px++) {
			const float dx = fabsf((float)px + .5f - cx) - hw + r, dy = fabsf((float)py + .5f - cy) - hh + r;
			const float d = hypotf(fmaxf(dx, 0), fmaxf(dy, 0)) + fminf(fmaxf(dx, dy), 0) - r;

			dot(u, px, py, rgb, .5f - d);
		}
	}
}

/* a letter's (or a word's) distance field, its cell (0, 0) at X, Y in pixels, SCALE pixels a cell */
static void
field(struct ui *u, const unsigned char *f, int w, int h, float step, float x, float y, float scale, uint32_t rgb)
{
	for (int py = (int)floorf(y); py < (int)ceilf(y + (float)h * scale); py++) {
		for (int px = (int)floorf(x); px < (int)ceilf(x + (float)w * scale); px++) {
			const float cx = ((float)px + .5f - x) / scale - .5f, cy = ((float)py + .5f - y) / scale - .5f;
			const int ix = (int)floorf(cx), iy = (int)floorf(cy);
			const float fx = cx - (float)ix, fy = cy - (float)iy;
			float v = 0;

			for (int k = 0; k < 4; k++) {
				const int gx = ix + (k & 1), gy = iy + (k >> 1);
				const float share = (k & 1 ? fx : 1 - fx) * (k >> 1 ? fy : 1 - fy);

				v += gx < 0 || gy < 0 || gx >= w || gy >= h ? 0 : share * f[gy * w + gx];
			}
			dot(u, px, py, rgb, (v - 128) / step * scale + .5f);
		}
	}
}

/* (a byte the letters have none for: a place left for it) */
static int
letter(char c)
{
	return c >= ' ' && c <= '~' ? c - ' ' : '?' - ' ';
}

static float
width(const char *s, int n, float size)
{
	float w = 0;

	for (int i = 0; i < n; i++) {
		w += (float)font_glyphs[letter(s[i])].advance / 16;
	}
	return w * size / FONT_EM;
}

/* N letters of S, a capital's top at Y; in points */
static void
letters(struct ui *u, const struct at *a, const char *s, int n, float x, float y, float size, uint32_t rgb)
{
	const float scale = size * a->s / FONT_EM;
	float pen = a->x + x * a->s;

	for (int i = 0; i < n; i++) {
		const int g = letter(s[i]);

		field(u, font_data + font_glyphs[g].at, font_glyphs[g].width, font_glyphs[g].height, FONT_STEP,
		    pen + font_glyphs[g].left * scale, y * a->s + font_glyphs[g].top * scale, scale, rgb);
		pen += (float)font_glyphs[g].advance / 16 * scale;
	}
}

static void
centered(struct ui *u, const struct at *a, const char *s, float y, float size, uint32_t rgb)
{
	const int n = (int)strlen(s);

	letters(u, a, s, n, (a->w - width(s, n, size)) / 2, y, size, rgb);
}

/* S in lines no wider than the column but MARGIN each side; the first line's top at Y; where the next would be */
static float
lines(struct ui *u, const struct at *a, const char *s, float margin, float y, float size, uint32_t rgb)
{
	const float most = a->w - 2 * margin;

	while (*s != 0) {
		int n = 0, end = 0;

		while (s[n] != 0 && s[n] != '\n') {
			const int from = n;

			n += (int)strcspn(s + n, " \n") ;
			if (width(s, n, size) > most && end > 0) {
				n = from;
				break;
			}
			end = n;
			n += s[n] == ' ';
		}
		/* (one word wider than the column: as much of it as goes in) */
		while (end > 1 && width(s, end, size) > most) {
			end--;
		}
		letters(u, a, s, end, margin + (most - width(s, end, size)) / 2, y, size, rgb);
		y += size * 1.4f;
		s += end;
		s += *s == ' ' || *s == '\n';
	}
	return y;
}

static void
spot(struct ui *u, const struct at *a, float x, float y, float w, float h, int what)
{
	if (u->nspots < (int)(sizeof(u->spots) / sizeof(u->spots[0]))) {
		u->spots[u->nspots].x0 = (short)(a->x + x * a->s);
		u->spots[u->nspots].y0 = (short)(y * a->s);
		u->spots[u->nspots].x1 = (short)(a->x + (x + w) * a->s);
		u->spots[u->nspots].y1 = (short)((y + h) * a->s);
		u->spots[u->nspots++].what = what;
	}
}

static void
button(struct ui *u, const struct at *a, const char *s, float y, int what, uint32_t back, uint32_t rgb)
{
	box(u, a, 24, y, a->w - 48, 50, 14, u->held == what ? mix(back, WHITE, .2f) : back);
	centered(u, a, s, y + 25 - 17 * .36f, 17, rgb);
	spot(u, a, 24, y, a->w - 48, 50, what);
}

/* words to be touched, top left or right */
static void
link_to(struct ui *u, const struct at *a, const char *s, float x, float y, int right, int what)
{
	const float w = width(s, (int)strlen(s), 17);

	x -= right ? w : 0;
	letters(u, a, s, (int)strlen(s), x, y, 17, u->held == what ? mix(BLUE, WHITE, .4f) : BLUE);
	spot(u, a, x - 16, y - 18, w + 32, 48, what);
}

static void
word(struct ui *u, const struct at *a, float y, float height)
{
	const float scale = height * a->s / BANNER_HEIGHT;

	field(u, banner, BANNER_WIDTH, BANNER_HEIGHT, BANNER_STEP, ((float)u->w - BANNER_WIDTH * scale) / 2, y * a->s, scale, WHITE);
}

/* the arcs of a network's strength: 0 to 3 of them lit, over a dot */
static void
strength(struct ui *u, const struct at *a, float x, float y, int lit)
{
	const float cx = a->x + x * a->s, cy = (y + 7) * a->s, unit = a->s;

	for (int py = (int)(cy - 17 * unit); py <= (int)(cy + 2 * unit); py++) {
		for (int px = (int)(cx - 14 * unit); px <= (int)(cx + 14 * unit); px++) {
			const float dx = (float)px + .5f - cx, dy = cy - (float)py - .5f, d = hypotf(dx, dy) / unit;

			if (dy < fabsf(dx) * .95f - 2 * unit) {
				continue;
			}
			for (int i = 0; i < 4; i++) {
				const float edge = i == 0 ? d - 2.2f : fabsf(d - (float)i * 4.4f - .8f) - 1.2f;

				dot(u, px, py, i <= lit ? WHITE : 0x55555au, .5f - edge * unit);
			}
		}
	}
}

static void
lock(struct ui *u, const struct at *a, float x, float y)
{
	box(u, a, x - 4, y - 7.5f, 8, 12, 4, GRAY);
	box(u, a, x - 2.4f, y - 5.9f, 4.8f, 10, 2.4f, CARD);
	box(u, a, x - 5.5f, y - 1.5f, 11, 8.5f, 2, GRAY);
}

#define ROW     52.0f

static void
networks(struct ui *u, const struct at *a, float top)
{
	const int room = (int)((a->h - top - 170 - 90) / ROW), left = u->count - u->first;
	const int shown = left < room ? left : room;
	float y = top + 150;

	centered(u, a, "Choose a Wi-Fi Network", top + 30, 26, WHITE);
	lines(u, a, "iOS is downloaded from Apple over it.", 40, top + 74, 16, GRAY);
	if (u->count == 0) {
		centered(u, a, "Searching...", y + 40, 17, GRAY);
		return;
	}
	box(u, a, 16, y, a->w - 32, ROW * (float)shown, 12, CARD);
	for (int i = 0; i < shown; i++, y += ROW) {
		const struct ui_network *n = &u->networks[u->first + i];
		const int what = UI_NETWORK + u->first + i;
		int len = n->ssid_length;
		char s[33];

		memcpy(s, n->ssid, sizeof(n->ssid));
		s[len] = 0;
		while (len > 1 && width(s, len, 17) > a->w - 130) {
			len--;
		}
		if (u->held == what) {
			box(u, a, 16, y, a->w - 32, ROW, 12, LINE);
		}
		letters(u, a, s, len, 32, y + ROW / 2 - 6, 17, WHITE);
		if (n->secure) {
			lock(u, a, a->w - 74, y + ROW / 2);
		}
		strength(u, a, a->w - 44, y + ROW / 2, n->rssi > -60 ? 3 : n->rssi > -72 ? 2 : 1);
		if (i + 1 < shown) {
			box(u, a, 32, y + ROW - .5f, a->w - 48, .7f, 0, LINE);
		}
		spot(u, a, 16, y, a->w - 32, ROW, what);
	}
	if (u->first > 0) {
		link_to(u, a, "Back", 32, y + 24, 0, UI_UP);
	}
	if (left > shown) {
		link_to(u, a, "More", a->w - 32, y + 24, 1, UI_DOWN);
	}
}

static void
key(struct ui *u, const struct at *a, const char *s, float x, float y, float w, int what, uint32_t back)
{
	const int n = (int)strlen(s);
	const float size = n == 1 ? 22 : 16;

	box(u, a, x, y, w, 42, 6, u->held == what ? mix(back, WHITE, .35f) : back);
	letters(u, a, s, n, x + (w - width(s, n, size)) / 2, y + 21 - size * .36f, size, WHITE);
	spot(u, a, x - 3, y - 6, w + 6, 54, what);
}

static void
password(struct ui *u, const struct at *a, float top)
{
	static const char *const rows[3][3] = {
		{ "qwertyuiop", "asdfghjkl", "zxcvbnm" },
		{ "1234567890", "-/:;()$&@\"", ".,?!'" },
		{ "[]{}#%^*+=", "_\\|~<>`", ".,?!'" },
	};
	const struct ui_network *n = &u->networks[u->chosen];
	const int length = (int)strlen(u->password), ready = length >= 8;
	const float bottom = a->h - 40, one = 33;
	char s[80];
	float x, y = bottom - 4 * 54;

	link_to(u, a, "Back", 24, top + 6, 0, UI_BACK);
	centered(u, a, "Enter the Password", top + 56, 26, WHITE);
	snprintf(s, sizeof(s), "of \"%.*s\"", n->ssid_length, (const char *)n->ssid);
	lines(u, a, s, 40, top + 100, 16, GRAY);
	box(u, a, 16, top + 150, a->w - 32, 50, 12, CARD);
	for (int i = 0; i <= length; i++) {
		s[i] = i < length && !u->show ? '*' : u->password[i];
	}
	/* (its end, where all of it has not the room) */
	const char *from = s;
	while (width(from, (int)strlen(from), 18) > a->w - 130) {
		from++;
	}
	letters(u, a, from, (int)strlen(from), 32, top + 168, 18, WHITE);
	box(u, a, 33 + width(from, (int)strlen(from), 18), top + 163, 1.6f, 24, 0, BLUE);
	link_to(u, a, u->show ? "Hide" : "Show", a->w - 32, top + 169, 1, UI_SHOW);
	lines(u, a, u->text, 32, top + 218, 15, RED);

	box(u, a, -a->x / a->s, y - 12, (float)u->w / a->s, a->h - y + 12, 0, 0x161618u);
	for (int r = 0; r < 3; r++, y += 54) {
		const char *row = rows[u->symbols][r];
		const int count = (int)strlen(row);
		const float w = r == 2 && u->symbols ? 46 : one;

		x = (a->w - (float)count * (w + 6) + 6) / 2;
		for (int i = 0; i < count; i++, x += w + 6) {
			const char c = u->shift && !u->symbols && row[i] >= 'a' && row[i] <= 'z' ? (char)(row[i] - 32) : row[i];

			key(u, a, (char[]){ c, 0 }, x, y, w, UI_KEY + c, KEY);
		}
		if (r == 2) {
			key(u, a, u->symbols == 0 ? "Aa" : u->symbols == 1 ? "#+=" : "123", 3, y, 44, UI_SHIFT,
			    u->shift && !u->symbols ? BLUE : KEY2);
			key(u, a, "Del", a->w - 47, y, 44, UI_DELETE, KEY2);
		}
	}
	key(u, a, u->symbols ? "ABC" : "123", 3, y, 82, UI_SYMBOLS, KEY2);
	key(u, a, "space", 91, y, a->w - 91 * 2, UI_KEY + ' ', KEY);
	key(u, a, "Join", a->w - 85, y, 82, ready ? UI_JOIN : UI_NONE, ready ? BLUE : KEY2);
}

void
ui_draw(struct ui *u)
{
	const struct at a = layout(u);
	const float top = a.h * .07f;
	char s[256];
	float y;

	u->nspots = 0;
	memset(u->px, 0, (size_t)u->w * (size_t)u->h * 4);
	switch (u->screen) {
	case UI_WELCOME:
		word(u, &a, a.h * .24f, 58);
		centered(u, &a, "Install iOS", a.h * .24f + 100, 26, WHITE);
		snprintf(s, sizeof(s), "%s is downloaded from Apple and prepared on this phone. It takes %.1f GB of download and "
		    "%.0f GB of storage.", u->name, u->load, ceil(u->room));
		lines(u, &a, s, 40, a.h * .24f + 146, 16, GRAY);
		button(u, &a, "Choose a Wi-Fi Network", a.h - 150, UI_NEXT, BLUE, WHITE);
		link_to(u, &a, "Turn Off", 195 + width("Turn Off", 8, 17) / 2, a.h - 72, 1, UI_OFF);
		break;
	case UI_WAIT:
		word(u, &a, a.h * .24f, 58);
		centered(u, &a, u->title, a.h * .24f + 100, 22, WHITE);
		lines(u, &a, u->text, 40, a.h * .24f + 140, 16, GRAY);
		break;
	case UI_NETWORKS:
		networks(u, &a, top);
		break;
	case UI_PASSWORD:
		password(u, &a, top);
		break;
	case UI_WORK:
		word(u, &a, a.h * .24f, 58);
		snprintf(s, sizeof(s), "%d%%", (int)(u->done * 100));
		centered(u, &a, s, a.h * .24f + 116, 44, WHITE);
		box(u, &a, 48, a.h * .24f + 184, a.w - 96, 6, 3, LINE);
		if (u->done > 0) {
			box(u, &a, 48, a.h * .24f + 184, fmaxf((a.w - 96) * (float)u->done, 6), 6, 3, BLUE);
		}
		centered(u, &a, u->title, a.h * .24f + 214, 17, WHITE);
		lines(u, &a, u->text, 40, a.h * .24f + 244, 15, GRAY);
		lines(u, &a, "Keep the phone on its charger. If it is turned off, the installation goes on from here the next time.",
		    40, a.h - 120, 14, GRAY);
		break;
	case UI_ERROR:
		word(u, &a, a.h * .24f, 58);
		centered(u, &a, u->title, a.h * .24f + 100, 22, WHITE);
		y = lines(u, &a, u->text, 40, a.h * .24f + 144, 16, GRAY);
		(void)y;
		button(u, &a, "Try Again", a.h - 150, UI_RETRY, BLUE, WHITE);
		link_to(u, &a, "Turn Off", 195 + width("Turn Off", 8, 17) / 2, a.h - 72, 1, UI_OFF);
		break;
	}
}

int
ui_at(const struct ui *u, int x, int y)
{
	for (int i = u->nspots - 1; i >= 0; i--) {
		if (x >= u->spots[i].x0 && x < u->spots[i].x1 && y >= u->spots[i].y0 && y < u->spots[i].y1) {
			return u->spots[i].what;
		}
	}
	return UI_NONE;
}

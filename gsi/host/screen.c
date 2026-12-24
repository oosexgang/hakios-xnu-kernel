/*
 * Darwin arch/um: lines of text on the panel (screen.h). The title on the first line, the lines below it, the newest at
 * the bottom; drawn whole each time into the buffer the panel shows (display.c), then the panel told.
 */
#include <stdio.h>
#include <string.h>

#include "font8x16.h"
#include "screen.h"

void
screen_init(struct screen *s, struct display *d)
{
	memset(s, 0, sizeof(*s));
	s->d = d;
	s->scale = d->width / (8 * 60);
	s->scale = s->scale < 1 ? 1 : s->scale > 16 ? 16 : s->scale;
	s->cols = d->width / (8 * s->scale);
	s->cols = s->cols > SCREEN_COLS_MAX ? SCREEN_COLS_MAX : s->cols;
	s->rows = d->height / (16 * s->scale);
	s->rows = s->rows > 2 ? s->rows - 2 : 1;        /* (the title, and a line between) */
	s->rows = s->rows > SCREEN_ROWS_MAX ? SCREEN_ROWS_MAX : s->rows;
	s->title_color = SCREEN_WHITE;
}

void
screen_title(struct screen *s, uint32_t rgb, const char *title)
{
	snprintf(s->title, sizeof(s->title), "%.*s", (int)s->cols, title);
	s->title_color = rgb;
}

static void
add_one(struct screen *s, uint32_t rgb, const char *text, size_t n)
{
	unsigned at;

	/* (a ring of s->rows lines) */
	if (s->count < s->rows) {
		at = (s->first + s->count++) % s->rows;
	} else {
		at = s->first;
		s->first = (s->first + 1) % s->rows;
	}
	for (size_t i = 0; i < n; i++) {
		const unsigned char c = (unsigned char)text[i];
		s->text[at][i] = c < 0x20 || c == 0x7f ? '?' : (char)c;
	}
	s->text[at][n] = 0;
	s->color[at] = rgb;
}

void
screen_add(struct screen *s, uint32_t rgb, const char *line)
{
	size_t n = strlen(line);

	do {
		size_t k = n > s->cols ? s->cols : n;
		add_one(s, rgb, line, k);
		line += k;
		n -= k;
	} while (n > 0);
}

static void
glyphs(struct screen *s, unsigned row, const char *text, uint32_t rgb)
{
	struct display *d = s->d;
	const unsigned cw = 8 * s->scale, ch = 16 * s->scale;
	uint32_t line[8 * 16];          /* (a glyph's row of pixels, the kernel's BGRA: the display's format makes them its own) */

	for (unsigned col = 0; text[col] != 0 && col < s->cols; col++) {
		const unsigned char *g = font8x16 + (unsigned char)text[col] * 16;
		for (unsigned y = 0; y < ch; y++) {
			const unsigned char bits = g[y / s->scale];
			for (unsigned x = 0; x < cw; x++) {
				line[x] = bits & (1u << (x / s->scale)) ? rgb : 0;
			}
			display_row(d, row * ch + y, col * cw, line, cw);
		}
	}
}

void
screen_draw(struct screen *s)
{
	struct display *d = s->d;

	if (d->map == NULL) {
		return;
	}
	for (uint32_t y = 0; y < d->height; y++) {
		memset(d->map + (size_t)y * d->pitch, 0, (size_t)d->width * display_bytes(d));
	}
	glyphs(s, 0, s->title, s->title_color);
	for (unsigned i = 0; i < s->count; i++) {
		const unsigned at = (s->first + i) % s->rows;
		glyphs(s, i + 2, s->text[at], s->color[at]);
	}
	display_flush(d);
}

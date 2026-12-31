/*
 * Darwin GSI: lines of text on the panel (screen.c), for what has to be read on a phone with nothing else to show
 * it: the GSI's boot log before iOS draws (gsi/image/klog.c -s), and why darwin-launcher cannot start.
 */
#ifndef _GSI_HOST_SCREEN_H_
#define _GSI_HOST_SCREEN_H_

#include <stdint.h>

#include "display.h"

#define SCREEN_COLS_MAX 160
#define SCREEN_ROWS_MAX 160

#define SCREEN_GRAY     0xc0c0c0u
#define SCREEN_WHITE    0xffffffu
#define SCREEN_RED      0xff5050u
#define SCREEN_YELLOW   0xf0d040u
#define SCREEN_GREEN    0x60e060u
#define SCREEN_CYAN     0x60d0f0u

struct screen {
	struct display *d;
	unsigned scale, cols, rows;     /* the glyphs' size (8x16 times scale), and the lines below the title */
	char title[SCREEN_COLS_MAX + 1];
	uint32_t title_color;
	char text[SCREEN_ROWS_MAX][SCREEN_COLS_MAX + 1];
	uint32_t color[SCREEN_ROWS_MAX];
	unsigned first, count;          /* the lines, oldest first, as a ring */
};

/* glyphs as big as leave 60 columns or more */
void screen_init(struct screen *s, struct display *d);
void screen_title(struct screen *s, uint32_t rgb, const char *title);
/* a line at the bottom (wrapped, the oldest scrolled away) */
void screen_add(struct screen *s, uint32_t rgb, const char *line);
/* all of it to the panel */
void screen_draw(struct screen *s);

#endif /* _GSI_HOST_SCREEN_H_ */

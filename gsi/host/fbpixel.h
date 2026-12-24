/*
 * Darwin arch/um: the kernel's pixels (32 bits, BGRA: blue in the low byte) as an fbdev framebuffer has its own, by
 * its struct fb_var_screeninfo: 16, 24 or 32 bits a pixel, each channel at its offset and of its length, packed and
 * little-endian. The older Qualcomm phones show through fbdev (MDSS's, Linux 3.18 to 4.9), and not every one at 32
 * bits: RGB565 and RGB888 are met. display.c takes the usual 32-bit layouts by a copy (or red and blue swapped) and
 * the rest a pixel at a time, here.
 */
#ifndef UM_FBPIXEL_H
#define UM_FBPIXEL_H

#include <stdint.h>

struct fbpixel {
	uint32_t        bytes;                  /* a pixel's: 2, 3 or 4 */
	uint8_t         off[4], len[4];         /* red, green, blue, alpha (length 0: none), in bits */
};

enum { FBPIXEL_COPY, FBPIXEL_SWAP_RB, FBPIXEL_EACH };

/*
 * The framebuffer's format from its bits a pixel and its channels (offset, length: red, green, blue, transparency):
 * how present() takes it, or -1 where it is none shown (not 16, 24 or 32 bits; a colour channel of no bits or of more
 * than 16; a channel past the pixel's bits)
 */
static inline int
fbpixel_of(struct fbpixel *f, uint32_t bpp, const uint32_t off[4], const uint32_t len[4])
{
	if (bpp != 16 && bpp != 24 && bpp != 32) {
		return -1;
	}
	f->bytes = bpp / 8;
	for (int c = 0; c < 4; c++) {
		if ((c < 3 && (len[c] == 0 || len[c] > 16)) || len[c] > 16 || off[c] + len[c] > bpp) {
			return -1;
		}
		f->off[c] = (uint8_t)off[c];
		f->len[c] = (uint8_t)len[c];
	}
	if (bpp == 32 && len[0] == 8 && len[1] == 8 && len[2] == 8 && off[1] == 8 && (len[3] == 0 || off[3] == 24)) {
		if (off[0] == 16 && off[2] == 0) {
			return FBPIXEL_COPY;
		}
		if (off[0] == 0 && off[2] == 16) {
			return FBPIXEL_SWAP_RB;
		}
	}
	return FBPIXEL_EACH;
}

/* 8 bits of a channel as len bits: the top ones, or (past 8) its bits repeated, so that 0xff is all ones */
static inline uint32_t
fbpixel_scale(uint32_t v, uint32_t len)
{
	return len <= 8 ? v >> (8 - len) : (v << (len - 8)) | (v >> (16 - len));
}

/* one of the kernel's pixels as the framebuffer's value (alpha, where it has one, opaque) */
static inline uint32_t
fbpixel_value(const struct fbpixel *f, uint32_t p)
{
	const uint32_t rgb[3] = { (p >> 16) & 0xff, (p >> 8) & 0xff, p & 0xff };
	uint32_t v = 0;

	for (int c = 0; c < 3; c++) {
		v |= fbpixel_scale(rgb[c], f->len[c]) << f->off[c];
	}
	if (f->len[3] != 0) {
		v |= ((1u << f->len[3]) - 1) << f->off[3];
	}
	return v;
}

/* n of the kernel's pixels into the framebuffer's row */
static inline void
fbpixel_row(const struct fbpixel *f, uint8_t *to, const uint32_t *from, uint32_t n)
{
	for (uint32_t x = 0; x < n; x++, to += f->bytes) {
		const uint32_t v = fbpixel_value(f, from[x]);

		to[0] = (uint8_t)v;
		to[1] = (uint8_t)(v >> 8);
		if (f->bytes >= 3) {
			to[2] = (uint8_t)(v >> 16);
		}
		if (f->bytes == 4) {
			to[3] = (uint8_t)(v >> 24);
		}
	}
}

#endif /* UM_FBPIXEL_H */

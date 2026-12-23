/*
 * The kernel's pixels in an fbdev framebuffer's format (arch/um/host/fbpixel.h): which way display.c takes a format,
 * the value of a pixel in each and the bytes of a row. Every expected value is worked out by hand from the format's
 * channels (the comment beside it), not by the code under test.
 *
 *   fbpixel_test SCENARIO            one scenario a process
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../arch/um/host/fbpixel.h"

static int failures;

#define CHECK(c, ...) do { if (!(c)) { failures++; printf("  FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* red, green, blue, alpha: offset and length */
struct fmt {
	const char *name;
	uint32_t bpp, off[4], len[4];
};

static const struct fmt rgb565 = { "RGB565", 16, { 11, 5, 0, 0 }, { 5, 6, 5, 0 } };
static const struct fmt bgr565 = { "BGR565", 16, { 0, 5, 11, 0 }, { 5, 6, 5, 0 } };
static const struct fmt rgb888 = { "RGB888", 24, { 16, 8, 0, 0 }, { 8, 8, 8, 0 } };
static const struct fmt bgr888 = { "BGR888", 24, { 0, 8, 16, 0 }, { 8, 8, 8, 0 } };
static const struct fmt xrgb = { "XRGB8888", 32, { 16, 8, 0, 0 }, { 8, 8, 8, 0 } };
static const struct fmt argb = { "ARGB8888", 32, { 16, 8, 0, 24 }, { 8, 8, 8, 8 } };
static const struct fmt xbgr = { "XBGR8888", 32, { 0, 8, 16, 0 }, { 8, 8, 8, 0 } };
static const struct fmt rgba = { "RGBA8888 (red high)", 32, { 24, 16, 8, 0 }, { 8, 8, 8, 8 } };
static const struct fmt rgb10 = { "ARGB2101010", 32, { 20, 10, 0, 30 }, { 10, 10, 10, 2 } };
static const struct fmt bhigh = { "red at 16, blue at 24", 32, { 16, 8, 24, 0 }, { 8, 8, 8, 0 } };

static int
way(const struct fmt *f, struct fbpixel *px)
{
	return fbpixel_of(px, f->bpp, f->off, f->len);
}

static void
scenario_formats(void)
{
	struct fbpixel px;
	static const struct { const struct fmt *f; int way; } want[] = {
		{ &xrgb, FBPIXEL_COPY }, { &argb, FBPIXEL_COPY }, { &xbgr, FBPIXEL_SWAP_RB }, { &rgba, FBPIXEL_EACH },
		{ &rgb565, FBPIXEL_EACH }, { &bgr565, FBPIXEL_EACH }, { &rgb888, FBPIXEL_EACH }, { &bgr888, FBPIXEL_EACH },
		{ &rgb10, FBPIXEL_EACH }, { &bhigh, FBPIXEL_EACH },
	};
	for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
		const int w = way(want[i].f, &px);
		CHECK(w == want[i].way, "%s taken as %d, not %d", want[i].f->name, w, want[i].way);
		CHECK(w < 0 || px.bytes == want[i].f->bpp / 8, "%s: %u bytes a pixel", want[i].f->name, px.bytes);
	}
	/* refused: 8 bits (a palette), 15 bits, a colour channel of none, one past the pixel, one of 17 bits */
	static const struct fmt no[] = {
		{ "8 bits", 8, { 5, 2, 0, 0 }, { 3, 3, 2, 0 } },
		{ "15 bits", 15, { 10, 5, 0, 0 }, { 5, 5, 5, 0 } },
		{ "no green", 16, { 11, 5, 0, 0 }, { 5, 0, 5, 0 } },
		{ "red past 16", 16, { 12, 5, 0, 0 }, { 5, 6, 5, 0 } },
		{ "alpha past 32", 32, { 16, 8, 0, 28 }, { 8, 8, 8, 8 } },
		{ "17-bit red", 32, { 0, 17, 25, 0 }, { 17, 8, 7, 0 } },
	};
	for (unsigned i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
		CHECK(way(&no[i], &px) == -1, "%s not refused", no[i].name);
	}
}

static void
scenario_values(void)
{
	/* the kernel's pixel is 0x00RRGGBB (BGRA in memory: blue the low byte) */
	static const struct { const struct fmt *f; uint32_t p, v; } want[] = {
		{ &rgb565, 0x00ff0000, 0xf800 },        /* red's 5 bits at 11 */
		{ &rgb565, 0x0000ff00, 0x07e0 },        /* green's 6 at 5 */
		{ &rgb565, 0x000000ff, 0x001f },        /* blue's 5 at 0 */
		{ &rgb565, 0x00ffffff, 0xffff },
		{ &rgb565, 0x00808080, 0x8410 },        /* 128: 16 << 11 | 32 << 5 | 16 */
		{ &rgb565, 0x00070301, 0x0000 },        /* below each channel's step */
		{ &bgr565, 0x00ff0000, 0x001f },        /* red at 0 */
		{ &bgr565, 0x000000ff, 0xf800 },
		{ &rgb888, 0x00123456, 0x123456 },
		{ &bgr888, 0x00123456, 0x563412 },
		{ &rgba, 0x00123456, 0x123456ff },      /* red at 24 .. blue at 8, alpha opaque at 0 */
		{ &rgb10, 0x00ff8001, 0xfff80804 },     /* 0x3ff << 20 | 0x202 << 10 | 0x004 | 3 << 30 */
		{ &rgb10, 0x00000000, 0xc0000000 },     /* black, opaque */
		{ &bhigh, 0x00123456, 0x56123400 },     /* blue at 24, red at 16, green at 8 */
	};
	struct fbpixel px;

	for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
		way(want[i].f, &px);
		const uint32_t v = fbpixel_value(&px, want[i].p);
		CHECK(v == want[i].v, "%s of %08x: %08x, not %08x", want[i].f->name, want[i].p, v, want[i].v);
	}
}

static void
scenario_rows(void)
{
	static const uint32_t from[3] = { 0x00ff0000, 0x0000ff00, 0x00123456 };
	static const struct { const struct fmt *f; uint8_t bytes[12]; } want[] = {
		/* little-endian: RGB565 red 0xf800, green 0x07e0, 0x123456 -> 0x12 >> 3 << 11 | 0x34 >> 2 << 5 | 0x56 >> 3 = 0x11aa */
		{ &rgb565, { 0x00, 0xf8, 0xe0, 0x07, 0xaa, 0x11 } },
		/* RGB888: blue, green, red */
		{ &rgb888, { 0x00, 0x00, 0xff, 0x00, 0xff, 0x00, 0x56, 0x34, 0x12 } },
		/* BGR888: red, green, blue */
		{ &bgr888, { 0xff, 0x00, 0x00, 0x00, 0xff, 0x00, 0x12, 0x34, 0x56 } },
		/* red high: alpha, blue, green, red */
		{ &rgba, { 0xff, 0x00, 0x00, 0xff, 0xff, 0x00, 0xff, 0x00, 0xff, 0x56, 0x34, 0x12 } },
	};
	struct fbpixel px;

	for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
		uint8_t row[16];
		way(want[i].f, &px);
		const unsigned n = 3 * px.bytes;
		memset(row, 0xa5, sizeof(row));
		fbpixel_row(&px, row, from, 3);
		CHECK(memcmp(row, want[i].bytes, n) == 0, "%s: the row's bytes", want[i].f->name);
		/* (and not a byte past the third pixel) */
		for (unsigned b = n; b < sizeof(row); b++) {
			CHECK(row[b] == 0xa5, "%s: byte %u past the row written", want[i].f->name, b);
		}
	}
}

static const struct {
	const char *name;
	void (*fn)(void);
} scenarios[] = {
	{ "formats", scenario_formats },
	{ "values", scenario_values },
	{ "rows", scenario_rows },
};

int
main(int argc, char **argv)
{
	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].fn();
			printf("%s %s\n", failures ? "FAIL" : "ok  ", argv[1]);
			return failures != 0;
		}
	}
	printf("no scenario %s\n", argv[1]);
	return 2;
}

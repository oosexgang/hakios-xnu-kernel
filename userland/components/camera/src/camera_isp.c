/*
 * The cameras' frames made into pictures by the processor (see camera_isp.h): one pixel per 2x2
 * cell, the nearest cell for each pixel of the picture (previews), or every pixel by bilinear
 * demosaic (stills); per pixel, in this order: the black level off, lens shading (a grid of gains per
 * colour, when there is one), the white balance's and AE's gains, the colour matrix (identity until
 * one is set), sRGB's curve. Grey-world white balance; no noise reduction yet. The colour matrix and
 * the lens shading can come from the camera's own tuning (isp_load_tuning(), isp_tune()).
 */
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "camera_isp.h"

#define WHITE           959             /* 1023 less the black level of 64 */

bool isp_reference;     /* (tests: the moving picture the long way round, render_line()'s, to compare the quick one with) */
#define LUT_WHITE       3836            /* WHITE in the gamma table's steps */

void
isp_init(struct isp *isp)
{
	memset(isp, 0, sizeof(*isp));
	isp->wb[0] = isp->wb[1] = isp->wb[2] = 1;
	isp->digital = 1;
	isp->zoom = 1;
	for (int i = 0; i < 3; i++) {
		isp->ccm[i][i] = 1;
	}
	for (int i = 0; i < 4096; i++) {
		double v = i >= LUT_WHITE ? 1 : (double)i / LUT_WHITE;

		v = v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1 / 2.4) - 0.055;
		isp->gamma[i] = (uint8_t)(v * 255 + 0.5);
	}
}

bool
isp_frame_readable(const struct darwin_camera_frame *f)
{
	/*
	 * Two cells each way: crop() keeps at least two, and of a frame with one it would begin before the frame's
	 * first line (a height of 2 or 3 had the still picture start some four billion lines down). A line's pixels
	 * are read four at a time with the fifth byte of their group, by unpack_line() also where the width ends
	 * one pixel into a group: (width + 3) / 4 groups of five bytes, one group more than cell() reads when the
	 * width is one more than a multiple of 4.
	 */
	if (f->format == DARWIN_CAMERA_NV12) {
		return f->width >= 4 && f->height >= 4 && (f->width & 1) == 0 && (f->height & 1) == 0 && f->stride >= f->width;
	}
	return f->format == 1 && f->width >= 4 && f->height >= 4 && f->stride >= ((uint64_t)f->width + 3) / 4 * 5;
}

size_t
isp_frame_bytes(const struct darwin_camera_frame *f)
{
	return f->format == DARWIN_CAMERA_NV12 ? (size_t)f->stride * f->height * 3 / 2 : (size_t)f->stride * f->height;
}

/*
 * Format 2: a picture Android's camera made (gsi, sys/board/camera.h), exposed, white balanced and focused by it,
 * full-range BT.601 NV12. Nothing of the above is done to it: it is only cropped as crop() crops the sensor's cells
 * (its middle, in the picture's proportions, 1/zoom of it each way), scaled to the nearest pixel, turned where the
 * camera is mounted the other way round, and taken to video range or to BGRA as the output wants. Its statistics are
 * its colours', every 16th pixel each way, for the metadata; AE and the white balance leave it alone.
 */
static uint8_t nv12_y_video[256], nv12_c_video[256];

static void
nv12_tables(void)
{
	static bool made;

	if (made) {
		return;
	}
	for (int i = 0; i < 256; i++) {
		nv12_y_video[i] = (uint8_t)(16 + (i * 219 + 127) / 255);
		nv12_c_video[i] = (uint8_t)(128 + ((i - 128) * 224 + (i >= 128 ? 127 : -127)) / 255);
	}
	made = true;
}

static void
nv12_crop(const struct isp *isp, const struct darwin_camera_frame *f, uint32_t width, uint32_t height, uint32_t *x0, uint32_t *y0,
    uint32_t *cw, uint32_t *ch)
{
	const uint32_t w = f->width, h = f->height;
	const float zoom = isp->zoom < 1 ? 1 : isp->zoom;

	if ((uint64_t)width * h > (uint64_t)height * w) {
		*cw = w;
		*ch = (uint32_t)((uint64_t)w * height / width);
	} else {
		*ch = h;
		*cw = (uint32_t)((uint64_t)h * width / height);
	}
	*cw = (uint32_t)(*cw / zoom) < 2 ? 2 : (uint32_t)(*cw / zoom) & ~1u;
	*ch = (uint32_t)(*ch / zoom) < 2 ? 2 : (uint32_t)(*ch / zoom) & ~1u;
	*x0 = ((w - *cw) / 2) & ~1u;
	*y0 = ((h - *ch) / 2) & ~1u;
}

/* the frame's column or line for a picture's i-th of n */
static uint32_t
nv12_at(uint32_t i, uint32_t n, uint32_t from, uint32_t span, uint32_t whole, bool turned)
{
	uint32_t at = from + (uint32_t)((uint64_t)i * span / n);

	at = at < whole ? at : whole - 1;
	return turned ? whole - 1 - at : at;
}

/* rows [first_row, end_row) of a width x height picture: NV12, or BGRA where bgra is not NULL */
static void
nv12_render(const struct isp *isp, const struct darwin_camera_frame *f, const uint8_t *src, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint8_t *bgra, size_t bgra_stride, uint32_t width, uint32_t height, uint32_t first_row,
    uint32_t end_row, bool video_range)
{
	uint32_t x0, y0, cw, ch;
	uint32_t *cols = width ? malloc(sizeof(*cols) * width) : NULL;
	const uint8_t *chroma = src + (size_t)f->stride * f->height;

	if (cols == NULL || height == 0) {
		free(cols);
		return;
	}
	nv12_tables();
	nv12_crop(isp, f, width, height, &x0, &y0, &cw, &ch);
	for (uint32_t x = 0; x < width; x++) {
		cols[x] = nv12_at(x, width, x0, cw, f->width, isp->turned);
	}
	for (uint32_t r = bgra != NULL ? first_row : first_row & ~1u; r < end_row && r < height; r++) {
		const uint32_t line = nv12_at(r, height, y0, ch, f->height, isp->turned);
		const uint8_t *sl = src + (size_t)line * f->stride, *sc = chroma + (size_t)(line / 2) * f->stride;

		if (bgra != NULL) {
			uint8_t *o = bgra + (size_t)r * bgra_stride;

			for (uint32_t x = 0; x < width; x++) {
				const uint32_t c = cols[x] & ~1u;
				const int32_t Y = sl[cols[x]] << 10, cb = sc[c] - 128, cr = sc[c + 1] - 128;
				const int32_t R = (Y + 1436 * cr) >> 10, G = (Y - 352 * cb - 731 * cr) >> 10, B = (Y + 1815 * cb) >> 10;

				o[4 * x] = (uint8_t)(B < 0 ? 0 : B > 255 ? 255 : B);
				o[4 * x + 1] = (uint8_t)(G < 0 ? 0 : G > 255 ? 255 : G);
				o[4 * x + 2] = (uint8_t)(R < 0 ? 0 : R > 255 ? 255 : R);
				o[4 * x + 3] = 255;
			}
			continue;
		}
		uint8_t *oy = y + (size_t)r * y_stride;

		for (uint32_t x = 0; x < width; x++) {
			oy[x] = video_range ? nv12_y_video[sl[cols[x]]] : sl[cols[x]];
		}
		if ((r & 1) == 0) {
			uint8_t *ouv = uv + (size_t)(r / 2) * uv_stride;

			for (uint32_t x = 0; x < width; x += 2) {
				const uint32_t c = cols[x] & ~1u;

				ouv[x] = video_range ? nv12_c_video[sc[c]] : sc[c];
				ouv[x + 1] = video_range ? nv12_c_video[sc[c + 1]] : sc[c + 1];
			}
		}
	}
	free(cols);
}

static void
nv12_measure(const struct darwin_camera_frame *f, const uint8_t *src, struct isp_stats *s)
{
	const uint8_t *chroma = src + (size_t)f->stride * f->height;
	double sum[3] = { 0 };
	uint32_t n = 0;

	memset(s, 0, sizeof(*s));
	for (uint32_t r = 0; r < f->height; r += 16) {
		for (uint32_t x = 0; x < f->width; x += 16) {
			const int32_t Y = src[(size_t)r * f->stride + x], cb = chroma[(size_t)(r / 2) * f->stride + x] - 128;
			const int32_t cr = chroma[(size_t)(r / 2) * f->stride + x + 1] - 128;
			const int32_t R = Y + ((1436 * cr) >> 10), G = Y - ((352 * cb + 731 * cr) >> 10), B = Y + ((1815 * cb) >> 10);
			const int32_t bin = Y * WHITE / 255 / 16;

			sum[0] += R < 0 ? 0 : R > 255 ? 255 : R;
			sum[1] += G < 0 ? 0 : G > 255 ? 255 : G;
			sum[2] += B < 0 ? 0 : B > 255 ? 255 : B;
			s->hist[bin < 64 ? bin : 63]++;
			n++;
		}
	}
	for (int c = 0; c < 3 && n > 0; c++) {
		s->mean[c] = sum[c] / n * WHITE / 255;
	}
	s->cells = n;
	for (uint32_t above = 0, b = 64; b-- > 0;) {
		above += s->hist[b];
		if ((uint64_t)above * 100 >= n) {
			s->bright = (double)b * 16;
			break;
		}
	}
}

/* where red and blue are in a cell (0 top left, 1 top right, 2 bottom left, 3 bottom right) */
static void
cell_places(uint32_t bayer, int *r, int *b)
{
	static const int red[4] = { 0, 1, 2, 3 }, blue[4] = { 3, 2, 1, 0 };

	*r = red[bayer & 3];
	*b = blue[bayer & 3];
}

/* the four values of the cell at cx of the pair of lines from `top' (above black, 0 and up) */
static inline void
cell(const uint8_t *top, size_t stride, uint32_t cx, int v[4])
{
	const uint8_t *g0 = top + (size_t)(cx >> 1) * 5, *g1 = g0 + stride;
	unsigned o = (cx & 1) * 2;

	v[0] = (g0[o] << 2 | (g0[4] >> (o * 2) & 3)) - 64;
	v[1] = (g0[o + 1] << 2 | (g0[4] >> (o * 2 + 2) & 3)) - 64;
	v[2] = (g1[o] << 2 | (g1[4] >> (o * 2) & 3)) - 64;
	v[3] = (g1[o + 1] << 2 | (g1[4] >> (o * 2 + 2) & 3)) - 64;
	for (int i = 0; i < 4; i++) {
		v[i] = v[i] < 0 ? 0 : v[i];
	}
}

float
isp_sharpness(const struct darwin_camera_frame *f, const uint8_t *raw, float x0, float y0, float x1, float y1, float *level)
{
	enum { BLOCK = 4, MAX_BLOCKS = 512 };
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2;
	uint32_t cx0 = (uint32_t)(x0 * cells_w), cx1 = (uint32_t)(x1 * cells_w), cy0 = (uint32_t)(y0 * cells_h),
	    cy1 = (uint32_t)(y1 * cells_h);
	float above[MAX_BLOCKS], here[MAX_BLOCKS];
	double steps = 0, sum = 0;
	uint32_t blocks_w, rows = 0, n = 0;
	int r, b;

	cell_places(f->bayer, &r, &b);
	cx1 = cx1 > cells_w ? cells_w : cx1;
	cy1 = cy1 > cells_h ? cells_h : cy1;
	blocks_w = cx1 > cx0 ? (cx1 - cx0) / BLOCK : 0;
	blocks_w = blocks_w > MAX_BLOCKS ? MAX_BLOCKS : blocks_w;
	/*
	 * Green's mean over blocks of 4x4 cells, and the squares of the steps between neighbouring
	 * blocks: a cell's own noise is a quarter of itself in a block's mean, and the picture's edges are
	 * not -- in the dark, at 32x and more, the steps from cell to cell were the noise's alone and the
	 * focus went wherever it liked.
	 */
	for (uint32_t by = cy0; by + BLOCK <= cy1; by += BLOCK, rows++) {
		for (uint32_t bx = 0; bx < blocks_w; bx++) {
			uint32_t g = 0;

			for (uint32_t cy = by; cy < by + BLOCK; cy++) {
				const uint8_t *top = raw + (size_t)cy * 2 * f->stride;

				for (uint32_t cx = cx0 + bx * BLOCK; cx < cx0 + bx * BLOCK + BLOCK; cx++) {
					int v[4];

					cell(top, f->stride, cx, v);
					for (int i = 0; i < 4; i++) {
						g += i != r && i != b ? (uint32_t)v[i] : 0;
					}
				}
			}
			here[bx] = g / (2.0f * BLOCK * BLOCK);
			sum += here[bx];
			n++;
			if (bx > 0) {
				steps += (here[bx] - here[bx - 1]) * (here[bx] - here[bx - 1]);
			}
			if (rows > 0) {
				steps += (here[bx] - above[bx]) * (here[bx] - above[bx]);
			}
		}
		memcpy(above, here, sizeof(float) * blocks_w);
	}
	double mean = n ? sum / n : 0;

	if (level != NULL) {
		*level = (float)mean;
	}
	return mean > 0 ? (float)(steps / n / (mean * mean)) : 0;
}

static inline void lsc_at(const struct isp *isp, float u, float v, float g[3]);

void
isp_measure(const struct isp *isp, const struct darwin_camera_frame *f, const uint8_t *raw, struct isp_stats *s)
{
	if (f->format == DARWIN_CAMERA_NV12) {
		nv12_measure(f, raw, s);
		return;
	}
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2;
	double sum[3] = { 0, 0, 0 }, grey[2] = { 0, 0 }, neutral[2] = { 0, 0 };
	float gains[3] = { 1, 1, 1 };
	int r, b;

	memset(s, 0, sizeof(*s));
	cell_places(f->bayer, &r, &b);
	/* (every 8th cell of every 8th pair of lines: 23 000 of the wide camera's 4000x3000, plenty for the levels and the
	 * white balance; every 4th took 4 ms of each frame on the phone, 28.11) */
	for (uint32_t cy = 0; cy < cells_h; cy += 8) {
		const uint8_t *top = raw + (size_t)cy * 2 * f->stride;
		float v_pos = cells_h > 1 ? (float)cy / (cells_h - 1) : 0;

		for (uint32_t cx = 0; cx < cells_w; cx += 8) {
			int v[4], g = 0, top_v = 0;

			cell(top, f->stride, cx, v);
			for (int i = 0; i < 4; i++) {
				g += i != r && i != b ? v[i] : 0;
				top_v = v[i] > top_v ? v[i] : top_v;
			}
			g /= 2;
			sum[0] += v[r];
			sum[1] += g;
			sum[2] += v[b];
			/*
			 * The white balance leaves out a cell with a colour near white -- a lamp, a screen:
			 * green, the most sensitive, stops there first and the cell would count as magenta --
			 * and one near black, where noise cut off at the black level is all there is.
			 */
			if (top_v < WHITE * 9 / 10 && g >= 24) {
				float cr = (float)v[r], cg = (float)g, cb = (float)v[b];

				/*
				 * As the picture will have it: the lens shading raises the corners several times, and
				 * the light there counts for that much more than in the frame as it comes.
				 */
				if (isp != NULL && isp->lsc.on) {
					lsc_at(isp, cells_w > 1 ? (float)cx / (cells_w - 1) : 0, v_pos, gains);
					cr *= gains[0];
					cg *= gains[1];
					cb *= gains[2];
				}
				/*
				 * Each cell's colour, not its light: summed, a lamp or a screen in the picture -- tens of
				 * times brighter than the room it is in -- would have the white balance to itself, and
				 * the room would be left the colour of its light.
				 */
				grey[0] += cr / cg;
				grey[1] += cb / cg;
				s->grey_cells++;
				/*
				 * Grey, or within a third of it in red and blue, with the white balance as it is: what
				 * the white balance should make grey, without the coloured things around it (the
				 * colour matrix makes any mistake in it twice as plain).
				 */
				if (isp != NULL) {
					float wr = cr * isp->wb[0] / cg, wb = cb * isp->wb[2] / cg;

					if (wr > 0.75f && wr < 1.33f && wb > 0.75f && wb < 1.33f) {
						neutral[0] += cr / cg;
						neutral[1] += cb / cg;
						s->neutral_cells++;
					}
				}
			}
			s->hist[g >> 4 > 63 ? 63 : g >> 4]++;
			s->cells++;
		}
	}
	for (int c = 0; c < 3; c++) {
		s->mean[c] = s->cells ? sum[c] / s->cells : 0;
	}
	for (int c = 0; c < 2; c++) {
		s->grey[c] = s->grey_cells ? grey[c] / s->grey_cells : 0;
		s->neutral[c] = s->neutral_cells ? neutral[c] / s->neutral_cells : 0;
	}
	for (int i = 63, above = 0; i >= 0; i--) {
		above += s->hist[i];
		if (above * 100 >= (int)s->cells) {
			s->bright = i * 16 + 8;
			break;
		}
	}
}

/*
 * Green's mean towards 15 % of white, unless that would put 1 % of the picture into white. The
 * exposure, longest first: the frame's lines at the shortest frame, then gain to 16x, then frames up
 * to max_frame_lines, then gain to the most; beyond that, digital gain (up to 4x).
 */
bool
isp_ae(struct isp *isp, const struct darwin_camera_frame *f, const struct isp_stats *s, struct darwin_camera_command *c)
{
	if (f->format == DARWIN_CAMERA_NV12) {
		return false;   /* (Android's own auto exposure) */
	}
	double now = (double)f->exposure_lines * f->gain / f->gain_unity * isp->digital, ratio, want;
	double target = 0.15 * WHITE, mean = s->mean[1] * isp->digital > 0.5 ? s->mean[1] * isp->digital : 0.5;
	double bright = s->bright * isp->digital;
	uint32_t fast = f->frame_lines_min - f->margin, longest = isp->max_frame_lines ? isp->max_frame_lines : 2 * f->frame_lines_min;
	uint32_t lines, gain, frame_lines = 0;
	double digital = 1;

	if (isp->asked && (f->exposure_lines != isp->asked_lines || f->gain != isp->asked_gain)) {
		return false;                   /* (the last change not in the frames yet) */
	}
	/* (the measured levels are the sensor's: digital gain is applied to the picture only) */
	ratio = target / mean;
	if (bright * ratio > 0.9 * WHITE && bright > 0) {
		ratio = 0.9 * WHITE / bright > target / mean * 0.5 ? 0.9 * WHITE / bright : target / mean * 0.5;
	}
	ratio = ratio < 0.25 ? 0.25 : ratio > 4 ? 4 : ratio;
	if (ratio > 0.94 && ratio < 1.06) {
		return false;
	}
	want = now * pow(ratio, 0.7);
	if (want <= fast) {
		lines = want < 4 ? 4 : (uint32_t)want;
		gain = f->gain_unity;
	} else if (want <= (double)fast * 16) {
		lines = fast;
		gain = (uint32_t)(want / fast * f->gain_unity);
		/*
		 * (held to the sensor's most: a sensor whose most is under 16x -- 15.5x on two of them -- is held there by the
		 * kernel, and the frames' gain would never again be what was asked: the exposure would stop for good)
		 */
		gain = gain > f->gain_max ? f->gain_max : gain;
	} else {
		lines = (uint32_t)(want / 16);
		lines = lines > longest - f->margin ? longest - f->margin : lines < fast ? fast : lines;
		frame_lines = lines + f->margin;
		double g = want / lines;

		if (g > (double)f->gain_max / f->gain_unity) {
			digital = g / ((double)f->gain_max / f->gain_unity);
			digital = digital > 4 ? 4 : digital;
			g = (double)f->gain_max / f->gain_unity;
		}
		gain = (uint32_t)(g * f->gain_unity);
	}
	isp->digital = (float)digital;
	isp->asked_lines = lines;
	isp->asked_gain = gain;
	isp->asked_frame_lines = frame_lines;
	isp->asked = true;
	memset(c, 0, sizeof(*c));
	c->command = DARWIN_CAMERA_EXPOSURE;
	c->a = lines;
	c->b = gain;
	c->c = frame_lines;
	return true;
}

/*
 * The point of the reference lights' line nearest a light seen as red over green rg and blue over
 * green bg, on their logarithms: where along it (segment i and how far into it, 0 to 1).
 */
static void
on_reference_line(const struct isp_tuning *t, float rg, float bg, uint32_t *segment, float *along)
{
	float x = logf(rg), y = logf(bg), best = INFINITY;

	*segment = 0;
	*along = 0;
	for (uint32_t i = 0; i + 1 < t->refs; i++) {
		float x0 = logf(t->ref[i][0]), y0 = logf(t->ref[i][1]), dx = logf(t->ref[i + 1][0]) - x0,
		    dy = logf(t->ref[i + 1][1]) - y0, length = dx * dx + dy * dy;
		float u = length > 0 ? ((x - x0) * dx + (y - y0) * dy) / length : 0, d;

		u = u < 0 ? 0 : u > 1 ? 1 : u;
		d = (x0 + u * dx - x) * (x0 + u * dx - x) + (y0 + u * dy - y) * (y0 + u * dy - y);
		if (d < best) {
			best = d;
			*segment = i;
			*along = u;
		}
	}
}

float
isp_cct(const struct isp *isp)
{
	const struct isp_tuning *t = isp->tuning;
	uint32_t i;
	float u;

	if (t == NULL || t->refs < 2 || isp->wb[0] <= 0 || isp->wb[2] <= 0) {
		return 0;
	}
	on_reference_line(t, 1 / isp->wb[0], 1 / isp->wb[2], &i, &u);
	return t->ref[i][2] + u * (t->ref[i + 1][2] - t->ref[i][2]);
}

void
isp_awb(struct isp *isp, const struct isp_stats *s)
{
	/*
	 * The nearly grey cells, when there are enough of them (1 in 32); else every cell neither near
	 * white nor near black, when there are enough of those (1 in 16); else every cell's light.
	 */
	float r, b;

	if (s->neutral_cells * 32 >= s->cells && s->neutral[0] > 0.01 && s->neutral[1] > 0.01) {
		r = (float)(1 / s->neutral[0]);
		b = (float)(1 / s->neutral[1]);
	} else if (s->grey_cells * 16 >= s->cells && s->grey[0] > 0.01 && s->grey[1] > 0.01) {
		r = (float)(1 / s->grey[0]);
		b = (float)(1 / s->grey[1]);
	} else if (s->mean[0] >= 2 && s->mean[1] >= 2 && s->mean[2] >= 2) {
		r = (float)(s->mean[1] / s->mean[0]);
		b = (float)(s->mean[1] / s->mean[2]);
	} else {
		return;
	}

	/*
	 * Onto the line of the reference lights: a scene's own colours pull grey world off it -- a pink
	 * screen, a green wall -- and off it is what shows as green or magenta, while along it is a
	 * warmer or colder white. (The wide camera under a warm white LED: grey world of the room with a
	 * screen in it 15 % short in both red and blue, the light measured on a white sheet; kept to the
	 * line, 2 % off.)
	 */
	if (isp->tuning != NULL && isp->tuning->refs >= 2) {
		const struct isp_tuning *t = isp->tuning;
		uint32_t i;
		float u;

		on_reference_line(t, 1 / r, 1 / b, &i, &u);
		r = 1 / expf(logf(t->ref[i][0]) + u * (logf(t->ref[i + 1][0]) - logf(t->ref[i][0])));
		b = 1 / expf(logf(t->ref[i][1]) + u * (logf(t->ref[i + 1][1]) - logf(t->ref[i][1])));
	}
	r = r < 0.5f ? 0.5f : r > 4 ? 4 : r;
	b = b < 0.5f ? 0.5f : b > 4 ? 4 : b;
	isp->wb[0] = isp->wb[0] * 0.9f + r * 0.1f;
	isp->wb[2] = isp->wb[2] * 0.9f + b * 0.1f;
}

/* the part of the sensor's cells the picture shows: its middle, in the picture's proportions, 1/zoom of it each way */
static void
crop(const struct isp *isp, const struct darwin_camera_frame *f, uint32_t width, uint32_t height, uint32_t *x0, uint32_t *y0,
    uint32_t *cw, uint32_t *ch)
{
	uint32_t w = f->width / 2, h = f->height / 2;
	float zoom = isp->zoom < 1 ? 1 : isp->zoom;

	if ((uint64_t)width * h > (uint64_t)height * w) {
		*cw = w;
		*ch = (uint32_t)((uint64_t)w * height / width);
	} else {
		*ch = h;
		*cw = (uint32_t)((uint64_t)h * width / height);
	}
	*cw = (uint32_t)(*cw / zoom) < 2 ? 2 : (uint32_t)(*cw / zoom);
	*ch = (uint32_t)(*ch / zoom) < 2 ? 2 : (uint32_t)(*ch / zoom);
	*x0 = (w - *cw) / 2;
	*y0 = (h - *ch) / 2;
}

void
isp_set_ccm(struct isp *isp, const float m[9])
{
	for (int i = 0; i < 9; i++) {
		isp->ccm[i / 3][i % 3] = m[i];
	}
}

/*
 * The colour matrix with the white balance's and AE's gains folded in, in the gamma table's steps
 * (per 10-bit step above black): out[c] = sum over j of m[c][j] * value[j] (each value lens-shaded).
 */
struct pipe {
	float           m[3][3];
	bool            identity;
};

static void
pipe_init(const struct isp *isp, struct pipe *p)
{
	p->identity = true;
	for (int c = 0; c < 3; c++) {
		for (int j = 0; j < 3; j++) {
			p->m[c][j] = isp->ccm[c][j] * isp->wb[j] * isp->digital * (LUT_WHITE / (float)WHITE);
			p->identity = p->identity && (c == j ? isp->ccm[c][j] == 1 : isp->ccm[c][j] == 0);
		}
	}
}

static inline uint8_t
curve(const struct isp *isp, float v)
{
	int i = (int)(v + 0.5f);

	return isp->gamma[i < 0 ? 0 : i > 4095 ? 4095 : i];
}

static inline void
pixel(const struct isp *isp, const struct pipe *p, float r, float g, float b, uint8_t *rgb)
{
	if (p->identity) {
		rgb[0] = curve(isp, r * p->m[0][0]);
		rgb[1] = curve(isp, g * p->m[1][1]);
		rgb[2] = curve(isp, b * p->m[2][2]);
		return;
	}
	rgb[0] = curve(isp, p->m[0][0] * r + p->m[0][1] * g + p->m[0][2] * b);
	rgb[1] = curve(isp, p->m[1][0] * r + p->m[1][1] * g + p->m[1][2] * b);
	rgb[2] = curve(isp, p->m[2][0] * r + p->m[2][1] * g + p->m[2][2] * b);
}

/* the lens shading's gains at (u, v), 0 to 1 across the sensor */
static inline void
lsc_at(const struct isp *isp, float u, float v, float g[3])
{
	float gx = u * (LSC_W - 1), gy = v * (LSC_H - 1);
	int x = (int)gx, y = (int)gy;

	x = x < 0 ? 0 : x > LSC_W - 2 ? LSC_W - 2 : x;
	y = y < 0 ? 0 : y > LSC_H - 2 ? LSC_H - 2 : y;
	float fx = gx - x, fy = gy - y;

	for (int c = 0; c < 3; c++) {
		const float (*t)[LSC_W] = isp->lsc.gain[c];

		g[c] = (t[y][x] * (1 - fx) + t[y][x + 1] * fx) * (1 - fy) + (t[y + 1][x] * (1 - fx) + t[y + 1][x + 1] * fx) * fy;
	}
}

/* one line of the picture as 8-bit R, G, B */
static void
render_line(const struct isp *isp, const struct darwin_camera_frame *f, const uint8_t *raw, uint32_t width, uint32_t height,
    uint32_t row, uint8_t *rgb)
{
	uint32_t x0, y0, cw, ch, cells_w = f->width / 2, cells_h = f->height / 2;
	int r, b;
	struct pipe p;

	crop(isp, f, width, height, &x0, &y0, &cw, &ch);
	cell_places(f->bayer, &r, &b);
	pipe_init(isp, &p);
	if (isp->turned) {
		row = height - 1 - row;         /* (and each line from its end, below) */
	}
	if (cw < width && ch < height) {
		/*
		 * Magnified (the zoom): each pixel between the four cells around it. The nearest cell blown up
		 * to a square of pixels showed every cell's own colour, its noise and the colours a 2x2 cell
		 * gets wrong at an edge, as coloured dots.
		 */
		float fy = y0 + (row + 0.5f) * ch / height - 0.5f, ty, v_at;
		uint32_t cy0 = fy < 0 ? 0 : (uint32_t)fy, cy1;

		cy0 = cy0 > cells_h - 1 ? cells_h - 1 : cy0;
		cy1 = cy0 + 1 > cells_h - 1 ? cells_h - 1 : cy0 + 1;
		ty = fy < (float)cy0 ? 0 : fy - cy0;
		v_at = cells_h > 1 ? (float)cy0 / (cells_h - 1) : 0;
		const uint8_t *t0 = raw + (size_t)cy0 * 2 * f->stride, *t1 = raw + (size_t)cy1 * 2 * f->stride;
		float gains[3] = { 1, 1, 1 };

		for (uint32_t x = 0; x < width; x++) {
			float fx = x0 + (x + 0.5f) * cw / width - 0.5f, tx, c[3] = { 0, 0, 0 };
			uint32_t cx0 = fx < 0 ? 0 : (uint32_t)fx, cx1;

			cx0 = cx0 > cells_w - 1 ? cells_w - 1 : cx0;
			cx1 = cx0 + 1 > cells_w - 1 ? cells_w - 1 : cx0 + 1;
			tx = fx < (float)cx0 ? 0 : fx - cx0;
			for (int k = 0; k < 4; k++) {
				int v[4];
				float w = (k & 1 ? tx : 1 - tx) * (k & 2 ? ty : 1 - ty);

				cell(k & 2 ? t1 : t0, f->stride, k & 1 ? cx1 : cx0, v);
				c[0] += w * v[r];
				c[2] += w * v[b];
				for (int j = 0; j < 4; j++) {
					c[1] += j != r && j != b ? w * v[j] * 0.5f : 0;
				}
			}
			if (isp->lsc.on) {
				lsc_at(isp, cells_w > 1 ? (float)cx0 / (cells_w - 1) : 0, v_at, gains);
			}
			pixel(isp, &p, c[0] * gains[0], c[1] * gains[1], c[2] * gains[2], rgb + 3 * (isp->turned ? width - 1 - x : x));
		}
		return;
	}
	uint32_t cy = y0 + (uint32_t)((uint64_t)row * ch / height);
	const uint8_t *top = raw + (size_t)cy * 2 * f->stride;
	uint64_t step = ((uint64_t)cw << 16) / width, at = (uint64_t)x0 << 16;
	float v_pos = cells_h > 1 ? (float)cy / (cells_h - 1) : 0, gains[3] = { 1, 1, 1 };

	for (uint32_t x = 0; x < width; x++, at += step) {
		uint32_t cx = (uint32_t)(at >> 16);
		int v[4], g = 0;

		cell(top, f->stride, cx, v);
		for (int j = 0; j < 4; j++) {
			g += j != r && j != b ? v[j] : 0;
		}
		if (isp->lsc.on) {
			lsc_at(isp, cells_w > 1 ? (float)cx / (cells_w - 1) : 0, v_pos, gains);
		}
		pixel(isp, &p, v[r] * gains[0], g * 0.5f * gains[1], v[b] * gains[2], rgb + 3 * (isp->turned ? width - 1 - x : x));
	}
}

/*
 * Two lines of 8-bit R, G, B as NV12 (BT.601's matrix, which CoreVideo's 420f and 420v and
 * userland/components/camera/tools/camraw.py take): each pixel's Y (y1 NULL: the second line has none, the picture's last of an
 * odd height), each 2x2's Cb and Cr from the sum of its four. The coefficients in 1/65536ths, video
 * range's scaled to its 219 steps of luma (16 to 235) and 224 of chroma (16 to 240); every value
 * rounded to the nearest step, so that the primaries come back within one step of 0 and 255 (red's and
 * blue's cannot be exact: no 8-bit Y, Cb, Cr is both).
 */
static void
nv12_pair(const uint8_t *rgb0, const uint8_t *rgb1, uint32_t width, uint8_t *y0_out, uint8_t *y1_out, uint8_t *uv_out, bool video_range)
{
	static const int32_t full[9] = { 19595, 38470, 7471, -11058, -21710, 32768, 32768, -27439, -5329 };
	static const int32_t video[9] = { 16829, 33039, 6416, -9714, -19070, 28784, 28784, -24103, -4681 };
	const int32_t *k = video_range ? video : full;
	int32_t oy = (video_range ? 16 << 16 : 0) + (1 << 15);
	/* (into lines of our own, then each into the picture in one copy: the picture's IOSurface, written a byte at a time,
	 * was six times as slow as ordinary memory -- render_nv12_nearest()) */
	uint8_t ly0[8192], ly1[8192], luv[8192 + 2];
	uint8_t *y0 = ly0, *y1 = y1_out != NULL ? ly1 : NULL, *uv = luv;

	if (width > 8192) {
		return;
	}
	for (int l = 0; l < 2; l++) {
		const uint8_t *p = l ? rgb1 : rgb0;
		uint8_t *out = l ? y1 : y0;

		for (uint32_t x = 0; out != NULL && x < width; x++, p += 3) {
			out[x] = (uint8_t)((k[0] * p[0] + k[1] * p[1] + k[2] * p[2] + oy) >> 16);
		}
	}
	for (uint32_t x = 0; x < width; x += 2) {
		uint32_t x1 = x + 1 < width ? x + 1 : x;
		int32_t R = rgb0[3 * x] + rgb0[3 * x1] + rgb1[3 * x] + rgb1[3 * x1];
		int32_t G = rgb0[3 * x + 1] + rgb0[3 * x1 + 1] + rgb1[3 * x + 1] + rgb1[3 * x1 + 1];
		int32_t B = rgb0[3 * x + 2] + rgb0[3 * x1 + 2] + rgb1[3 * x + 2] + rgb1[3 * x1 + 2];
		/*
		 * (the sums are four pixels': 18 bits off, with 128 added and just under half a step to round;
		 * a tie goes down, so that chroma's -127.5, a full colour's, comes out 0 as its +127.5 does 255)
		 */
		int32_t cb = (k[3] * R + k[4] * G + k[5] * B + (128 << 18) + (1 << 17) - 1) >> 18;
		int32_t cr = (k[6] * R + k[7] * G + k[8] * B + (128 << 18) + (1 << 17) - 1) >> 18;

		uv[x] = (uint8_t)(cb < 0 ? 0 : cb > 255 ? 255 : cb);
		uv[x + 1] = (uint8_t)(cr < 0 ? 0 : cr > 255 ? 255 : cr);
	}
	memcpy(y0_out, ly0, width);
	if (y1_out != NULL) {
		memcpy(y1_out, ly1, width);
	}
	memcpy(uv_out, luv, (width + 1) & ~1u);
}

/*
 * The moving picture the quick way: the same picture as render_line() and nv12_pair() make of the
 * nearest cell for each pixel (the picture no larger than the crop's cells), in whole numbers and in
 * one pass. What render_line() worked out again for every pixel -- the cell's place, the lens
 * shading's bilinear gains, the colour matrix in floats -- is worked out once: each column's cell and
 * place in the lens shading's grid for all the rows, each row's line of the grid for its pixels, the
 * matrix with everything folded in as 1/256ths. At 1654x1240 the preview took 88 ms a frame this way
 * round on four cores, 9 frames a second (logs: camera "timing:" lines, 28.11). False when it does not
 * apply (a magnified picture: render_line()'s bilinear way).
 */
static bool
render_nv12_nearest(const struct isp *isp, const struct darwin_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range)
{
	static const int32_t full[9] = { 19595, 38470, 7471, -11058, -21710, 32768, 32768, -27439, -5329 };
	static const int32_t video[9] = { 16829, 33039, 6416, -9714, -19070, 28784, 28784, -24103, -4681 };
	const int32_t *k = video_range ? video : full;
	const int32_t oy = (video_range ? 16 << 16 : 0) + (1 << 15);
	uint32_t x0, y0, cw, ch, cells_w = f->width / 2, cells_h = f->height / 2;
	int r, b, g1 = -1, g2 = -1;
	struct pipe p;
	int32_t m[3][3];

	crop(isp, f, width, height, &x0, &y0, &cw, &ch);
	if ((cw < width && ch < height) || width == 0 || width > 8192 || cells_w < 2 || cells_h < 2) {
		return false;
	}
	cell_places(f->bayer, &r, &b);
	for (int j = 0; j < 4; j++) {
		if (j != r && j != b) {
			if (g1 < 0) {
				g1 = j;
			} else {
				g2 = j;
			}
		}
	}
	pipe_init(isp, &p);
	for (int c = 0; c < 3; c++) {
		for (int j = 0; j < 3; j++) {
			float v = p.m[c][j] * 256;

			m[c][j] = (int32_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v + (v < 0 ? -0.5f : 0.5f));
		}
	}

	uint8_t yline[2][8192], uvline[8192 + 2];

	/* each column of the picture (in its order: turned, from the frame's other end): its cell, the shading's place */
	uint32_t *col_byte = malloc(sizeof(uint32_t) * width);
	uint8_t *col_o = malloc(width), *col_seg = malloc(width);
	uint16_t *col_fx = malloc(sizeof(uint16_t) * width);
	if (col_byte == NULL || col_o == NULL || col_seg == NULL || col_fx == NULL) {
		free(col_byte), free(col_o), free(col_seg), free(col_fx);
		return false;
	}
	uint64_t step = ((uint64_t)cw << 16) / width;
	for (uint32_t x = 0; x < width; x++) {
		uint32_t xs = isp->turned ? width - 1 - x : x, cx = (uint32_t)((((uint64_t)x0 << 16) + xs * step) >> 16);
		float gx = (float)cx / (cells_w - 1) * (LSC_W - 1);
		int seg = (int)gx;

		cx = cx > cells_w - 1 ? cells_w - 1 : cx;
		col_byte[x] = (cx >> 1) * 5;
		col_o[x] = (uint8_t)((cx & 1) * 2);
		seg = seg < 0 ? 0 : seg > LSC_W - 2 ? LSC_W - 2 : seg;
		col_seg[x] = (uint8_t)seg;
		col_fx[x] = (uint16_t)((gx - seg) * 4096 > 4096 ? 4096 : (gx - seg) * 4096);
	}

	for (uint32_t row = first_row & ~1u; row < end_row && row < height; row += 2) {
		bool second = row + 1 < height;
		const uint8_t *top[2];
		int32_t rg[2][3][LSC_W];
		/*
		 * Into lines of our own first, then each line into the picture in one copy: the picture is an IOSurface the
		 * graph's pool made for the GPU, and its pixels, written a byte at a time, took six times as long as the same
		 * work into ordinary memory -- 195 ms of processor a frame in cameracaptured against 31 alone (28.11)
		 */
		uint8_t *yo[2] = { yline[0], second ? yline[1] : NULL };
		uint8_t *uvo = uvline;

		for (int l = 0; l < 2; l++) {
			uint32_t rr = second || l == 0 ? row + l : row, rs = isp->turned ? height - 1 - rr : rr;
			uint32_t cy = y0 + (uint32_t)((uint64_t)rs * ch / height);

			cy = cy > cells_h - 1 ? cells_h - 1 : cy;
			top[l] = raw + (size_t)cy * 2 * f->stride;
			/* the shading's grid along this row: its gains in 1/4096ths at each of the grid's columns */
			float gy = (float)cy / (cells_h - 1) * (LSC_H - 1);
			int sy = (int)gy;

			sy = sy < 0 ? 0 : sy > LSC_H - 2 ? LSC_H - 2 : sy;
			float fy = gy - sy;
			for (int c = 0; c < 3; c++) {
				for (int kx = 0; kx < LSC_W; kx++) {
					float g = isp->lsc.on ? isp->lsc.gain[c][sy][kx] * (1 - fy) + isp->lsc.gain[c][sy + 1][kx] * fy : 1;

					rg[l][c][kx] = (int32_t)(g * 4096 + 0.5f);
				}
			}
		}
		int32_t sum[3] = { 0, 0, 0 };
		for (uint32_t x = 0; x < width; x++) {
			const uint32_t cb = col_byte[x], o = col_o[x], seg = col_seg[x], fx = col_fx[x];

			for (int l = 0; l < 2; l++) {
				const uint8_t *g0 = top[l] + cb, *gl = g0 + f->stride;
				int v[4];

				v[0] = (g0[o] << 2 | (g0[4] >> (o * 2) & 3)) - 64;
				v[1] = (g0[o + 1] << 2 | (g0[4] >> (o * 2 + 2) & 3)) - 64;
				v[2] = (gl[o] << 2 | (gl[4] >> (o * 2) & 3)) - 64;
				v[3] = (gl[o + 1] << 2 | (gl[4] >> (o * 2 + 2) & 3)) - 64;
				for (int i = 0; i < 4; i++) {
					v[i] = v[i] < 0 ? 0 : v[i];
				}
				const int32_t (*q)[LSC_W] = rg[l];
				int32_t gr = q[0][seg] + (((q[0][seg + 1] - q[0][seg]) * (int32_t)fx) >> 12);
				int32_t gg = q[1][seg] + (((q[1][seg + 1] - q[1][seg]) * (int32_t)fx) >> 12);
				int32_t gb = q[2][seg] + (((q[2][seg + 1] - q[2][seg]) * (int32_t)fx) >> 12);
				int32_t R = (v[r] * gr) >> 12, G = ((v[g1] + v[g2]) * gg) >> 13, B = (v[b] * gb) >> 12;
				uint8_t px[3];

				for (int c = 0; c < 3; c++) {
					int32_t o2 = (m[c][0] * R + m[c][1] * G + m[c][2] * B + 128) >> 8;

					px[c] = isp->gamma[o2 < 0 ? 0 : o2 > 4095 ? 4095 : o2];
				}
				if (yo[l] != NULL) {
					yo[l][x] = (uint8_t)((k[0] * px[0] + k[1] * px[1] + k[2] * px[2] + oy) >> 16);
				}
				/* (a picture of an odd height: its last line counted twice for the chroma, as nv12_pair() has it) */
				sum[0] += px[0];
				sum[1] += px[1];
				sum[2] += px[2];
			}
			if ((x & 1) == 1 || x + 1 == width) {
				if ((x & 1) == 0) {
					/* (an odd width: the last column counted twice) */
					sum[0] *= 2;
					sum[1] *= 2;
					sum[2] *= 2;
				}
				int32_t cbv = (k[3] * sum[0] + k[4] * sum[1] + k[5] * sum[2] + (128 << 18) + (1 << 17) - 1) >> 18;
				int32_t crv = (k[6] * sum[0] + k[7] * sum[1] + k[8] * sum[2] + (128 << 18) + (1 << 17) - 1) >> 18;
				uint32_t ux = x & ~1u;

				uvo[ux] = (uint8_t)(cbv < 0 ? 0 : cbv > 255 ? 255 : cbv);
				uvo[ux + 1] = (uint8_t)(crv < 0 ? 0 : crv > 255 ? 255 : crv);
				sum[0] = sum[1] = sum[2] = 0;
			}
		}
		memcpy(y + (size_t)row * y_stride, yline[0], width);
		if (second) {
			memcpy(y + (size_t)(row + 1) * y_stride, yline[1], width);
		}
		memcpy(uv + (size_t)(row / 2) * uv_stride, uvline, (width + 1) & ~1u);
	}
	free(col_byte), free(col_o), free(col_seg), free(col_fx);
	return true;
}

/*
 * The magnified picture the quick way (a zoom, or a sensor of fewer cells than the picture has pixels: the front
 * camera's 1152x864 into the preview's 1654x1240): render_line()'s magnified picture -- each pixel between the four
 * cells around it, the lens shading at the first of them -- in whole numbers. Each line of cells it needs is taken
 * apart once into its red, its two greens' sum and its blue, and kept while the next lines of the picture fall
 * between the same two; each column's two cells and its weight, and the shading's place, are worked out once. The
 * front camera's preview took 194 ms of processor a frame the long way round, 10.7 frames a second (28.11).
 */
static bool
render_nv12_bilinear(const struct isp *isp, const struct darwin_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range)
{
	static const int32_t full[9] = { 19595, 38470, 7471, -11058, -21710, 32768, 32768, -27439, -5329 };
	static const int32_t video[9] = { 16829, 33039, 6416, -9714, -19070, 28784, 28784, -24103, -4681 };
	const int32_t *k = video_range ? video : full;
	const int32_t oy = (video_range ? 16 << 16 : 0) + (1 << 15);
	uint32_t x0, y0, cw, ch, cells_w = f->width / 2, cells_h = f->height / 2;
	int r, b, g1 = -1, g2 = -1;
	struct pipe p;
	int32_t m[3][3];

	crop(isp, f, width, height, &x0, &y0, &cw, &ch);
	if (!(cw < width && ch < height) || width == 0 || width > 8192 || cells_w < 2 || cells_h < 2 || cells_w > 8192) {
		return false;
	}
	cell_places(f->bayer, &r, &b);
	for (int j = 0; j < 4; j++) {
		if (j != r && j != b) {
			if (g1 < 0) {
				g1 = j;
			} else {
				g2 = j;
			}
		}
	}
	pipe_init(isp, &p);
	for (int c = 0; c < 3; c++) {
		for (int j = 0; j < 3; j++) {
			float v = p.m[c][j] * 256;

			m[c][j] = (int32_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v + (v < 0 ? -0.5f : 0.5f));
		}
	}
	uint32_t *col0 = malloc(sizeof(uint32_t) * width * 2);
	uint16_t *col_t = malloc(sizeof(uint16_t) * width * 2);
	uint8_t *col_seg = malloc(width);
	int32_t *cells = malloc(sizeof(int32_t) * 3 * 4 * cells_w);       /* four lines of cells: R, G (the sum), B each */
	if (col0 == NULL || col_t == NULL || col_seg == NULL || cells == NULL) {
		free(col0), free(col_t), free(col_seg), free(cells);
		return false;
	}
	uint16_t *col_fx = col_t + width;
	uint32_t *col1 = col0 + width;
	for (uint32_t x = 0; x < width; x++) {
		uint32_t xs = isp->turned ? width - 1 - x : x;
		float fx = x0 + (xs + 0.5f) * cw / width - 0.5f, tx;
		uint32_t cx0 = fx < 0 ? 0 : (uint32_t)fx, cx1;

		cx0 = cx0 > cells_w - 1 ? cells_w - 1 : cx0;
		cx1 = cx0 + 1 > cells_w - 1 ? cells_w - 1 : cx0 + 1;
		tx = fx < (float)cx0 ? 0 : fx - cx0;
		col0[x] = cx0;
		col1[x] = cx1;
		col_t[x] = (uint16_t)(tx * 256 + 0.5f > 256 ? 256 : tx * 256 + 0.5f);
		float gx = (float)cx0 / (cells_w - 1) * (LSC_W - 1);
		int seg = (int)gx;

		seg = seg < 0 ? 0 : seg > LSC_W - 2 ? LSC_W - 2 : seg;
		col_seg[x] = (uint8_t)seg;
		col_fx[x] = (uint16_t)((gx - seg) * 4096 > 4096 ? 4096 : (gx - seg) * 4096);
	}
	/* the columns of cells any pixel reads */
	uint32_t lo = cells_w, hi = 0;
	for (uint32_t x = 0; x < width; x++) {
		lo = col0[x] < lo ? col0[x] : lo;
		hi = col1[x] > hi ? col1[x] : hi;
	}
	/* the lines of cells in each quarter of `cells': a pair of the picture's lines reads four at most */
	int32_t held[4] = { -1, -1, -1, -1 };
	uint8_t yline[2][8192], uvline[8192 + 2];

	for (uint32_t row = first_row & ~1u; row < end_row && row < height; row += 2) {
		bool second = row + 1 < height;
		int32_t sum[3] = { 0, 0, 0 };
		struct {
			const int32_t *a[3], *c[3];
			int32_t ty, rg[3][LSC_W];
		} L[2];
		uint32_t need[4];

		for (int l = 0; l < 2; l++) {
			uint32_t rr = second || l == 0 ? row + l : row, rs = isp->turned ? height - 1 - rr : rr;
			float fy = y0 + (rs + 0.5f) * ch / height - 0.5f, ty;
			uint32_t cy0 = fy < 0 ? 0 : (uint32_t)fy, cy1;

			cy0 = cy0 > cells_h - 1 ? cells_h - 1 : cy0;
			cy1 = cy0 + 1 > cells_h - 1 ? cells_h - 1 : cy0 + 1;
			ty = fy < (float)cy0 ? 0 : fy - cy0;
			L[l].ty = (int32_t)(ty * 256 + 0.5f > 256 ? 256 : ty * 256 + 0.5f);
			need[2 * l] = cy0;
			need[2 * l + 1] = cy1;
		}
		/* the four lines held, taken apart into quarters no line of this pair needs */
		for (int n = 0; n < 4; n++) {
			bool have = false;

			for (int q = 0; q < 4; q++) {
				have = have || held[q] == (int32_t)need[n];
			}
			if (have) {
				continue;
			}
			int slot = 0;
			for (int q = 0; q < 4; q++) {
				bool needed = false;

				for (int m2 = 0; m2 < 4; m2++) {
					needed = needed || held[q] == (int32_t)need[m2];
				}
				if (!needed) {
					slot = q;
					break;
				}
			}
			int32_t *R = cells + (size_t)slot * 3 * cells_w, *G = R + cells_w, *B = G + cells_w;
			const uint8_t *top = raw + (size_t)need[n] * 2 * f->stride;

			for (uint32_t cx = lo; cx <= hi; cx++) {
				int v[4];

				cell(top, f->stride, cx, v);
				R[cx] = v[r];
				G[cx] = v[g1] + v[g2];
				B[cx] = v[b];
			}
			held[slot] = (int32_t)need[n];
		}
		for (int l = 0; l < 2; l++) {
			for (int n = 0; n < 2; n++) {
				int slot = 0;

				for (int q = 0; q < 4; q++) {
					slot = held[q] == (int32_t)need[2 * l + n] ? q : slot;
				}
				int32_t *R = cells + (size_t)slot * 3 * cells_w;
				if (n == 0) {
					L[l].a[0] = R, L[l].a[1] = R + cells_w, L[l].a[2] = R + 2 * cells_w;
				} else {
					L[l].c[0] = R, L[l].c[1] = R + cells_w, L[l].c[2] = R + 2 * cells_w;
				}
			}
			uint32_t cy0 = need[2 * l];
			/* the shading along the first line of cells (render_line()'s v_at) */
			float gy = (float)cy0 / (cells_h - 1) * (LSC_H - 1);
			int sy = (int)gy;

			sy = sy < 0 ? 0 : sy > LSC_H - 2 ? LSC_H - 2 : sy;
			float fyl = gy - sy;
			for (int c = 0; c < 3; c++) {
				for (int kx = 0; kx < LSC_W; kx++) {
					float g = isp->lsc.on ? isp->lsc.gain[c][sy][kx] * (1 - fyl) + isp->lsc.gain[c][sy + 1][kx] * fyl : 1;

					L[l].rg[c][kx] = (int32_t)(g * 4096 + 0.5f);
				}
			}
		}
		for (uint32_t x = 0; x < width; x++) {
			const uint32_t c0 = col0[x], c1 = col1[x], seg = col_seg[x], fx = col_fx[x];
			const int32_t tx = col_t[x];

			for (int l = 0; l < 2; l++) {
				const int32_t ty = L[l].ty;
				int32_t v[3];
				uint8_t px[3];

				for (int c = 0; c < 3; c++) {
					const int32_t *A = L[l].a[c], *C = L[l].c[c];
					int32_t top = A[c0] * (256 - tx) + A[c1] * tx, bottom = C[c0] * (256 - tx) + C[c1] * tx;

					v[c] = (top * (256 - ty) + bottom * ty + (1 << 15)) >> 16;
				}
				const int32_t (*q)[LSC_W] = L[l].rg;
				int32_t gr = q[0][seg] + (((q[0][seg + 1] - q[0][seg]) * (int32_t)fx) >> 12);
				int32_t gg = q[1][seg] + (((q[1][seg + 1] - q[1][seg]) * (int32_t)fx) >> 12);
				int32_t gb = q[2][seg] + (((q[2][seg + 1] - q[2][seg]) * (int32_t)fx) >> 12);
				int32_t R = (v[0] * gr) >> 12, G = (v[1] * gg) >> 13, B = (v[2] * gb) >> 12;

				for (int c = 0; c < 3; c++) {
					int32_t o2 = (m[c][0] * R + m[c][1] * G + m[c][2] * B + 128) >> 8;

					px[c] = isp->gamma[o2 < 0 ? 0 : o2 > 4095 ? 4095 : o2];
				}
				if (l == 0 || second) {
					yline[l][x] = (uint8_t)((k[0] * px[0] + k[1] * px[1] + k[2] * px[2] + oy) >> 16);
				}
				sum[0] += px[0];
				sum[1] += px[1];
				sum[2] += px[2];
			}
			if ((x & 1) == 1 || x + 1 == width) {
				if ((x & 1) == 0) {
					sum[0] *= 2;
					sum[1] *= 2;
					sum[2] *= 2;
				}
				int32_t cbv = (k[3] * sum[0] + k[4] * sum[1] + k[5] * sum[2] + (128 << 18) + (1 << 17) - 1) >> 18;
				int32_t crv = (k[6] * sum[0] + k[7] * sum[1] + k[8] * sum[2] + (128 << 18) + (1 << 17) - 1) >> 18;
				uint32_t ux = x & ~1u;

				uvline[ux] = (uint8_t)(cbv < 0 ? 0 : cbv > 255 ? 255 : cbv);
				uvline[ux + 1] = (uint8_t)(crv < 0 ? 0 : crv > 255 ? 255 : crv);
				sum[0] = sum[1] = sum[2] = 0;
			}
		}
		memcpy(y + (size_t)row * y_stride, yline[0], width);
		if (second) {
			memcpy(y + (size_t)(row + 1) * y_stride, yline[1], width);
		}
		memcpy(uv + (size_t)(row / 2) * uv_stride, uvline, (width + 1) & ~1u);
	}
	free(col0), free(col_t), free(col_seg), free(cells);
	return true;
}

void
isp_render_nv12(const struct isp *isp, const struct darwin_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range)
{
	uint8_t line[2][3 * 8192];

	if (f->format == DARWIN_CAMERA_NV12) {
		nv12_render(isp, f, raw, y, y_stride, uv, uv_stride, NULL, 0, width, height, first_row, end_row, video_range);
		return;
	}
	if (width > 8192) {
		return;
	}
	if (!isp_reference && (render_nv12_nearest(isp, f, raw, y, y_stride, uv, uv_stride, width, height, first_row, end_row, video_range) ||
	    render_nv12_bilinear(isp, f, raw, y, y_stride, uv, uv_stride, width, height, first_row, end_row, video_range))) {
		return;
	}
	for (uint32_t row = first_row & ~1u; row < end_row && row < height; row += 2) {
		bool second = row + 1 < height;

		render_line(isp, f, raw, width, height, row, line[0]);
		render_line(isp, f, raw, width, height, second ? row + 1 : row, line[1]);
		nv12_pair(line[0], line[1], width, y + (size_t)row * y_stride, second ? y + (size_t)(row + 1) * y_stride : NULL,
		    uv + (size_t)(row / 2) * uv_stride, video_range);
	}
}

void
isp_render_bgra(const struct isp *isp, const struct darwin_camera_frame *f, const uint8_t *raw, uint8_t *out, size_t stride,
    uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row)
{
	uint8_t line[3 * 8192];

	if (f->format == DARWIN_CAMERA_NV12) {
		nv12_render(isp, f, raw, NULL, 0, NULL, 0, out, stride, width, height, first_row, end_row, false);
		return;
	}
	if (width > 8192) {
		return;
	}
	for (uint32_t row = first_row; row < end_row && row < height; row++) {
		uint8_t *o = out + (size_t)row * stride;

		render_line(isp, f, raw, width, height, row, line);
		for (uint32_t x = 0; x < width; x++) {
			o[4 * x] = line[3 * x + 2];
			o[4 * x + 1] = line[3 * x + 1];
			o[4 * x + 2] = line[3 * x];
			o[4 * x + 3] = 255;
		}
	}
}

/* ---- every pixel: bilinear demosaic -------------------------------------------------------------------- */

/* the colour of each site of a 2x2 cell (0 R, 1 G, 2 B), position y * 2 + x */
static void
cfa(uint32_t bayer, int colour[4])
{
	int r, b;

	cell_places(bayer, &r, &b);
	for (int i = 0; i < 4; i++) {
		colour[i] = i == r ? 0 : i == b ? 2 : 1;
	}
}

/* line y of the frame as values above black (y clamped into the frame) */
static void
unpack_line(const struct darwin_camera_frame *f, const uint8_t *raw, int y, int *out)
{
	y = y < 0 ? 0 : y >= (int)f->height ? (int)f->height - 1 : y;
	const uint8_t *line = raw + (size_t)y * f->stride;

	for (uint32_t x = 0; x + 3 < f->width + 3 && x < f->width; x += 4) {
		const uint8_t *g = line + (x >> 2) * 5;

		for (int i = 0; i < 4 && x + i < f->width; i++) {
			int v = (g[i] << 2 | (g[4] >> (i * 2) & 3)) - (int)f->black;

			out[x + i] = v < 0 ? 0 : v;
		}
	}
}

/* one line (y) at full size as 8-bit R, G, B, from the lines y - 1, y, y + 1 (l[0..2]) */
static void
full_line(const struct isp *isp, const struct darwin_camera_frame *f, const int *const l[3], uint32_t y, const int colour[4],
    const struct pipe *p, uint8_t *rgb)
{
	int w = (int)f->width;
	float v_pos = f->height > 1 ? (float)y / (f->height - 1) : 0, gains[3] = { 1, 1, 1 };

	for (int x = 0; x < w; x++) {
		float sum[3] = { 0, 0, 0 };
		int n[3] = { 0, 0, 0 };

		/* each colour: its own value where the site has it, else the mean of its sites in the 3x3 around */
		for (int dy = -1; dy <= 1; dy++) {
			const int *line = l[dy + 1];
			int yy = (int)y + dy;

			yy = yy < 0 ? 0 : yy >= (int)f->height ? (int)f->height - 1 : yy;
			for (int dx = -1; dx <= 1; dx++) {
				int xx = x + dx < 0 ? 0 : x + dx >= w ? w - 1 : x + dx;
				int c = colour[(yy & 1) * 2 + (xx & 1)];

				if (dx == 0 && dy == 0) {
					sum[c] = (float)line[xx] * 64;          /* (its own value wins over the neighbours') */
					n[c] = 64;
				} else if (n[c] < 64) {
					sum[c] += (float)line[xx];
					n[c]++;
				}
			}
		}
		if (isp->lsc.on) {
			lsc_at(isp, w > 1 ? (float)x / (w - 1) : 0, v_pos, gains);
		}
		pixel(isp, p, sum[0] / (n[0] ? n[0] : 1) * gains[0], sum[1] / (n[1] ? n[1] : 1) * gains[1],
		    sum[2] / (n[2] ? n[2] : 1) * gains[2], rgb + 3 * x);
	}
}

void
isp_render_full_nv12(const struct isp *isp, const struct darwin_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t first_row, uint32_t end_row, bool video_range)
{
	if (f->format == DARWIN_CAMERA_NV12) {
		struct isp whole = *isp;

		whole.zoom = 1;
		nv12_render(&whole, f, raw, y, y_stride, uv, uv_stride, NULL, 0, f->width, f->height, first_row, end_row, video_range);
		return;
	}
	uint32_t width = f->width;
	int colour[4];
	struct pipe p;
	/* (this call's own lines, given back at its end: see isp_render_still_nv12()) */
	int *lines[4], *unpacked = isp_frame_readable(f) ? malloc(sizeof(int) * 4 * (size_t)width) : NULL;
	uint8_t *rgb[2], *made = unpacked != NULL ? malloc(3 * 2 * (size_t)width) : NULL;

	if (made == NULL) {
		free(unpacked);
		return;
	}
	for (int i = 0; i < 4; i++) {
		lines[i] = unpacked + (size_t)i * width;
	}
	rgb[0] = made;
	rgb[1] = made + 3 * (size_t)width;
	cfa(f->bayer, colour);
	pipe_init(isp, &p);
	for (uint32_t row = first_row & ~1u; row < end_row && row < f->height; row += 2) {
		for (int i = 0; i < 4; i++) {
			unpack_line(f, raw, (int)row - 1 + i, lines[i]);
		}
		const int *const above[3] = { lines[0], lines[1], lines[2] }, *const below[3] = { lines[1], lines[2], lines[3] };

		bool second = row + 1 < f->height;

		full_line(isp, f, above, row, colour, &p, rgb[0]);
		full_line(isp, f, below, second ? row + 1 : row, colour, &p, rgb[1]);
		nv12_pair(rgb[0], rgb[1], width, y + (size_t)row * y_stride, second ? y + (size_t)(row + 1) * y_stride : NULL,
		    uv + (size_t)(row / 2) * uv_stride, video_range);
	}
	free(made);
	free(unpacked);
}

/* one line (y) of the sensor demosaiced, as 8-bit R, G, B (the unpacked lines around it in the call's l) */
static void
demosaic_row(const struct isp *isp, const struct darwin_camera_frame *f, const uint8_t *raw, uint32_t row, const int colour[4],
    const struct pipe *p, int *const l[3], uint8_t *rgb)
{
	for (int i = 0; i < 3; i++) {
		unpack_line(f, raw, (int)row - 1 + i, l[i]);
	}
	full_line(isp, f, (const int *const *)l, row, colour, p, rgb);
}

void
isp_render_still_nv12(const struct isp *isp, const struct darwin_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range)
{
	if (f->format == DARWIN_CAMERA_NV12) {
		nv12_render(isp, f, raw, y, y_stride, uv, uv_stride, NULL, 0, width, height, first_row, end_row, video_range);
		return;
	}
	uint32_t x0, y0, cw, ch, fw = f->width;
	int colour[4];
	struct pipe p;
	int32_t cached[2] = { -1, -1 };
	/*
	 * The lines this call works in, its own and given back at its end. They were kept from call to call in
	 * the thread, but the calls come on dispatch's worker threads, which come and go: each thread that ended
	 * left its 96 KB behind, a photograph's pieces at a time. Two allocations of a call are nothing beside
	 * the demosaic of its rows.
	 */
	int *lines[3], *unpacked = isp_frame_readable(f) && width > 0 ? malloc(sizeof(int) * 3 * (size_t)fw) : NULL;
	uint8_t *rows[2], *out[2], *made = unpacked != NULL ? malloc(3 * 2 * ((size_t)fw + width)) : NULL;

	if (made == NULL) {
		free(unpacked);
		return;
	}
	for (int i = 0; i < 3; i++) {
		lines[i] = unpacked + (size_t)i * fw;
	}
	rows[0] = made;
	rows[1] = made + 3 * (size_t)fw;
	out[0] = made + 3 * 2 * (size_t)fw;
	out[1] = out[0] + 3 * (size_t)width;
	crop(isp, f, width, height, &x0, &y0, &cw, &ch);
	cfa(f->bayer, colour);
	pipe_init(isp, &p);
	float sx_step = 2.0f * cw / width, sy_step = 2.0f * ch / height;

	for (uint32_t row = first_row & ~1u; row < end_row && row < height; row += 2) {
		for (int k = 0; k < 2; k++) {
			uint32_t r = row + k < height ? row + k : row, at = isp->turned ? height - 1 - r : r;
			float sy = 2.0f * y0 + (at + 0.5f) * sy_step - 0.5f, ty;
			uint32_t sy0 = sy < 0 ? 0 : (uint32_t)sy, sy1, slot[2];

			sy0 = sy0 > f->height - 1 ? f->height - 1 : sy0;
			sy1 = sy0 + 1 > f->height - 1 ? f->height - 1 : sy0 + 1;
			ty = sy < (float)sy0 ? 0 : sy - sy0;
			/* the two lines of the sensor it is between, demosaiced (kept from the line before where they are the same) */
			for (int n = 0; n < 2; n++) {
				uint32_t want = n ? sy1 : sy0;

				if (cached[0] == (int32_t)want || cached[1] == (int32_t)want) {
					slot[n] = cached[0] == (int32_t)want ? 0 : 1;
					continue;
				}
				/* (into the slot the other line does not need: sy0's for sy1, and sy1's kept for sy0) */
				slot[n] = n == 1 ? slot[0] ^ 1 : cached[0] == (int32_t)sy1 ? 1 : 0;
				demosaic_row(isp, f, raw, want, colour, &p, lines, rows[slot[n]]);
				cached[slot[n]] = (int32_t)want;
			}
			const uint8_t *a = rows[slot[0]], *b = rows[slot[1]];
			uint8_t *o = out[k];

			for (uint32_t x = 0; x < width; x++) {
				float sx = 2.0f * x0 + (x + 0.5f) * sx_step - 0.5f, tx;
				uint32_t sx0 = sx < 0 ? 0 : (uint32_t)sx, sx1;

				sx0 = sx0 > fw - 1 ? fw - 1 : sx0;
				sx1 = sx0 + 1 > fw - 1 ? fw - 1 : sx0 + 1;
				tx = sx < (float)sx0 ? 0 : sx - sx0;
				uint8_t *px = o + 3 * (isp->turned ? width - 1 - x : x);

				for (int c = 0; c < 3; c++) {
					float top = a[3 * sx0 + c] + tx * (a[3 * sx1 + c] - a[3 * sx0 + c]);
					float bottom = b[3 * sx0 + c] + tx * (b[3 * sx1 + c] - b[3 * sx0 + c]);

					px[c] = (uint8_t)(top + ty * (bottom - top) + 0.5f);
				}
			}
		}
		bool second = row + 1 < height;

		nv12_pair(out[0], out[1], width, y + (size_t)row * y_stride, second ? y + (size_t)(row + 1) * y_stride : NULL,
		    uv + (size_t)(row / 2) * uv_stride, video_range);
	}
	free(made);
	free(unpacked);
}

/* ---- lens shading from a flat field --------------------------------------------------------------------- */

bool
isp_lsc_from_flat(struct isp *isp, const struct darwin_camera_frame *f, const uint8_t *raw, float *min_ratio)
{
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2, half_w = cells_w / (LSC_W - 1) / 2, half_h = cells_h / (LSC_H - 1) / 2;
	float level[3][LSC_H][LSC_W], top[3] = { 0, 0, 0 };
	uint32_t clipped = 0, seen = 0;
	int r, b;

	cell_places(f->bayer, &r, &b);
	for (int gy = 0; gy < LSC_H; gy++) {
		for (int gx = 0; gx < LSC_W; gx++) {
			int cx0 = (int)((uint64_t)gx * (cells_w - 1) / (LSC_W - 1)) - (int)half_w;
			int cy0 = (int)((uint64_t)gy * (cells_h - 1) / (LSC_H - 1)) - (int)half_h;
			double sum[3] = { 0, 0, 0 };
			uint32_t n = 0;

			for (int cy = cy0; cy <= cy0 + 2 * (int)half_h; cy += 2) {
				for (int cx = cx0; cx <= cx0 + 2 * (int)half_w; cx += 2) {
					int v[4];

					if (cx < 0 || cy < 0 || cx >= (int)cells_w || cy >= (int)cells_h) {
						continue;
					}
					cell(raw + (size_t)cy * 2 * f->stride, f->stride, (uint32_t)cx, v);
					sum[0] += v[r];
					sum[2] += v[b];
					for (int j = 0; j < 4; j++) {
						sum[1] += j != r && j != b ? v[j] / 2.0 : 0;
						clipped += v[j] > WHITE - 30;
					}
					seen += 4;
					n++;
				}
			}
			for (int c = 0; c < 3; c++) {
				level[c][gy][gx] = n ? (float)(sum[c] / n) : 0;
				top[c] = level[c][gy][gx] > top[c] ? level[c][gy][gx] : top[c];
			}
		}
	}
	/* bright enough to tell shading from noise, and not clipped anywhere that counts */
	if (top[1] < 100 || clipped * 1000 > seen) {
		return false;
	}
	float darkest = 1;

	for (int c = 0; c < 3; c++) {
		for (int gy = 0; gy < LSC_H; gy++) {
			for (int gx = 0; gx < LSC_W; gx++) {
				float l = level[c][gy][gx] > 1 ? level[c][gy][gx] : 1;

				isp->lsc.gain[c][gy][gx] = top[c] / l;
				if (c == 1 && l / top[c] < darkest) {
					darkest = l / top[c];
				}
			}
		}
	}
	isp->lsc.on = true;
	if (min_ratio != NULL) {
		*min_ratio = darkest;
	}
	return true;
}

/* one module's part of a tuning file (userland/components/camera/tools/camtuning.py): its ranges, and where each range's values are */
static bool
tune_set(const uint8_t **p, const uint8_t *end, struct isp_tune_set *set, size_t floats)
{
	uint32_t n;

	if (end - *p < 4) {
		return false;
	}
	memcpy(&n, *p, 4);
	*p += 4;
	if (n == 0 || n > TUNE_LIGHTS) {
		return false;
	}
	set->lights = n;
	for (uint32_t i = 0; i < n; i++) {
		if (end - *p < 12) {
			return false;
		}
		memcpy(&set->light[i].lux_from, *p, 4);
		memcpy(&set->light[i].lux_to, *p + 4, 4);
		memcpy(&set->light[i].ccts, *p + 8, 4);
		*p += 12;
		if (set->light[i].ccts == 0 || set->light[i].ccts > TUNE_CCTS) {
			return false;
		}
		for (uint32_t j = 0; j < set->light[i].ccts; j++) {
			if ((size_t)(end - *p) < (2 + floats) * 4) {
				return false;
			}
			memcpy(&set->light[i].cct_from[j], *p, 4);
			memcpy(&set->light[i].cct_to[j], *p + 4, 4);
			set->light[i].v[j] = (const float *)(const void *)(*p + 8);     /* (every field is 4 bytes) */
			*p += (2 + floats) * 4;
		}
	}
	return true;
}

bool
isp_load_tuning(struct isp *isp, const char *path)
{
	struct isp_tuning *t = calloc(1, sizeof(*t));
	int fd = open(path, O_RDONLY);
	struct stat st;
	const uint8_t *p, *end;
	bool good = false;

	if (isp->tuning != NULL) {
		free(isp->tuning->file);
		free(isp->tuning);
		isp->tuning = NULL;
	}
	if (t != NULL && fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 8 && st.st_size < (16 << 20) &&
	    (t->file = malloc((size_t)st.st_size)) != NULL && read(fd, t->file, (size_t)st.st_size) == st.st_size) {
		p = t->file;
		end = p + st.st_size;
		good = memcmp(p, "RWCISP02", 8) == 0;
		p += 8;
		good = good && tune_set(&p, end, &t->ccm, 9) && tune_set(&p, end, &t->lsc, 4 * LSC_W * LSC_H) && end - p >= 4;
		if (good) {
			memcpy(&t->refs, p, 4);
			p += 4;
			good = t->refs <= 16 && (size_t)(end - p) >= t->refs * 12;
		}
		if (good) {
			memcpy(t->ref, p, t->refs * 12);
		}
	}
	if (fd >= 0) {
		close(fd);
	}
	if (!good) {
		if (t != NULL) {
			free(t->file);
		}
		free(t);
		return false;
	}
	isp->tuning = t;
	return true;
}

/*
 * Where x falls among ascending ranges [from[i], to[i]]: in one (a = b), or between two (a, b and how
 * far from a's end to b's start, 0 to 1); before the first, the first; after the last, the last.
 */
static void
pick(const float *from, const float *to, uint32_t n, float x, uint32_t *a, uint32_t *b, float *t)
{
	*a = *b = n - 1;
	*t = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (x <= to[i]) {
			*a = *b = i;
			if (i > 0 && x < from[i]) {
				*a = i - 1;
				*t = (x - to[i - 1]) / (from[i] - to[i - 1]);
			}
			return;
		}
	}
}

/* a module's values for this light and temperature: those of the ranges they fall in, or between */
static void
tune_blend(const struct isp_tune_set *set, float lux_index, float cct, size_t floats, float *out)
{
	float from[TUNE_LIGHTS], to[TUNE_LIGHTS], tl;
	uint32_t la, lb;

	for (uint32_t i = 0; i < set->lights; i++) {
		from[i] = set->light[i].lux_from;
		to[i] = set->light[i].lux_to;
	}
	pick(from, to, set->lights, lux_index, &la, &lb, &tl);
	memset(out, 0, floats * sizeof(float));
	for (int k = 0; k < 2; k++) {
		uint32_t l = k ? lb : la, ca, cb;
		float w = k ? tl : 1 - tl, tc;

		if (w == 0) {
			continue;
		}
		pick(set->light[l].cct_from, set->light[l].cct_to, set->light[l].ccts, cct, &ca, &cb, &tc);
		for (size_t i = 0; i < floats; i++) {
			out[i] += w * ((1 - tc) * set->light[l].v[ca][i] + tc * set->light[l].v[cb][i]);
		}
	}
}

void
isp_tune(struct isp *isp, float lux_index, float cct)
{
	const struct isp_tuning *t = isp->tuning;
	float m[9], g[4 * LSC_H * LSC_W];
	const int grid = LSC_H * LSC_W;

	if (t == NULL) {
		return;
	}
	tune_blend(&t->ccm, lux_index, cct, 9, m);
	isp_set_ccm(isp, m);
	tune_blend(&t->lsc, lux_index, cct, 4 * (size_t)grid, g);
	for (int gy = 0; gy < LSC_H; gy++) {
		for (int gx = 0; gx < LSC_W; gx++) {
			int at = gy * LSC_W + gx;

			isp->lsc.gain[0][gy][gx] = g[at];
			isp->lsc.gain[1][gy][gx] = (g[grid + at] + g[2 * grid + at]) / 2;
			isp->lsc.gain[2][gy][gx] = g[3 * grid + at];
		}
	}
	isp->lsc.on = true;
}

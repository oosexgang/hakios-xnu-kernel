/*
 * Diagnostics: draws said, left out, or with their vertices read back.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/* the fragment constants each program was linked with, for the trace's lines (metal_trace, metal_skip) */
static NSMutableDictionary *hm_program_constants;

void
hm_note_constants(const void *program, NSString *constants)
{
	@synchronized ([NSMutableDictionary class]) {
		if (hm_program_constants == nil) hm_program_constants = [[NSMutableDictionary alloc] init];
		[hm_program_constants setObject:constants forKey:[NSValue valueWithPointer:program]];
	}
}

static NSString *
hm_constants_of(const void *program)
{
	@synchronized ([NSMutableDictionary class]) {
		NSString *c = [hm_program_constants objectForKey:[NSValue valueWithPointer:program]];
		return c != nil ? c : @"";
	}
}

/* boot-arg metal_trace=1: each kind of draw said once -- its program, its target and the textures it samples -- so that
 * a wrong picture can be traced to the pass that made it. Off by default: a boot draws thousands. */
BOOL
hm_tracing(void)
{
	static int on = -1;

	if (on < 0) {
		on = hm_boot_arg_set("metal_trace=1");
	}
	return on == 1;
}

/* boot-arg metal_skip=WORD (a diagnostic, beside metal_trace): a draw whose trace line holds WORD, its spaces written
 * as '_', is not drawn -- to find which kind of draw makes a part of the picture by taking it away */
static const char *
hm_skip_word(void)
{
	static char word[128];
	static int read;

	if (!read) {
		read = 1;
		if (hm_boot_arg_value("metal_skip=", word, sizeof(word))) {
			for (char *c = word; *c != 0; c++) {
				if (*c == '_') *c = ' ';
			}
		}
	}
	return word[0] != '\0' ? word : NULL;
}

/* boot-arg metal_dump=cfg:NAME (a diagnostic): for draws whose program's name holds NAME, the first 128 bytes of each
 * fragment buffer, each content once (40 at most). An uber shader's loops run as many times as its configuration's bytes
 * say, so what one of its draws costs is in this buffer, not in its code */
void
hm_dump_config(const char *program, arcturus_engine_buffer *const *buffers, const uint64_t *offsets, unsigned count)
{
	static char name[64];
	static int state = -1;
	static NSMutableSet *seen;

	if (state < 0) {
		state = 0;
		if (hm_boot_arg_value("metal_dump=cfg:", name, sizeof(name))) {
			state = name[0] != '\0';
			seen = [[NSMutableSet alloc] init];
		}
	}
	if (state != 1 || program == NULL || strstr(program, name) == NULL) return;
	for (unsigned i = 0; i < count; i++) {
		if (buffers[i] == NULL) continue;
		const uint8_t *bytes = (const uint8_t *)arcturus_engine_buffer_contents(buffers[i]);
		const uint64_t length = arcturus_engine_buffer_length(buffers[i]);
		if (bytes == NULL || offsets[i] >= length) continue;
		const uint64_t n = length - offsets[i] < 128 ? length - offsets[i] : 128;
		char hex[2 * 128 + 1];
		for (uint64_t k = 0; k < n; k++) snprintf(hex + 2 * k, 3, "%02x", bytes[offsets[i] + k]);
		NSString *key = [NSString stringWithFormat:@"%u:%s", i, hex];
		@synchronized (seen) {          /* (encoders of several threads draw at once) */
			if ([seen count] >= 40 || [seen containsObject:key]) continue;
			[seen addObject:key];
		}
		hm_print("cfg: %s fragment buffer %u (%llu bytes from %llu): %s\n", program, i, (unsigned long long)(length - offsets[i]),
			 (unsigned long long)offsets[i], hex);
	}
}

/*
 * YES for a draw of luma_boost, unless boot-arg metal_luma_boost=1. A library that has its own (an iOS 17
 * QuartzCore's, CA_QC_METALLIB off a Mac: the colour already drawn, by framebuffer fetch, through a LUT) gets it
 * drawn as a full-screen pass at 1.5 ms a draw, 83% of the GPU's timed passes (logs/224205-run.log,
 * metal_fps=draws); its stand-in there, inplace_copy, stores through texture 3 as an image, which a draw cannot
 * (backboardd aborted). The picture as it is -- what inplace_copy stands for -- is the draw
 * left out.
 */
BOOL
hm_luma_boost_left_out(const char *program)
{
	static int keep = -1;

	if (program == NULL || strstr(program, "+luma_boost_l") == NULL) {
		return NO;
	}
	if (keep < 0) {
		keep = hm_boot_arg_set("metal_luma_boost=1");
		HM_ONCE("luma_boost: %s (metal_luma_boost=1 draws it)\n", keep ? "drawn" : "left out, the picture as it is");
	}
	return !keep;
}

/*
 * YES when draw NUMBER, from 1 on, of a pass of a megapixel or more is to be left out: boot-arg
 * metal_skip_draws=A-B,A-B,...@SECONDS, each of up to 8 ranges in turn, SECONDS (12 when not given) each -- wrong pictures, and
 * what the draws of a range cost a pass drawn in tiles, where no draw can be timed by itself. 0-0 leaves none out.
 */
BOOL
hm_skip_draw(unsigned number, const struct arcturus_engine_render_pass *pass)
{
	static int count = -1;
	static unsigned range[8][2], shown = ~0u;
	static double seconds = 12, start;

	if (count < 0) {
		char val[128] = "";
		int n = 0;

		if (hm_boot_arg_value("metal_skip_draws=", val, sizeof(val))) {
			const char *at = val;

			while (n < 8 && sscanf(at, "%u-%u", &range[n][0], &range[n][1]) == 2) {
				n++;
				at += strcspn(at, ",@");
				if (*at != ',') {
					break;
				}
				at++;
			}
			at = strchr(val, '@');
			seconds = at != NULL && atoi(at + 1) > 0 ? atoi(at + 1) : 12;
			start = hm_now();
		}
		count = n;
	}
	if (count == 0 || pass->color0 == NULL ||
	    (uint64_t)arcturus_engine_texture_width(pass->color0) * arcturus_engine_texture_height(pass->color0) < 1000000) {
		return NO;
	}
	const unsigned turn = (unsigned)((hm_now() - start) / seconds), at = turn % (unsigned)count;
	if (turn != shown) {
		shown = turn;
		hm_print("metal_skip_draws: turn %u: draws %u to %u left out from now on\n", turn + 1, range[at][0], range[at][1]);
	}
	return number >= range[at][0] && number <= range[at][1];
}

/* what BUFFER holds from OFFSET on: nothing when the offset is past its end */
static uint64_t
hm_room(arcturus_engine_buffer *buffer, uint64_t offset)
{
	const uint64_t length = arcturus_engine_buffer_length(buffer);

	return offset < length ? length - offset : 0;
}

/* boot-arg metal_geom=SECONDS (a diagnostic): from SECONDS after the first draw on, 400 draws said with their vertices and
 * instances, and for CoreAnimation's path renderer the pixels each draw covers, read from its vertex buffers: path_blit's
 * rectangles (AxisAlignedRect at buffer 1) and path_rect's (PathRect at buffer 1, its clip-space padding in buffer 5) through the
 * matrix at buffer 2 -- what a draw of the pass costs is mostly how many pixels it covers, which its scissor does not say */
void
hm_geom(const char *program, arcturus_engine_buffer *const *vs, const uint64_t *offsets, unsigned count, unsigned vertices, unsigned instances,
	unsigned baseInstance, const struct arcturus_engine_render_pass *pass)
{
	static int from = -2;
	static double start;
	static unsigned said;

	if (from == -2) {
		from = hm_boot_arg_int("metal_geom=", -1);
		start = hm_now();
	}
	if (from < 0 || said >= 400 || hm_now() - start < from || program == NULL) return;
	said++;
	const double W = pass->color0 != NULL ? arcturus_engine_texture_width(pass->color0) : 0;
	const double H = pass->color0 != NULL ? arcturus_engine_texture_height(pass->color0) : 0;
	const float *m = NULL;
	if (count > 2 && vs[2] != NULL && hm_room(vs[2], offsets[2]) >= 64) {
		m = (const float *)((const uint8_t *)arcturus_engine_buffer_contents(vs[2]) + offsets[2]);
	}
	double pixels = 0;
	BOOL known = NO;
	const BOOL blitRects = strstr(program, "path_blit_vert") != NULL, pathRects = strstr(program, "path_rect_vert") != NULL;
	if (m != NULL && count > 1 && vs[1] != NULL && W > 0 && (blitRects || pathRects)) {
		const unsigned stride = blitRects ? 24 : 20;
		const uint8_t *at = (const uint8_t *)arcturus_engine_buffer_contents(vs[1]) + offsets[1];
		const uint64_t room = hm_room(vs[1], offsets[1]);
		float pad = 0;
		if (pathRects && count > 5 && vs[5] != NULL && hm_room(vs[5], offsets[5]) >= 16) {
			pad = ((const float *)((const uint8_t *)arcturus_engine_buffer_contents(vs[5]) + offsets[5]))[3];
		}
		known = YES;
		for (unsigned i = baseInstance; i < baseInstance + instances && (uint64_t)(i + 1) * stride <= room; i++) {
			const float *r = (const float *)(at + (size_t)i * stride);
			/* (path_rect's corners go through the matrix's diagonal alone; path_blit's through its first two columns) */
			const double x0 = r[0] * m[0] + r[1] * (blitRects ? m[4] : 0) + m[12], x1 = r[2] * m[0] + r[3] * (blitRects ? m[4] : 0) + m[12];
			const double y0 = r[0] * (blitRects ? m[1] : 0) + r[1] * m[5] + m[13], y1 = r[2] * (blitRects ? m[1] : 0) + r[3] * m[5] + m[13];
			double w = fabs(x1 - x0) * W / 2, h = (fabs(y1 - y0) + 2 * pad) * H / 2;   /* (the padding in clip space) */
			pixels += w * h;
		}
	}
	/* path_cubic: of its pieces, how many have a quad of any height on the target, and how many cubics have one */
	const unsigned shift = strstr(program, "path_cubic_vert_1") != NULL ? 3 : strstr(program, "path_cubic_vert_0") != NULL ? 1 : 0;
	if (shift != 0 && m != NULL && count > 1 && vs[1] != NULL && W > 0) {
		const uint64_t room = hm_room(vs[1], offsets[1]);
		const float *c0 = (const float *)((const uint8_t *)arcturus_engine_buffer_contents(vs[1]) + offsets[1]);
		unsigned live = 0, liveCubics = 0, lastCubic = ~0u;
		for (unsigned i = baseInstance; i < baseInstance + instances && (uint64_t)((i >> shift) + 1) * 40 <= room; i++) {
			const float *c = c0 + (size_t)(i >> shift) * 10;
			double ey[2];
			for (int k = 0; k < 2; k++) {
				const double t = (double)((i & ((1u << shift) - 1)) + k) / (1u << shift);
				const double x = ((c[2] * t + c[4]) * t + c[6]) * t + c[8], y = ((c[3] * t + c[5]) * t + c[7]) * t + c[9];
				ey[k] = (1 - (x * m[1] + y * m[5] + m[13])) * 0.5 * H;
			}
			const BOOL some = fabs(ey[1] - ey[0]) > 1e-3 && MAX(ey[0], ey[1]) > 0 && MIN(ey[0], ey[1]) < H;
			live += some;
			if (some && (i >> shift) != lastCubic) liveCubics++, lastCubic = i >> shift;
		}
		hm_print("geom: %s %u vertices x %u instances: %u pieces with height on the target, of %u cubics\n", program, vertices, instances, live, liveCubics);
		return;
	}
	if (known) {
		hm_print("geom: %s %u vertices x %u instances: %.0f pixels (%.2f screens)\n", program, vertices, instances, pixels, pixels / (W * H));
	} else {
		hm_print("geom: %s %u vertices x %u instances, into %.0fx%.0f\n", program, vertices, instances, W, H);
		/* (CoreAnimation's rectangles: what the buffers its vertex stage reads begin with) */
		for (unsigned i = 0; i < count && vertices <= 6 && W * H >= 1000000; i++) {
			if (vs[i] == NULL) continue;
			const float *f = (const float *)((const uint8_t *)arcturus_engine_buffer_contents(vs[i]) + offsets[i]);
			const unsigned n = (unsigned)MIN(hm_room(vs[i], offsets[i]) / 4, 48);
			char line[600] = "";
			size_t used = 0;
			for (unsigned k = 0; k < n && used + 14 < sizeof(line); k++) used += (size_t)snprintf(line + used, sizeof(line) - used, " %.4g", (double)f[k]);
			hm_print("geom:   buffer %u:%s\n", i, line);
		}
	}
}

/* YES when the draw is to be left out (metal_skip); prints the kind once when tracing */
BOOL
hm_trace_draw(const void *which, const char *program, const struct arcturus_engine_render_pass *pass, arcturus_engine_texture *const *textures, unsigned count,
	      unsigned primitive, unsigned blend)
{
	static NSMutableSet *seen;
	static unsigned printed;
	NSMutableString *line;
	const char *skip = hm_skip_word();
	BOOL skipped;

	if (!hm_tracing() && skip == NULL) {
		return NO;
	}
	line = [NSMutableString stringWithFormat:@"%s (%p fc%@) prim %u into %ux%u fmt %u load %u%s%s", program, which, hm_constants_of(which), primitive,
		pass->color0 != NULL ? arcturus_engine_texture_width(pass->color0) : 0, pass->color0 != NULL ? arcturus_engine_texture_height(pass->color0) : 0,
		pass->color0 != NULL ? arcturus_engine_texture_format(pass->color0) : 0, pass->load_action,
		pass->color0 != NULL && arcturus_engine_texture_iosurface(pass->color0) != 0 ? " (surface)" : "", blend ? " blend" : ""];
	for (unsigned i = 0; i < count; i++) {
		if (textures[i] == NULL) continue;
		[line appendFormat:@" t%u=%ux%u fmt %u%s", i, arcturus_engine_texture_width(textures[i]), arcturus_engine_texture_height(textures[i]),
			arcturus_engine_texture_format(textures[i]), arcturus_engine_texture_iosurface(textures[i]) != 0 ? " (surface)" : ""];
	}
	skipped = skip != NULL && strstr([line UTF8String], skip) != NULL;
	if (!hm_tracing() || printed >= 3000) {
		return skipped;
	}
	@synchronized ([NSMutableSet class]) {
		if (seen == nil) seen = [[NSMutableSet alloc] init];
		if ([seen containsObject:line]) return skipped;
		[seen addObject:line];
		printed++;
	}
	hm_print("trace: %s%s\n", [line UTF8String], skipped ? " (skipped)" : "");
	return skipped;
}

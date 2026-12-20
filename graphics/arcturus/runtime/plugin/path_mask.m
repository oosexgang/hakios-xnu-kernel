/*
 * CoreAnimation's path renderer: where its coverage mask can be other than 0 (ca_paths.h says what and why).
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

struct hm_paths_stat hm_paths_stat;

static BOOL
hm_paths_on(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		on = !(sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_paths=0") != NULL);
	}
	return on == 1;
}

/* a blend that leaves the attachment as it was where the fragment's colour is 0: the source times anything is 0, so an
 * addition (or the source taken from the destination) with a destination factor that is 1 for a source of 0 */
static BOOL
hm_blend_keeps_on_zero(MTLRenderPipelineColorAttachmentDescriptor *c)
{
	if (c == nil || [c pixelFormat] == MTLPixelFormatInvalid || [c writeMask] == MTLColorWriteMaskNone) return YES;
	if (![c isBlendingEnabled]) return NO;
	const MTLBlendOperation ops[2] = {[c rgbBlendOperation], [c alphaBlendOperation]};
	const MTLBlendFactor dst[2] = {[c destinationRGBBlendFactor], [c destinationAlphaBlendFactor]};
	for (int i = 0; i < 2; i++) {
		if (ops[i] != MTLBlendOperationAdd && ops[i] != MTLBlendOperationReverseSubtract) return NO;
		if (dst[i] != MTLBlendFactorOne && dst[i] != MTLBlendFactorOneMinusSourceAlpha && dst[i] != MTLBlendFactorOneMinusSourceColor) return NO;
	}
	return YES;
}

/* what a pipeline is to the path renderer, by its functions' names; WRITES the attachments it writes */
void
hm_path_judge(MTLRenderPipelineDescriptor *d, unsigned writes, unsigned *role, unsigned *shift, BOOL *keeps, BOOL *zeroes)
{
	NSString *v = [[d vertexFunction] name], *f = [[d fragmentFunction] name];
	MTLRenderPipelineColorAttachmentDescriptor *mask = [[d colorAttachments] objectAtIndexedSubscript:CA_PATHS_MASK];

	*role = CA_PATH_NONE, *shift = 0, *keeps = NO, *zeroes = NO;
	if (v == nil || f == nil || !(writes >> CA_PATHS_MASK & 1)) {
		return;
	}
	if ([v hasPrefix:@"path_rect_vert"] && [f hasPrefix:@"path_rect_frag"]) {
		*role = CA_PATH_RECT;
	} else if ([v hasPrefix:@"path_cubic_vert_0"] && [f hasPrefix:@"path_cubic_frag"]) {
		*role = CA_PATH_CUBIC, *shift = 1;   /* (each cubic in two pieces: the instance over 2 is the cubic) */
	} else if ([v hasPrefix:@"path_cubic_vert_1"] && [f hasPrefix:@"path_cubic_frag"]) {
		*role = CA_PATH_CUBIC, *shift = 3;   /* (in eight) */
	} else if ([v hasPrefix:@"path_blit_vert"] && [f hasPrefix:@"path_blit_frag"]) {
		*role = CA_PATH_BLIT;
	} else if ([v hasPrefix:@"path_blit_vert"] && [f hasPrefix:@"path_clear_frag"] && writes == 1u << CA_PATHS_MASK) {
		*role = CA_PATH_CLEAR;
	}
	*zeroes = (*role == CA_PATH_BLIT || *role == CA_PATH_CLEAR) && ![mask isBlendingEnabled] && ([mask writeMask] & MTLColorWriteMaskRed) != 0;
	if (*role == CA_PATH_BLIT) {
		/* every colour it writes kept where the coverage is 0, and the mask either written 0 (where it is 0) or kept */
		*keeps = *zeroes || hm_blend_keeps_on_zero(mask);
		for (unsigned i = 0; i < 8; i++) {
			if (i != CA_PATHS_MASK && (writes >> i & 1) && !hm_blend_keeps_on_zero([[d colorAttachments] objectAtIndexedSubscript:i])) *keeps = NO;
		}
	}
	if (*role == CA_PATH_CLEAR) {
		*keeps = *zeroes;   /* (0 written where it is 0) */
	}
	if ([v hasPrefix:@"path_"]) {
		hm_print("paths: %s+%s is %s: writes %#x; the mask %s, write mask %#lx; %s%s\n", [v UTF8String], [f UTF8String],
			 (const char *[]){"none of the four", "path_rect", "path_cubic", "path_blit", "path_clear"}[*role], writes,
			 [mask isBlendingEnabled] ? "blended" : "not blended", (unsigned long)[mask writeMask],
			 *keeps ? "cut to the map" : "drawn as it is", *zeroes ? ", the mask 0 after it" : "");
	}
}

/* the map at an encoder's start: when its pass has an attachment for the mask, every column of every band unless the
 * pass clears the mask to 0 */
void
hm_mask_begin(const struct arcturus_engine_render_pass *pass, struct ca_paths_map *map)
{
	const struct arcturus_engine_color_attachment *a = &pass->more[CA_PATHS_MASK - 1];

	memset(map, 0, sizeof(*map));
	if (!hm_paths_on() || (hm_gmem_off() & 256) != 0 || a->texture == NULL) {   /* (metal_gmem_off's 256: as metal_paths=0, to cycle) */
		return;
	}
	const unsigned w = MAX(1u, arcturus_engine_texture_width(a->texture) >> a->level), h = MAX(1u, arcturus_engine_texture_height(a->texture) >> a->level);
	const BOOL cleared = a->load_action == 2 && a->clear_color[0] == 0;

	ca_paths_begin(map, w, h, cleared);
	static unsigned told;
	if (told < 3 && (hm_fps_on() || hm_tracing())) {
		told++;
		hm_print("paths: a pass with a mask attachment, %ux%u: %u bands, %s; attachments 0 format %u load %u store %u, 1 format %u load %u "
			 "store %u, 2 format %u load %u store %u\n", w, h, map->bands, cleared ? "cleared" : "every column marked",
			 pass->color0 ? arcturus_engine_texture_format(pass->color0) : 0, pass->load_action, pass->store_action,
			 pass->more[0].texture ? arcturus_engine_texture_format(pass->more[0].texture) : 0, pass->more[0].load_action, pass->more[0].store_action,
			 arcturus_engine_texture_format(a->texture), a->load_action, a->store_action);
	}
}

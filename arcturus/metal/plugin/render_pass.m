/*
 * A pass as a program describes it, in the engine's words: its attachments, the clears it owes, the copies a
 * surface needs, and whether the GPU draws it in tiles or straight into memory.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/*
 * The pass descriptor, read in full and once: colour attachment 0 (texture, load action, store action, clear colour)
 * becomes arcturus-engine's render pass, and everything else the descriptor can carry is either harmless here or refused by
 * name. Metal reads none of it on this road (IOGPUMetalRenderCommandEncoder's init drops the descriptor), and the one
 * place Metal does look is -[MTLRenderPassColorAttachmentDescriptorInternal setTexture:], which asserts conformance to
 * MTLTextureImplementation -- declared by ArcturusTexture at +load for exactly this. NO: *why says what, and the pass
 * is not begun.
 */
/* A colour attachment's store action as the core takes it, and its resolve: a texture of one sample, the attachment's
 * size. MultisampleResolve (2) and StoreAndMultisampleResolve (3) are the core's (the pass's RESOLVE[i]): in tiles the
 * store averages the bin's samples into the resolveTexture and keeps the samples only for 3 -- Maps' 4x pass never
 * writes its 23 MB of samples -- and in sysmem the 2D engine resolves after the pass. Unknown (4) with a resolveTexture
 * is a Store, and the resolve the plug-in's copy at -endEncoding, until -setColorStoreAction: decides. */
static unsigned
hm_resolve_slice(MTLRenderPassColorAttachmentDescriptor *c)
{
	return (unsigned)([[c resolveTexture] textureType] == MTLTextureType3D ? [c resolveDepthPlane] : [c resolveSlice]);
}

static BOOL
hm_store_of(MTLRenderPassColorAttachmentDescriptor *c, NSUInteger i, unsigned *store, char *why, size_t size, struct arcturus_engine_render_pass *pass)
{
	MTLStoreAction a = [c storeAction];
	id<MTLTexture> r = [c resolveTexture], t = [c texture];
	BOOL resolves = a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve;

	if (r != nil || resolves) {
		if (r == nil || ![r isKindOfClass:[ArcturusTexture class]] || [r sampleCount] != 1 || [t sampleCount] < 2 ||
		    MAX(1u, [r width] >> MIN([c resolveLevel], 31u)) != [t width] || MAX(1u, [r height] >> MIN([c resolveLevel], 31u)) != [t height]) {
			snprintf(why, size, "colour attachment %lu asks for a resolve (store action %lu) %s; a multisample attachment resolved into a "
				 "texture of this device of one sample, a level of its size, is what is served", (unsigned long)i, (unsigned long)a,
				 r == nil ? "with no resolveTexture" : "of an attachment or into a texture that does not fit");
			return NO;
		}
	}
	*store = a == MTLStoreActionStoreAndMultisampleResolve || a == MTLStoreActionUnknown ? (unsigned)MTLStoreActionStore
		 : a == MTLStoreActionMultisampleResolve ? (unsigned)MTLStoreActionDontCare : (unsigned)a;
	if (resolves && (hm_gmem_off() & 0x20000) == 0) {   /* (metal_gmem_off's 0x20000: resolved by the plug-in's copy, as before) */
		pass->resolve[i] = [(ArcturusTexture *)r darwinTexture];
		pass->resolve_level[i] = (unsigned)[c resolveLevel];
		pass->resolve_slice[i] = hm_resolve_slice(c);
	} else if (resolves) {
		*store = (unsigned)MTLStoreActionStore;
	}
	return YES;
}

/* whether a depth attachment with this store action and resolveTexture is resolved: Unknown is, until
 * -setDepthStoreAction: says otherwise, as for colour */
BOOL
hm_depth_resolves(MTLStoreAction action, id<MTLTexture> into)
{
	return into != nil && [into isKindOfClass:[ArcturusTexture class]] &&
	       (action == MTLStoreActionMultisampleResolve || action == MTLStoreActionStoreAndMultisampleResolve || action == MTLStoreActionUnknown);
}

/*
 * A depth or stencil attachment's store action as the core takes it: Unknown is a Store until -setDepthStoreAction: says
 * otherwise, as for colour. One that is RESOLVED is stored whatever the action says of its samples, since the resolve
 * is a draw that reads them. A resolve into no texture of this device is left out as any refused work is: the pass is
 * drawn. Handed on, the action had the core refuse each draw of the pass, its colours too -- which is what metal_strict=1
 * still asks for.
 */
unsigned
hm_depth_store(MTLStoreAction action, BOOL resolved)
{
	if (resolved) {
		return (unsigned)MTLStoreActionStore;
	}
	if ((action == MTLStoreActionMultisampleResolve || action == MTLStoreActionStoreAndMultisampleResolve) && !hm_strict()) {
		HM_ONCE("refused: a depth or stencil resolve with no resolveTexture of this device (store action %lu); its pass is drawn\n", (unsigned long)action);
		return (unsigned)(action == MTLStoreActionMultisampleResolve ? MTLStoreActionDontCare : MTLStoreActionStore);
	}
	return action == MTLStoreActionUnknown ? (unsigned)MTLStoreActionStore : (unsigned)action;
}

void
hm_depth_resolve_take(struct hm_depth_resolve *r, MTLRenderPassDescriptor *d)
{
	MTLRenderPassDepthAttachmentDescriptor *a = [d depthAttachment];

	if ([a texture] == nil || [a resolveTexture] == nil || ![[a resolveTexture] isKindOfClass:[ArcturusTexture class]]) {
		return;
	}
	r->from = [(ArcturusTexture *)[a texture] retain];
	r->to = [(ArcturusTexture *)[a resolveTexture] retain];
	r->level = (unsigned)[a resolveLevel];
	r->slice = (unsigned)[a resolveSlice];
	r->filter = (unsigned)[a depthResolveFilter];
	r->on = hm_depth_resolves([a storeAction], [a resolveTexture]);
}

/* the stencil's, whose sample may be the one the depth's filter chooses (DepthResolvedSample), whether or not the depth itself is
 * resolved */
void
hm_stencil_resolve_take(struct hm_depth_resolve *r, MTLRenderPassDescriptor *d)
{
	MTLRenderPassStencilAttachmentDescriptor *a = [d stencilAttachment];

	if ([a texture] == nil || [a resolveTexture] == nil || ![[a resolveTexture] isKindOfClass:[ArcturusTexture class]]) {
		return;
	}
	r->from = [(ArcturusTexture *)[a texture] retain];
	r->to = [(ArcturusTexture *)[a resolveTexture] retain];
	r->level = (unsigned)[a resolveLevel];
	r->slice = (unsigned)[a resolveSlice];
	r->filter = [a stencilResolveFilter] == MTLMultisampleStencilResolveFilterDepthResolvedSample ? (unsigned)[[d depthAttachment] depthResolveFilter] : 0;
	r->on = hm_depth_resolves([a storeAction], [a resolveTexture]);
}

/* how much of a pass's attachments is resolved after it: its render target, or the WHOLE of them where nothing was drawn and
 * they were cleared, as an M1 has it; 0 is all of a side */
static unsigned
hm_resolved(unsigned target, unsigned side, BOOL whole)
{
	return whole || target == 0 ? side : MIN(target, side);
}

void
hm_depth_resolve_do(const struct hm_depth_resolve *r, const struct arcturus_engine_render_pass *pass, BOOL whole, arcturus_engine_cb *cb)
{
	if (!r->on || arcturus_engine_cb_error(cb)[0] != '\0') {
		return;
	}
	if (arcturus_engine_cb_resolve_depth(cb, [r->from darwinTexture], [r->to darwinTexture], r->level, r->slice,
					  hm_resolved(pass->target_width, (unsigned)[r->from width], whole),
					  hm_resolved(pass->target_height, (unsigned)[r->from height], whole), r->filter) != 0) {
		hm_print("refused: the resolve of a depth attachment: %s\n", arcturus_engine_error());
		arcturus_engine_cb_refuse(cb, arcturus_engine_error());
	}
}

void
hm_stencil_resolve_do(const struct hm_depth_resolve *r, const struct arcturus_engine_render_pass *pass, BOOL whole, arcturus_engine_cb *cb)
{
	const char *why = NULL;

	if (!r->on || arcturus_engine_cb_error(cb)[0] != '\0') {
		return;
	}
	if ((r->level | r->slice) != 0) {
		why = "a stencil is its texture's first level and slice alone";
	} else if (arcturus_engine_cb_resolve_stencil(cb, [r->from darwinTexture], [r->to darwinTexture],
						      hm_resolved(pass->target_width, (unsigned)[r->from width], whole),
						      hm_resolved(pass->target_height, (unsigned)[r->from height], whole), r->filter) != 0) {
		why = arcturus_engine_error();
	}
	if (why != NULL) {
		hm_print("refused: the resolve of a stencil attachment: %s\n", why);
		arcturus_engine_cb_refuse(cb, why);
	}
}

void
hm_depth_resolve_drop(struct hm_depth_resolve *r)
{
	[r->from release];
	[r->to release];
	memset(r, 0, sizeof(*r));
}

/* NO: C has nothing to resolve into */
BOOL
hm_color_resolve_take(struct hm_color_resolve *r, MTLRenderPassColorAttachmentDescriptor *c)
{
	if ([c texture] == nil || [c resolveTexture] == nil) {
		return NO;
	}
	r->from = [(ArcturusTexture *)[c texture] retain];
	r->to = [(ArcturusTexture *)[c resolveTexture] retain];
	r->level = (unsigned)[c resolveLevel];
	r->slice = hm_resolve_slice(c);
	return YES;
}

/* (the copy closes the pass first, so it reads what the draws wrote) */
void
hm_color_resolve_do(const struct hm_color_resolve *r, NSUInteger i, const struct arcturus_engine_render_pass *pass, BOOL whole, arcturus_engine_cb *cb)
{
	if (arcturus_engine_cb_error(cb)[0] != '\0') {
		return;
	}
	if (arcturus_engine_cb_copy_slice(cb, [r->from darwinTexture], 0, 0, 0, 0, hm_resolved(pass->target_width, (unsigned)[r->from width], whole),
				       hm_resolved(pass->target_height, (unsigned)[r->from height], whole), [r->to darwinTexture], r->slice, r->level, 0, 0) != 0) {
		hm_print("refused: the resolve of colour attachment %lu: %s\n", (unsigned long)i, arcturus_engine_error());
		arcturus_engine_cb_refuse(cb, arcturus_engine_error());
	}
}

void
hm_color_resolve_drop(struct hm_color_resolve *r)
{
	[r->from release];
	[r->to release];
	memset(r, 0, sizeof(*r));
}

BOOL
hm_read_render_pass(MTLRenderPassDescriptor *d, struct arcturus_engine_render_pass *pass, ArcturusTexture **texture, char *why, size_t size)
{
	MTLRenderPassColorAttachmentDescriptor *c0;
	id t0, depth, stencil;
	MTLClearColor clear;

	memset(pass, 0, sizeof(*pass));
	*texture = nil;
	if (d == nil || ![d isKindOfClass:[MTLRenderPassDescriptor class]]) {
		snprintf(why, size, "the pass descriptor is %s, not an MTLRenderPassDescriptor", d != nil ? class_getName(object_getClass(d)) : "nil");
		return NO;
	}
	c0 = [[d colorAttachments] objectAtIndexedSubscript:0];
	t0 = c0 != nil ? [c0 texture] : nil;   /* nil: a pass of depth alone, or one whose first target is a later index */
	/* the targets past 0, read as attachment 0 is (arcturus-engine draws into the ones the function writes and clears the
	 * ones that ask for a Clear; the ones it does not write it leaves as they are) */
	for (NSUInteger i = 1; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *c = [[d colorAttachments] objectAtIndexedSubscript:i];
		id t = c != nil ? [c texture] : nil;

		if (t == nil) {
			continue;
		}
		if (![t isKindOfClass:[ArcturusTexture class]] || ([t usage] & MTLTextureUsageRenderTarget) == 0) {
			snprintf(why, size, "colour attachment %lu is a %s%s", (unsigned long)i, class_getName(object_getClass(t)),
				 [t isKindOfClass:[ArcturusTexture class]] ? " made without MTLTextureUsageRenderTarget" : ", not a texture of this device");
			return NO;
		}
		/* (a 2D array's layer or a cube's face is its slice, a 3D texture's plane its depth plane: arcturus-engine draws
		 * into that one, and refuses one past the texture's) */
		{
			MTLClearColor cc = [c clearColor];
			struct arcturus_engine_color_attachment *m = &pass->more[i - 1];
			unsigned store;

			if (!hm_store_of(c, i, &store, why, size, pass)) {
				return NO;
			}
			/* A memoryless texture is not kept past its pass, whatever the store action says: in GMEM it is not
			 * stored. CoreAnimation's main pass has two (RGBA16Float and its path mask, R32Float) and stores both,
			 * 12 bytes a pixel, 18 MB a frame out of the tiles for nothing */
			if ([(ArcturusTexture *)t darwinMemoryless] && store != 0 && (hm_gmem_off() & 4096) == 0) {   /* (4096: stored) */
				HM_ONCE("a memoryless colour attachment asked to be stored: not stored, as ArcturusEngine keeps nothing of one past its pass\n");
				store = 0;
			}
			m->texture = [(ArcturusTexture *)t darwinTexture];
			m->level = (unsigned)[c level];
			m->slice = (unsigned)([t textureType] == MTLTextureType3D ? [c depthPlane] : [c slice]);
			m->load_action = (unsigned)[c loadAction];
			m->store_action = store;
			m->clear_color[0] = cc.red;
			m->clear_color[1] = cc.green;
			m->clear_color[2] = cc.blue;
			m->clear_color[3] = cc.alpha;
		}
	}
	if (t0 != nil && ![t0 isKindOfClass:[ArcturusTexture class]]) {
		snprintf(why, size, "the texture of colour attachment 0 is a %s, not a texture of this device", class_getName(object_getClass(t0)));
		return NO;
	}
	if (t0 != nil && ([t0 usage] & MTLTextureUsageRenderTarget) == 0) {
		snprintf(why, size, "the texture of colour attachment 0 was made with usage %#lx, without MTLTextureUsageRenderTarget (4); a "
			 "draw into it is refused", (unsigned long)[t0 usage]);
		return NO;
	}
	/* (colour attachment 0's slice or depth plane as the others', below) */
	if (t0 != nil && !hm_store_of(c0, 0, &pass->store_action, why, size, pass)) {
		return NO;
	}
	if ([c0 storeAction] == MTLStoreActionCustomSampleDepthStore) {
		snprintf(why, size, "colour attachment 0 has store action CustomSampleDepthStore (5), a depth store action, on a colour attachment");
		return NO;
	}
	if ([c0 storeActionOptions] != MTLStoreActionOptionNone) {
		HM_ONCE("a colour attachment carries store action options %#lx (custom sample positions); one sample here, nothing to position\n",
			(unsigned long)[c0 storeActionOptions]);
	}
	depth = [[d depthAttachment] texture];
	stencil = [[d stencilAttachment] texture];
	if (stencil != nil && stencil != depth) {
		snprintf(why, size, "a stencil attachment (%s) that is not the depth attachment's texture; the stencil served is the S8 "
			 "plane of the one Depth32Float_Stencil8 texture both name", class_getName(object_getClass(stencil)));
		return NO;
	}
	if (depth != nil && ![depth isKindOfClass:[ArcturusTexture class]]) {
		snprintf(why, size, "the depth attachment is a %s, not a texture of this device", class_getName(object_getClass(depth)));
		return NO;
	}
	if ([d visibilityResultBuffer] != nil) {
		/* occlusion queries: each draw's -setVisibilityResultMode:offset: counts into it (arcturus-engine's draw) */
		if (![[d visibilityResultBuffer] isKindOfClass:[ArcturusBuffer class]]) {
			snprintf(why, size, "the visibility result buffer is a %s, not a buffer of this device",
				 class_getName(object_getClass([d visibilityResultBuffer])));
			return NO;
		}
		pass->visibility = [(ArcturusBuffer *)[d visibilityResultBuffer] darwinBuffer];
	}
	if ([d renderTargetArrayLength] > 1) {
		snprintf(why, size, "renderTargetArrayLength %lu (layered rendering); one layer is served", (unsigned long)[d renderTargetArrayLength]);
		return NO;
	}
	/* (defaultRasterSampleCount is of a pass with no attachment, which is refused below: with one, the texture's count is the pass's) */
	pass->target_width = (unsigned)[d renderTargetWidth];
	pass->target_height = (unsigned)[d renderTargetHeight];
	if ([d rasterizationRateMap] != nil) {
		snprintf(why, size, "a rasterization rate map is set (variable rate shading); not served");
		return NO;
	}
	if ([d imageblockSampleLength] != 0 || [d threadgroupMemoryLength] != 0 || [d tileWidth] != 0 || [d tileHeight] != 0) {
		HM_ONCE("a render pass asks for tile shading state (imageblock %lu bytes, threadgroup memory %lu, tile %lux%lu); this GPU has no "
			"tile memory and no tile pipeline can be made, so the numbers decide nothing\n", (unsigned long)[d imageblockSampleLength],
			(unsigned long)[d threadgroupMemoryLength], (unsigned long)[d tileWidth], (unsigned long)[d tileHeight]);
	}
	/* Unknown (4) is Metal's "decided later by -setColorStoreAction:"; until then it is a store, which is what sysmem does
	 * anyway: the RB writes the memory as it draws, there is no tile to store from */
	if (t0 == nil && depth == nil && pass->more[0].texture == NULL && pass->more[1].texture == NULL && pass->more[2].texture == NULL &&
	    pass->more[3].texture == NULL && pass->more[4].texture == NULL && pass->more[5].texture == NULL && pass->more[6].texture == NULL) {
		snprintf(why, size, "the pass has no attachment at all (no colour texture, no depth); nothing to draw into");
		return NO;
	}
	pass->color0 = t0 != nil ? [(ArcturusTexture *)t0 darwinTexture] : NULL;
	pass->color0_level = (unsigned)[c0 level];   /* the core refuses a level past the texture's, with the numbers */
	pass->color0_slice = t0 != nil ? (unsigned)([t0 textureType] == MTLTextureType3D ? [c0 depthPlane] : [c0 slice]) : 0;
	/* (with no texture at 0 its actions say nothing; a Load spends no Clear on an attachment that is not there) */
	pass->load_action = t0 != nil ? (unsigned)[c0 loadAction] : (unsigned)MTLLoadActionLoad;
	if (t0 != nil && hm_timeline_on() && [t0 width] >= 1000 && [t0 height] >= 2000) {
		static unsigned seen[3], told, formats[8][2];
		if (pass->load_action < 3) seen[pass->load_action]++;
		for (unsigned f = 0; f < 8; f++) {
			if (formats[f][0] == (unsigned)[t0 pixelFormat] || formats[f][1] == 0) {
				formats[f][0] = (unsigned)[t0 pixelFormat];
				formats[f][1]++;
				break;
			}
		}
		static unsigned acts[3][2];
		if (pass->more[0].texture != NULL && pass->more[0].load_action < 3) acts[pass->more[0].load_action][pass->more[0].store_action ? 1 : 0]++;
		if (told % 200 == 199) {
			hm_print("timeline: attachment 1's load/store: dontcare %u/%u, load %u/%u, clear %u/%u (not stored/stored)\n", acts[0][0], acts[0][1], acts[1][0],
				 acts[1][1], acts[2][0], acts[2][1]);
		}
		static unsigned more[4];
		unsigned extra = 0;
		for (unsigned i = 0; i < 7; i++) extra += pass->more[i].texture != NULL;
		more[extra < 3 ? extra : 3]++;
		if (told % 200 == 199) hm_print("timeline: full-screen passes with 0, 1, 2, 3+ more colour attachments: %u %u %u %u\n", more[0], more[1], more[2], more[3]);
		if (++told % 200 == 0) {
			hm_print("timeline: full-screen passes by load action: dontcare %u load %u clear %u; by format: %u x%u, %u x%u, %u x%u, %u x%u\n", seen[0], seen[1],
				 seen[2], formats[0][0], formats[0][1], formats[1][0], formats[1][1], formats[2][0], formats[2][1], formats[3][0], formats[3][1]);
		}
	}
	/* (pass->store_action is hm_store_of's, read above with the resolve) */
	clear = [c0 clearColor];
	pass->clear_color[0] = clear.red;
	pass->clear_color[1] = clear.green;
	pass->clear_color[2] = clear.blue;
	pass->clear_color[3] = clear.alpha;
	if (depth != nil) {
		/* the depth attachment: the clear depth read only for a Clear; arcturus-engine judges the format and size */
		MTLRenderPassDepthAttachmentDescriptor *da = [d depthAttachment];

		pass->depth = [(ArcturusTexture *)depth darwinTexture];
		/* (a step of Depth16Unorm, 2^-16, is 256 of a float's between a half and 1, where most of a depth buffer lies) */
		pass->depth_bias_step = [depth pixelFormat] == MTLPixelFormatDepth16Unorm ? 256 : 1;
		pass->depth_level = (unsigned)[da level];   /* the core refuses one past the texture's */
		pass->depth_slice = (unsigned)[da slice];   /* a depth 2D array's layer (a shadow cascade); the core refuses one past them */
		pass->depth_load_action = (unsigned)[da loadAction];
		const BOOL resolved = hm_depth_resolves([da storeAction], [da resolveTexture]);
		pass->depth_store_action = hm_depth_store([da storeAction], resolved);
		/* (a memoryless depth is not kept past its pass, whatever its store action: in tiles it lives in its bin alone --
		 * but for a resolve, which reads its samples after the pass) */
		if ([(ArcturusTexture *)depth darwinMemoryless] && !resolved && (hm_gmem_off() & 4096) == 0) pass->depth_store_action = (unsigned)MTLStoreActionDontCare;
		pass->clear_depth = [da clearDepth];
	}
	if (stencil != nil) {
		MTLRenderPassStencilAttachmentDescriptor *sa = [d stencilAttachment];

		pass->stencil = [(ArcturusTexture *)stencil darwinTexture];
		pass->stencil_load_action = (unsigned)[sa loadAction];
		const BOOL resolved = hm_depth_resolves([sa storeAction], [sa resolveTexture]);
		pass->stencil_store_action = hm_depth_store([sa storeAction], resolved);
		/* (a stencil chosen by its sample's depth: the depths are read after the pass as well) */
		if (resolved && pass->depth != NULL && [sa stencilResolveFilter] == MTLMultisampleStencilResolveFilterDepthResolvedSample) {
			pass->depth_store_action = (unsigned)MTLStoreActionStore;
		}
		if ([(ArcturusTexture *)stencil darwinMemoryless] && !resolved && (hm_gmem_off() & 4096) == 0) pass->stencil_store_action = (unsigned)MTLStoreActionDontCare;
		pass->clear_stencil = [sa clearStencil] & 0xff;
	}
	/* (metal_fps: each new shape of a multisample or depth pass said once, 16 of them -- what a pass in tiles would load,
	 * store and resolve) */
	if (hm_fps_on() && ((t0 != nil && [t0 sampleCount] > 1) || depth != nil)) {
		static char seen[16][160];
		static unsigned told;
		static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
		char line[160], more[64] = "";
		id r0 = [c0 resolveTexture];
		unsigned extra = 0;
		BOOL fresh = YES, say = NO;

		for (NSUInteger i = 1; i < 8; i++) extra += [[[d colorAttachments] objectAtIndexedSubscript:i] texture] != nil;
		if (extra) snprintf(more, sizeof(more), " +%u colour", extra);
		snprintf(line, sizeof(line), "c0 %lux%lu f%lu x%lu L%lu S%lu ml%d r%lu/x%lu ml%d | d f%lu x%lu L%lu S%lu ml%d | s L%lu S%lu%s",
			 (unsigned long)[t0 width], (unsigned long)[t0 height], (unsigned long)[t0 pixelFormat], (unsigned long)[t0 sampleCount],
			 (unsigned long)[c0 loadAction], (unsigned long)[c0 storeAction], t0 != nil && [(ArcturusTexture *)t0 darwinMemoryless],
			 (unsigned long)[r0 pixelFormat], (unsigned long)[r0 sampleCount], r0 != nil && [(ArcturusTexture *)r0 darwinMemoryless],
			 (unsigned long)[depth pixelFormat], (unsigned long)[depth sampleCount], (unsigned long)[[d depthAttachment] loadAction],
			 (unsigned long)[[d depthAttachment] storeAction], depth != nil && [(ArcturusTexture *)depth darwinMemoryless],
			 (unsigned long)[[d stencilAttachment] loadAction], (unsigned long)[[d stencilAttachment] storeAction], more);
		pthread_mutex_lock(&lock);
		for (unsigned i = 0; i < told && i < 16; i++) fresh = fresh && strcmp(seen[i], line) != 0;
		/* (once 16 were said, none: "told <= 16" after the count had stopped at 16 said every shape not among them at
		 * every pass -- iconservicesagent's icons, one line 296 times in 80 s, and the loader stopped under the log) */
		if (fresh && told < 16) strlcpy(seen[told++], line, sizeof(seen[0])), say = YES;
		pthread_mutex_unlock(&lock);
		if (say) hm_print("fps: ... a pass: %s\n", line);
	}
	/* (metal_ubwc_rt=1 with metal_fps: each new shape of a large pass's colour attachments said once, 16 of them -- size,
	 * format, where its memory is (o0 its own, o1 an IOSurface, o2 a buffer's rows, o3 compressed), memoryless, load and
	 * store: what hm_compress would have to take for the pass to move fewer bytes) */
	if (hm_fps_on() && hm_compress_rt_ok() && t0 != nil && [t0 width] * [t0 height] >= 65536) {
		static char seen[16][256];
		static unsigned told;
		static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
		char line[256];
		size_t n = 0;
		BOOL fresh = YES, say = NO;

		line[0] = 0;
		for (NSUInteger i = 0; i < 8 && n + 64 < sizeof(line); i++) {
			MTLRenderPassColorAttachmentDescriptor *a = [[d colorAttachments] objectAtIndexedSubscript:i];
			id t = [a texture];
			if (t == nil) continue;
			n += (size_t)snprintf(line + n, sizeof(line) - n, "%sc%lu %lux%lu f%lu o%u ml%d L%lu S%lu", n != 0 ? " | " : "", (unsigned long)i,
					      (unsigned long)[t width], (unsigned long)[t height], (unsigned long)[t pixelFormat],
					      arcturus_engine_texture_origin([(ArcturusTexture *)t darwinTexture]), [(ArcturusTexture *)t darwinMemoryless],
					      (unsigned long)[a loadAction], (unsigned long)[a storeAction]);
		}
		pthread_mutex_lock(&lock);
		for (unsigned i = 0; i < told && i < 16; i++) fresh = fresh && strcmp(seen[i], line) != 0;
		if (fresh && told < 16) strlcpy(seen[told++], line, sizeof(seen[0])), say = YES;
		pthread_mutex_unlock(&lock);
		if (say) hm_print("fps: ... a large pass: %s\n", line);
	}
	*texture = t0;
	return YES;
}

/* whether a pass still owes a Clear -- of any colour attachment or of the depth -- and its Clears spent (made Loads) once
 * a draw or the pass's own clear has recorded them: one fill per attachment and pass, however many draws follow */
BOOL
hm_owes_clear(const struct arcturus_engine_render_pass *pass)
{
	if (pass->load_action == (unsigned)MTLLoadActionClear || (pass->depth != NULL && pass->depth_load_action == (unsigned)MTLLoadActionClear) ||
	    (pass->stencil != NULL && pass->stencil_load_action == (unsigned)MTLLoadActionClear)) {
		return YES;
	}
	for (int i = 0; i < 7; i++) {
		if (pass->more[i].texture != NULL && pass->more[i].load_action == (unsigned)MTLLoadActionClear) {
			return YES;
		}
	}
	return NO;
}

void
hm_spend_clears(struct arcturus_engine_render_pass *pass)
{
	pass->load_action = (unsigned)MTLLoadActionLoad;
	pass->depth_load_action = (unsigned)MTLLoadActionLoad;
	pass->stencil_load_action = (unsigned)MTLLoadActionLoad;
	for (int i = 0; i < 7; i++) {
		pass->more[i].load_action = (unsigned)MTLLoadActionLoad;
	}
}

/* A surface drawn into through a copy of its rows (-darwinShadow:): the copy as the surface is now, for a Load, and
 * what the pass drew back into the surface once the command buffer is done -- as for a kernel's writes */
void
hm_shadow_target(id t, id<MTLCommandBuffer> cb)
{
	if (t != nil && [t isKindOfClass:[ArcturusTexture class]] && [(ArcturusTexture *)t darwinIsTurned]) {
		[(ArcturusCommandBuffer *)cb darwinTurnAtCommit:t];
		return;
	}
	if (t == nil || ![t isKindOfClass:[ArcturusTexture class]] || ![(ArcturusTexture *)t darwinIsShadow]) {
		return;
	}
	[(ArcturusTexture *)t darwinRefreshShadow];
	{
		ArcturusTexture *drawn = [(ArcturusTexture *)t retain];

		[cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
			(void)done;
			[drawn darwinWriteBackShadow];
			[drawn release];
		}];
	}
}

/* a texture bound to a stage, which may write it when it was made for that: as a target then (a turned one is not: what
 * a stage reads of it is what was drawn). Else the copy alone, as the surface is now. */
void
hm_shadow_bound(id t, id<MTLCommandBuffer> cb)
{
	if ([(ArcturusTexture *)t darwinIsShadow] && ([(id<MTLTexture>)t usage] & MTLTextureUsageShaderWrite) != 0) {
		hm_shadow_target(t, cb);
	} else {
		[(ArcturusTexture *)t darwinRefreshShadow];
	}
}

/*
 * Each colour attachment, and each resolveTexture a multisample one is resolved into at -endEncoding: that is written
 * as much as an attachment is, and a resolve into a surface of rows the GPU cannot take where they lie went into the
 * copy and never back into the surface.
 */
void
hm_shadow_targets(MTLRenderPassDescriptor *d, id<MTLCommandBuffer> cb)
{
	for (NSUInteger i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *c = [[d colorAttachments] objectAtIndexedSubscript:i];
		MTLStoreAction a = [c storeAction];

		hm_shadow_target([c texture], cb);
		if ([c texture] != nil && [c resolveTexture] != nil &&
		    (a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve || a == MTLStoreActionUnknown)) {
			hm_shadow_target([c resolveTexture], cb);
		}
	}
}

/* boot-arg metal_gmem=1: tiled rendering (render::Options::gmem) for a pass that can have it, GMEM or sysmem chosen by
 * what each cost such passes before (arcturus_engine_cb_set_gmem_tuned). Off by default: for CoreAnimation it won nothing
 * -- a pass of 23 draws took the GPU 5 ms in GMEM against 0.13 in sysmem, and SpringBoard's tour as a whole 7.1 ms a
 * command buffer against 6.5 -- since its passes touch little of the screen and read it back through framebuffer fetch,
 * which the texture unit does from GMEM at a quarter of its rate from memory. A game blending whole screens gains. */
BOOL
hm_gmem_on(void)
{
	static int on = -1;

	if (on < 0) {
		char val[64] = "";

		on = 1;
		if (hm_boot_arg_value("metal_gmem=", val, sizeof(val))) {
			on = atoi(val) != 0;
		}
	}
	return on != 0;
}

/*
 * The hardware's binning in a GMEM pass -- a pass over the draws first, so that each tile is given only the draws that
 * reach it -- on by default with ArcturusEngine hybrid GMEM (metal_gmem_binning=0 turns it off). */
BOOL
hm_binning_on(void)
{
	static int on = -1;

	if (on < 0) {
		char val[64] = "";

		on = 1;
		if (hm_boot_arg_value("metal_gmem_binning=", val, sizeof(val))) {
			on = atoi(val) != 0;
		}
	}
	return on != 0 && (hm_gmem_off() & 16) == 0;
}

/* boot-arg metal_gmem_off=N: GMEM's refinements off by the bits of N (arcturus_engine_cb_set_gmem_off; 8: the choice of GMEM
 * or sysmem by what each costs, arcturus_engine_cb_set_gmem_tuned; 16: the hardware's binning, where metal_gmem_binning=1
 * turns it on (hm_binning_on), arcturus_engine_cb_set_gmem_binning; 32: every fragment texture the null one, wrong pictures but each draw's time without
 * its texture reads, arcturus_engine_cb_set_null_fs_textures; 64: no barrier before a tile's fetch, the rasterizer's
 * ordering alone; 128: every draw of a GMEM pass in that ordering, no barrier (27.11: the Control Center 0.8 ms of GPU a
 * frame less, its pictures the same, but no frame more, and Maps' pan 62 -> 50); 256: CoreAnimation's path_blit and path_clear
 * as it asks for them, as metal_paths=0 does; 512: a pass's fetching draws counted as any other against metal_gmem_draws,
 * not weighted; 1024: a tile's fetch barrier with a wait for idle before its CACHE_INVALIDATE too, as before; 2048: the path
 * renderer's draws left out, a wrong picture, to time what they cost; 4096: a memoryless colour attachment stored when its
 * pass asks for that, as before; 16384: a fetching draw in sysmem with the barrier alone, its own primitives unordered,
 * as before -- RenderBox's icons then lose rows; 32768: a pass whose like cleared metal_gmem_draws last time recorded
 * both ways all the same, as before; 65536: GMEM shared among all of a pass's attachments, not those its like touched
 * lately, as before; 524288: every tile of a binned pass loaded and stored, primitives in it or not, as before;
 * 16777216: such a tile's draws run there as well, as before; 33554432: bins about as tall as wide, not strips of the
 * screen's width), for a bisect.
 * metal_gmem_cycle=N,N,...@SECONDS instead: each of those values in turn, SECONDS (20 when not given) each, from the
 * first command buffer on, and around again -- several settings timed in one boot, each change printed */
unsigned
hm_gmem_off(void)
{
	static int bits = -1;
	static unsigned cycle[8], cycleCount, cycleSeconds = 20, shown = ~0u;
	static double cycleFrom;

	if (bits < 0) {
		char val[128] = "";

		/* (fetching draws weighted, not 512 as it was for a while: one draw over the screen that reads what is under it --
		 * the glass, a dimming -- took 23 ms of the GPU in sysmem on a POCO X5 Pro, a pass of 27 with 23 of them
		 * 164, one of 512x224 with 8 of them 37; in tiles it reads the tile) */
		bits = strcmp(getprogname(), "backboardd") == 0 ? 128 : 0;
		if (hm_boot_arg_value("metal_gmem_off=", val, sizeof(val))) {
			bits = atoi(val);
		}
		if (hm_boot_arg_value("metal_gmem_cycle=", val, sizeof(val))) {
			const char *at = val;
			while (cycleCount < 8 && *at >= '0' && *at <= '9') {
				cycle[cycleCount++] = (unsigned)strtoul(at, (char **)&at, 10);
				at += *at == ',' ? 1 : 0;
			}
			if (*at == '@' && atoi(at + 1) > 0) {
				cycleSeconds = (unsigned)atoi(at + 1);
			}
			cycleFrom = hm_now();
		}
	}
	/* (and /private/var/tmp/darwin-gmem-off, when it is there, a number: in its place from then on, looked at periodically
	 * without trapping the timer on every command buffer) */
	{
		static uint32_t polls;
		static int fromFile = -1;
		if ((__atomic_fetch_add(&polls, 1, __ATOMIC_RELAXED) & 127u) == 0) {
			FILE *f = fopen("/private/var/tmp/darwin-gmem-off", "r");
			int v = -1;
			if (f != NULL) {
				if (fscanf(f, "%d", &v) != 1) v = -1;
				fclose(f);
			}
			const int prev = __atomic_exchange_n(&fromFile, v, __ATOMIC_RELAXED);
			if (v != prev && v >= 0) {
				hm_print("metal_gmem_off=%d from /private/var/tmp/darwin-gmem-off\n", v);
			}
		}
		const int cur = __atomic_load_n(&fromFile, __ATOMIC_RELAXED);
		if (cur >= 0) return (unsigned)cur;
	}
	if (cycleCount == 0) {
		return (unsigned)bits;
	}
	const unsigned i = (unsigned)((hm_now() - cycleFrom) / cycleSeconds) % cycleCount;
	if (i != shown) {
		shown = i;
		static unsigned turns;
		hm_print("metal_gmem_cycle: turn %u: metal_gmem_off=%u from now, for %u s\n", ++turns, cycle[i], cycleSeconds);
	}
	return cycle[i];
}

unsigned
hm_gmem_max_tiles(void)
{
	static int tiles = -1;

	if (tiles < 0) {
		char val[64] = "";

		tiles = 0;
		if (hm_boot_arg_value("metal_gmem_max_tiles=", val, sizeof(val))) {
			tiles = atoi(val);
		}
	}
	return (unsigned)tiles;
}

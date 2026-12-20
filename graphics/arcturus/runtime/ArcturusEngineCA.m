/*
 * The parts of the Metal plug-in that do not have a file of their own in plugin/ yet (plugin/plugin.h says what it is).
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin/plugin.h"

/* ============================================================================================================
 * The render pipeline state: one linked vertex + fragment program
 * ============================================================================================================ */

/* --- CoreAnimation's path renderer: where its coverage mask can be other than 0 (plugin/ca_paths.h says what and why)
 * ---------------------------------------------------------------------------------------------------------------------
 * The home screen's main pass, path_blit and path_clear over the whole screen for each stripe of the wallpaper: 36 ms on
 * the GPU; cut to the map, 18 (metal_gmem_cycle=0,256@20, logs/075602-run.log), 220 of their 480 draws in 2 s left out
 * and the rest cut to some 53 rectangles each. The picture is the same to the pixel. Boot-arg metal_paths=0 draws them as
 * CoreAnimation asks. */
#define HM_MASK_CUT_MAX 512         /* rectangles a cut draw may have; more and it goes as it is */

/* ============================================================================================================
 * The render encoder: one colour attachment, state by value, each draw one pass of arcturus-engine's
 * ============================================================================================================ */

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
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		on = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_trace=1") != NULL;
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
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		read = 1;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_skip=")) != NULL) {
			at += strlen("metal_skip=");
			for (size_t i = 0; i + 1 < sizeof(word) && at[i] != '\0' && at[i] != ' '; i++) {
				word[i] = at[i] == '_' ? ' ' : at[i];
			}
		}
	}
	return word[0] != '\0' ? word : NULL;
}

/* boot-arg metal_dump=cfg:NAME (a diagnostic): for draws whose program's name holds NAME, the first 128 bytes of each
 * fragment buffer, each content once (40 at most). An uber shader's loops run as many times as its configuration's bytes
 * say, so what one of its draws costs is in this buffer, not in its code */
static void
hm_dump_config(const char *program, arcturus_engine_buffer *const *buffers, const uint64_t *offsets, unsigned count)
{
	static char name[64];
	static int state = -1;
	static NSMutableSet *seen;

	if (state < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		const char *at;

		state = 0;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_dump=cfg:")) != NULL) {
			at += strlen("metal_dump=cfg:");
			for (size_t i = 0; i + 1 < sizeof(name) && at[i] != '\0' && at[i] != ' '; i++) name[i] = at[i];
			state = name[0] != '\0';
			seen = [[NSMutableSet alloc] init];
		}
	}
	if (state != 1 || program == NULL || strstr(program, name) == NULL || [seen count] >= 40) return;
	for (unsigned i = 0; i < count; i++) {
		if (buffers[i] == NULL) continue;
		const uint8_t *bytes = (const uint8_t *)arcturus_engine_buffer_contents(buffers[i]);
		const uint64_t length = arcturus_engine_buffer_length(buffers[i]);
		if (bytes == NULL || offsets[i] >= length) continue;
		const uint64_t n = length - offsets[i] < 128 ? length - offsets[i] : 128;
		char hex[2 * 128 + 1];
		for (uint64_t k = 0; k < n; k++) snprintf(hex + 2 * k, 3, "%02x", bytes[offsets[i] + k]);
		NSString *key = [NSString stringWithFormat:@"%u:%s", i, hex];
		if ([seen containsObject:key]) continue;
		[seen addObject:key];
		hm_print("cfg: %s fragment buffer %u (%llu bytes from %llu): %s\n", program, i, (unsigned long long)(length - offsets[i]),
			 (unsigned long long)offsets[i], hex);
	}
}

/*
 * YES for a draw of luma_boost, unless boot-arg metal_luma_boost=1. A library that has its own (an iOS 17
 * QuartzCore's, CA_QC_METALLIB off a Mac: the colour already drawn, by framebuffer fetch, through a LUT) gets it
 * drawn as a full-screen pass at 1.5 ms a draw, 83% of the GPU's timed passes (logs/224205-run.log,
 * metal_fps=draws); its stand-in there, inplace_copy, stores through texture 3 as an image, which a draw cannot
 * (logs/225648-run.log: backboardd aborted). The picture as it is -- what inplace_copy stands for -- is the draw
 * left out.
 */
static BOOL
hm_luma_boost_left_out(const char *program)
{
	static int keep = -1;

	if (program == NULL || strstr(program, "+luma_boost_l") == NULL) {
		return NO;
	}
	if (keep < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		keep = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_luma_boost=1") != NULL;
		HM_ONCE("luma_boost: %s (metal_luma_boost=1 draws it)\n", keep ? "drawn" : "left out, the picture as it is");
	}
	return !keep;
}

/* boot-arg metal_geom=SECONDS (a diagnostic): from SECONDS after the first draw on, 400 draws said with their vertices and
 * instances, and for CoreAnimation's path renderer the pixels each draw covers, read from its vertex buffers: path_blit's
 * rectangles (AxisAlignedRect at buffer 1) and path_rect's (PathRect at buffer 1, its clip-space padding in buffer 5) through the
 * matrix at buffer 2 -- what a draw of the pass costs is mostly how many pixels it covers, which its scissor does not say */
static void
hm_geom(const char *program, arcturus_engine_buffer *const *vs, const uint64_t *offsets, unsigned count, unsigned vertices, unsigned instances,
	unsigned baseInstance, const struct arcturus_engine_render_pass *pass)
{
	static int from = -2;
	static double start;
	static unsigned said;

	if (from == -2) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		from = -1;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_geom=")) != NULL) {
			from = atoi(at + strlen("metal_geom="));
			start = hm_now();
		}
	}
	if (from < 0 || said >= 400 || hm_now() - start < from || program == NULL) return;
	said++;
	const double W = pass->color0 != NULL ? arcturus_engine_texture_width(pass->color0) : 0;
	const double H = pass->color0 != NULL ? arcturus_engine_texture_height(pass->color0) : 0;
	const float *m = NULL;
	if (count > 2 && vs[2] != NULL && arcturus_engine_buffer_length(vs[2]) >= offsets[2] + 64) {
		m = (const float *)((const uint8_t *)arcturus_engine_buffer_contents(vs[2]) + offsets[2]);
	}
	double pixels = 0;
	BOOL known = NO;
	const BOOL blitRects = strstr(program, "path_blit_vert") != NULL, pathRects = strstr(program, "path_rect_vert") != NULL;
	if (m != NULL && count > 1 && vs[1] != NULL && W > 0 && (blitRects || pathRects)) {
		const unsigned stride = blitRects ? 24 : 20;
		const uint8_t *at = (const uint8_t *)arcturus_engine_buffer_contents(vs[1]) + offsets[1];
		const uint64_t room = arcturus_engine_buffer_length(vs[1]) - offsets[1];
		float pad = 0;
		if (pathRects && count > 5 && vs[5] != NULL && arcturus_engine_buffer_length(vs[5]) >= offsets[5] + 16) {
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
		const uint64_t room = arcturus_engine_buffer_length(vs[1]) - offsets[1];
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
		hm_print("geom: %s %u vertices x %u instances\n", program, vertices, instances);
	}
}

/* YES when the draw is to be left out (metal_skip); prints the kind once when tracing */
static BOOL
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

@implementation ArcturusRenderCommandEncoder

/* The public protocol is defined only in the AGX bundle on this phone (as MTLComputeCommandEncoder is); the @protocol()
 * reference compiles it into this image, and the catch-all finds every member's encoding through it. */
+ (void)load
{
	hm_adopt(self, @protocol(MTLRenderCommandEncoder), "MTLRenderCommandEncoder");
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
	NSMethodSignature *s = [super methodSignatureForSelector:sel];

	return s != nil ? s : hm_signature([self class], sel);
}

/* A refused binding or state (tile buffers, function tables, imageblocks ...) is remembered and the next draw is FAILED
 * by it, as the compute encoder does: a pass drawn without one of its inputs draws something, and that something would
 * look like a result. */
- (void)forwardInvocation:(NSInvocation *)invocation
{
	hm_forward(self, invocation);
	if (_refused[0] == '\0') {
		snprintf(_refused, sizeof(_refused), "-%s was refused on this encoder", sel_getName([invocation selector]));
	}
}

/* Reached for the 34 methods _MTLCommandEncoder declares ABSTRACT (their bodies are doesNotRecognizeSelector:): the
 * object and mesh stage setters, invalidateCompressedTexture: and setThreadgroupPackingDisabled: (overridden below).
 * They are members of <MTLRenderCommandEncoder>, so the usual sentence would be false; this one says what they are. */
- (void)doesNotRecognizeSelector:(SEL)sel
{
	hm_refusal(self, sel, hm_protocol_signature([self class], sel) != nil
			       ? "is abstract in the base command encoder (an object/mesh stage or compressed-texture method); "
				 "mesh shading is not served here"
			       : "is declared by no protocol in this process and implemented by nothing in its class chain; it raises");
	[super doesNotRecognizeSelector:sel];
}

- (instancetype)initWithDarwinCommandBuffer:(ArcturusCommandBuffer *)commandBuffer pass:(const struct arcturus_engine_render_pass *)pass
			       colorTexture:(ArcturusTexture *)texture
{
	return [self initWithDarwinCommandBuffer:commandBuffer pass:pass colorTexture:texture sub:NULL];
}

/* where this encoder's work is recorded: the command buffer's, or a sub-encoder's own */
- (arcturus_engine_cb *)darwinCb
{
	return _sub != NULL ? _sub : [_commandBuffer darwinCommandBuffer];
}

- (instancetype)initWithDarwinCommandBuffer:(ArcturusCommandBuffer *)commandBuffer pass:(const struct arcturus_engine_render_pass *)pass
			       colorTexture:(ArcturusTexture *)texture sub:(arcturus_engine_cb *)sub
{
	self = [super initWithCommandBuffer:commandBuffer];   /* retains the buffer; -endEncoding gives it back */
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;
	_sub = sub;
	_colorTexture = [texture retain];
	_pass = *pass;
	_frontFacingWinding = MTLWindingClockwise;   /* Metal's default */
	_vsTexDirty = YES;
	hm_mask_begin(&_pass, &_mask);
	return self;
}

- (void)darwinTakeResolves:(MTLRenderPassDescriptor *)descriptor
{
	for (NSUInteger i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *c = [[descriptor colorAttachments] objectAtIndexedSubscript:i];
		MTLStoreAction a = [c storeAction];

		if (c == nil || [c texture] == nil || [c resolveTexture] == nil) {
			continue;
		}
		_resolveFrom[i] = [(ArcturusTexture *)[c texture] retain];
		_resolveTo[i] = [(ArcturusTexture *)[c resolveTexture] retain];
		_resolveLevel[i] = (unsigned)[c resolveLevel];
		/* (the pass resolves into it itself when the descriptor said so: hm_store_of gave the core its RESOLVE) */
		_resolving[i] = _pass.resolve[i] == NULL &&
				(a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve || a == MTLStoreActionUnknown);
	}
}

- (void)dealloc
{
	for (unsigned i = 0; i < 8; i++) {
		[_resolveFrom[i] release];
		[_resolveTo[i] release];
	}
	[_colorTexture release];
	[_pipeline release];
	for (unsigned i = 0; i < HM_MAX_BUFFERS; i++) {
		[_vsBuffers[i] release];
		[_fsBuffers[i] release];
	}
	for (unsigned i = 0; i < HM_MAX_TEXTURES; i++) {
		[_fsTextures[i] release];
		[_vsTextures[i] release];
	}
	for (unsigned i = 0; i < HM_MAX_SAMPLERS; i++) {
		[_fsSamplers[i] release];
		[_vsSamplers[i] release];
	}
	[_scratch release];
	[_visibilityCounted release];
	ca_paths_end(&_mask);
	[super dealloc];
}

- (id)device { return [_commandBuffer device]; }

/* --- the pipeline --- */

- (void)setRenderPipelineState:(id)state
{
	if (state != nil && ![state isKindOfClass:[ArcturusRenderPipelineState class]]) {
		static int told;
		char what[160];
		snprintf(what, sizeof(what), "refused: a render pipeline state %p of class %s is not this device's:", (void *)state,
			 class_getName(object_getClass(state)));
		if (told++ < 4) hm_print_callers(what);
		else hm_print("%s\n", what);
		snprintf(_refused, sizeof(_refused), "the render pipeline state is not this device's");
		return;
	}
	[state retain];
	[_pipeline release];
	_pipeline = state;
}

/* --- viewport and scissor: stored, handed to the draw; unset means the whole attachment (znear 0, zfar 1) --- */

- (void)setViewport:(MTLViewport)viewport
{
	_viewport.x = viewport.originX;
	_viewport.y = viewport.originY;
	_viewport.width = viewport.width;
	_viewport.height = viewport.height;
	_viewport.znear = viewport.znear;
	_viewport.zfar = viewport.zfar;
	_hasViewport = YES;
}

- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count
{
	if (count != 1 || viewports == NULL) {
		hm_print("refused: %lu viewports; one viewport is served (no viewport arrays, no layer/viewport index output); the next draw is failed\n",
			 (unsigned long)count);
		snprintf(_refused, sizeof(_refused), "%lu viewports were set; one is served", (unsigned long)count);
		return;
	}
	[self setViewport:viewports[0]];
}

- (void)setScissorRect:(MTLScissorRect)rect
{
	_scissor.x = (unsigned)rect.x;
	_scissor.y = (unsigned)rect.y;
	_scissor.width = (unsigned)rect.width;
	_scissor.height = (unsigned)rect.height;
	_hasScissor = YES;
}

- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count
{
	if (count != 1 || rects == NULL) {
		hm_print("refused: %lu scissor rectangles; one is served; the next draw is failed\n", (unsigned long)count);
		snprintf(_refused, sizeof(_refused), "%lu scissor rectangles were set; one is served", (unsigned long)count);
		return;
	}
	[self setScissorRect:rects[0]];
}

/* --- the buffer tables, one per stage, stored by index as the compute encoder stores its own --- */

/* a buffer of this device at INDEX of TABLE, or the reason it cannot be; nil unbinds */
- (void)darwinBind:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index stage:(const char *)stage
	     table:(ArcturusBuffer **)table ptrs:(arcturus_engine_buffer **)ptrs offsets:(uint64_t *)offsets highest:(unsigned *)highest
{
	if (index >= HM_MAX_BUFFERS) {
		hm_print("refused: %s buffer index %lu is past ArcturusEngine's table of %d\n", stage, (unsigned long)index, HM_MAX_BUFFERS);
		snprintf(_refused, sizeof(_refused), "a %s buffer index past %d", stage, HM_MAX_BUFFERS);
		return;
	}
	if (buffer != nil && ![buffer isKindOfClass:[ArcturusBuffer class]]) {
		hm_print("refused: the %s buffer at index %lu is a %s, not a buffer of this device\n", stage, (unsigned long)index,
			 class_getName(object_getClass(buffer)));
		snprintf(_refused, sizeof(_refused), "the %s buffer at index %lu is not this device's", stage, (unsigned long)index);
		return;
	}
	if (table[index] != buffer) {
		[buffer retain];
		[table[index] release];
		table[index] = buffer;
		ptrs[index] = buffer != nil ? [(ArcturusBuffer *)buffer darwinBuffer] : NULL;
	}
	offsets[index] = offset;
	if (buffer != nil && index + 1 > *highest) {
		*highest = (unsigned)index + 1;
	}
}

- (void)setVertexBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	[self darwinBind:buffer offset:offset atIndex:index stage:"vertex" table:_vsBuffers ptrs:_vsBufPtr offsets:_vsOffsets highest:&_vsHighest];
}

- (void)setFragmentBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	[self darwinBind:buffer offset:offset atIndex:index stage:"fragment" table:_fsBuffers ptrs:_fsBufPtr offsets:_fsOffsets highest:&_fsHighest];
}

/* Metal's rule: this moves a buffer already bound at the index, so with nothing bound there is nothing to move */
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index < HM_MAX_BUFFERS && _vsBuffers[index] != nil) {
		_vsOffsets[index] = offset;
	}
}

- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index < HM_MAX_BUFFERS && _fsBuffers[index] != nil) {
		_fsOffsets[index] = offset;
	}
}

- (void)setVertexBuffers:(const id *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}

- (void)setFragmentBuffers:(const id *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}

/* Metal's shorthand for small constant data: a buffer here, because that is what a stage's binding is: a piece of the
 * command buffer's arena (hm_arena_*), or for more than an arena holds a buffer of its own, the encoder's until
 * -endEncoding; arcturus-engine keeps either alive past that until the GPU is done with it. */
- (ArcturusBuffer *)darwinScratch:(const void *)bytes length:(NSUInteger)length stage:(const char *)stage index:(NSUInteger)index
			      offset:(NSUInteger *)offset
{
	ArcturusBuffer *arena = [_commandBuffer darwinArenaBytes:bytes length:length offset:offset];

	if (arena != nil) {
		return arena;
	}
	*offset = 0;
	ArcturusBuffer *buffer = [[self device] newBufferWithBytes:bytes length:length options:0];

	if (buffer == nil) {
		snprintf(_refused, sizeof(_refused), "no scratch buffer for %lu %s bytes at index %lu", (unsigned long)length, stage, (unsigned long)index);
		return nil;
	}
	if (_scratch == nil) {
		_scratch = [[NSMutableArray alloc] init];
	}
	[_scratch addObject:buffer];
	[buffer release];
	return buffer;
}

- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger offset = 0;
	ArcturusBuffer *buffer = [self darwinScratch:bytes length:length stage:"vertex" index:index offset:&offset];

	if (buffer != nil) {
		[self setVertexBuffer:buffer offset:offset atIndex:index];
	}
}

- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger offset = 0;
	ArcturusBuffer *buffer = [self darwinScratch:bytes length:length stage:"fragment" index:index offset:&offset];

	if (buffer != nil) {
		[self setFragmentBuffer:buffer offset:offset atIndex:index];
	}
}

/* --- textures and samplers in a render stage: the fragment stage's go to the draw calls (SB6_FS_TEX, the prefetch), the
 * vertex stage's to arcturus_engine_cb_set_vertex_textures before each draw (SB6_VS_TEX); one path for both --- */
- (void)darwinSetTexture:(id)texture atIndex:(NSUInteger)index vertex:(BOOL)vertex
{
	const char *stage = vertex ? "vertex" : "fragment";
	if (index >= HM_MAX_TEXTURES) {
		hm_print("refused: %s texture index %lu is past ArcturusEngine's table of %d\n", stage, (unsigned long)index, HM_MAX_TEXTURES);
		snprintf(_refused, sizeof(_refused), "a %s texture index past %d", stage, HM_MAX_TEXTURES);
		return;
	}
	if (texture != nil && ![texture isKindOfClass:[ArcturusTexture class]]) {
		hm_print("refused: the %s texture at index %lu is a %s, not a texture of this device\n", stage, (unsigned long)index,
			 class_getName(object_getClass(texture)));
		snprintf(_refused, sizeof(_refused), "the %s texture at index %lu is not this device's", stage, (unsigned long)index);
		return;
	}
	ArcturusTexture **table = vertex ? _vsTextures : _fsTextures;
	arcturus_engine_texture **ptrs = vertex ? _vsTexPtr : _fsTexPtr;
	unsigned *highest = vertex ? &_vsHighestTexture : &_fsHighestTexture;
	if (table[index] != texture) {
		[texture retain];
		[table[index] release];
		table[index] = texture;
		ptrs[index] = texture != nil ? [(ArcturusTexture *)texture darwinTexture] : NULL;
	}
	if (vertex) {
		_vsTexDirty = YES;
	}
	[(ArcturusTexture *)texture darwinRefreshShadow];
	if (texture != nil && index + 1 > *highest) {
		*highest = (unsigned)index + 1;
	}
}
- (void)darwinSetSampler:(id)sampler atIndex:(NSUInteger)index vertex:(BOOL)vertex
{
	const char *stage = vertex ? "vertex" : "fragment";
	if (index >= HM_MAX_SAMPLERS) {
		hm_print("refused: %s sampler index %lu is past ArcturusEngine's table of %d\n", stage, (unsigned long)index, HM_MAX_SAMPLERS);
		snprintf(_refused, sizeof(_refused), "a %s sampler index past %d", stage, HM_MAX_SAMPLERS);
		return;
	}
	if (sampler != nil && ![sampler isKindOfClass:[ArcturusSamplerState class]]) {
		hm_print("refused: the %s sampler at index %lu is a %s, not a sampler state of this device\n", stage, (unsigned long)index,
			 class_getName(object_getClass(sampler)));
		snprintf(_refused, sizeof(_refused), "the %s sampler at index %lu is not this device's", stage, (unsigned long)index);
		return;
	}
	ArcturusSamplerState **table = vertex ? _vsSamplers : _fsSamplers;
	arcturus_engine_sampler **ptrs = vertex ? _vsSampPtr : _fsSampPtr;
	unsigned *highest = vertex ? &_vsHighestSampler : &_fsHighestSampler;
	if (table[index] != sampler) {
		[sampler retain];
		[table[index] release];
		table[index] = sampler;
		ptrs[index] = sampler != nil ? [(ArcturusSamplerState *)sampler darwinSampler] : NULL;
	}
	if (sampler != nil && index + 1 > *highest) {
		*highest = (unsigned)index + 1;
	}
	if (vertex) {
		_vsTexDirty = YES;
	}
}
- (void)setVertexTexture:(id)texture atIndex:(NSUInteger)index           { [self darwinSetTexture:texture atIndex:index vertex:YES]; }
- (void)setFragmentTexture:(id)texture atIndex:(NSUInteger)index         { [self darwinSetTexture:texture atIndex:index vertex:NO]; }
- (void)setVertexSamplerState:(id)sampler atIndex:(NSUInteger)index      { [self darwinSetSampler:sampler atIndex:index vertex:YES]; }
- (void)setFragmentSamplerState:(id)sampler atIndex:(NSUInteger)index    { [self darwinSetSampler:sampler atIndex:index vertex:NO]; }

- (void)setVertexSamplerState:(id)sampler lodMinClamp:(float)lodMinClamp lodMaxClamp:(float)lodMaxClamp atIndex:(NSUInteger)index
{
	(void)lodMinClamp; (void)lodMaxClamp;
	[self setVertexSamplerState:sampler atIndex:index];
}

- (void)setFragmentSamplerState:(id)sampler lodMinClamp:(float)lodMinClamp lodMaxClamp:(float)lodMaxClamp atIndex:(NSUInteger)index
{
	(void)lodMinClamp; (void)lodMaxClamp;
	[self setFragmentSamplerState:sampler atIndex:index];
}

- (void)setVertexTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexTexture:textures[i] atIndex:range.location + i];
	}
}

- (void)setFragmentTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentTexture:textures[i] atIndex:range.location + i];
	}
}

- (void)setVertexSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexSamplerState:samplers[i] atIndex:range.location + i];
	}
}

- (void)setFragmentSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentSamplerState:samplers[i] atIndex:range.location + i];
	}
}

- (void)setVertexSamplerStates:(const id *)samplers lodMinClamps:(const float *)lodMinClamps lodMaxClamps:(const float *)lodMaxClamps withRange:(NSRange)range
{
	(void)lodMinClamps; (void)lodMaxClamps;
	[self setVertexSamplerStates:samplers withRange:range];
}

- (void)setFragmentSamplerStates:(const id *)samplers lodMinClamps:(const float *)lodMinClamps lodMaxClamps:(const float *)lodMaxClamps withRange:(NSRange)range
{
	(void)lodMinClamps; (void)lodMaxClamps;
	[self setFragmentSamplerStates:samplers withRange:range];
}

/* The SPI that binds a texture and its sampler in one message (QuartzCore's image passes send it): the two public
 * setters, each with its own index, as the selector's words say */
- (void)setFragmentTexture:(id)texture atTextureIndex:(NSUInteger)textureIndex samplerState:(id)sampler atSamplerIndex:(NSUInteger)samplerIndex
{
	[self setFragmentTexture:texture atIndex:textureIndex];
	[self setFragmentSamplerState:sampler atIndex:samplerIndex];
}

- (void)setVertexTexture:(id)texture atTextureIndex:(NSUInteger)textureIndex samplerState:(id)sampler atSamplerIndex:(NSUInteger)samplerIndex
{
	[self setVertexTexture:texture atIndex:textureIndex];
	[self setVertexSamplerState:sampler atIndex:samplerIndex];
}

/* --- rasterizer state: what step one fixes, said once when asked to change --- */

/* Culling and the front face: the pass struct's CULL_MODE and WINDING, which every draw after reads (arcturus-engine's
 * GRAS_SU_CNTL; which winding FRONT_CW is was measured on the phone, probe 9cu) */
- (void)setCullMode:(MTLCullMode)cullMode
{
	_pass.cull_mode = (unsigned)cullMode;
}

- (void)setFrontFacingWinding:(MTLWinding)winding
{
	_frontFacingWinding = winding;
	_pass.winding = (unsigned)winding;
}

- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode
{
	if (fillMode != MTLTriangleFillModeFill) {
		hm_print("refused: triangle fill mode %lu (1 lines); VPC/PC_POLYGON_MODE are fixed at triangles in step one; the next draw is failed\n",
			 (unsigned long)fillMode);
		snprintf(_refused, sizeof(_refused), "triangle fill mode %lu is not served", (unsigned long)fillMode);
	}
}

/* Clip is Metal's default and what GRAS_CL_CNTL has (near and far clip enabled); clamping is a bit nothing sets yet */
- (void)setDepthClipMode:(MTLDepthClipMode)mode
{
	if (mode != MTLDepthClipModeClip) {
		HM_ONCE("depth clip mode %lu (clamp) was set; step one clips, and without a depth attachment the difference is not visible\n",
			(unsigned long)mode);
	}
}

/* The depth test each later draw runs (nil: Metal's default, no test). A foreign object fails the next draw by name;
 * a test with no depth attachment is arcturus-engine's refusal at the draw. */
- (void)setDepthStencilState:(id)state
{
	if (state == nil) {
		_pass.depth_state_set = 0;
		_pass.stencil_state_set = 0;
		return;
	}
	if (![state isKindOfClass:[ArcturusDepthStencilState class]]) {
		hm_print("refused: a depth/stencil state that is a %s, not one of this device's; the next draw is failed\n", class_getName(object_getClass(state)));
		snprintf(_refused, sizeof(_refused), "a depth/stencil state that is not this device's was bound");
		return;
	}
	_pass.depth_state_set = 1;
	_pass.depth_compare = [(ArcturusDepthStencilState *)state darwinDepthCompare];
	_pass.depth_write = [(ArcturusDepthStencilState *)state darwinDepthWrite] ? 1 : 0;
	/* Metal ignores the stencil half on a pass with no stencil attachment; so does this, rather than fail the draw */
	_pass.stencil_state_set = [(ArcturusDepthStencilState *)state darwinStencil] && _pass.stencil != NULL;
	_pass.stencil_front = *[(ArcturusDepthStencilState *)state darwinStencilFront];
	_pass.stencil_back = *[(ArcturusDepthStencilState *)state darwinStencilBack];
}

/* the blend colour is the encoder's state each later draw reads (the BlendColor / BlendAlpha factors) */
- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha
{
	_pass.blend_color[0] = red;
	_pass.blend_color[1] = green;
	_pass.blend_color[2] = blue;
	_pass.blend_color[3] = alpha;
}

/* inert given the fixed state, each said once: there is no depth and no stencil, so a depth bias or a stencil reference
 * changes nothing a draw here could show */

- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp
{
	if (depthBias != 0.0f || slopeScale != 0.0f || clamp != 0.0f) {
		HM_ONCE("a depth bias (%g, slope %g, clamp %g) was set; there is no depth attachment, so it is not applied\n",
			(double)depthBias, (double)slopeScale, (double)clamp);
	}
}

/* the references each later draw compares against (Metal's are 32 bits; the plane is 8, and the test reads the low 8) */
- (void)setStencilReferenceValue:(uint32_t)value
{
	_pass.stencil_front_reference = value & 0xff;
	_pass.stencil_back_reference = value & 0xff;
}

- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back
{
	_pass.stencil_front_reference = front & 0xff;
	_pass.stencil_back_reference = back & 0xff;
}

/* the draws after this count into the pass's visibility result buffer at OFFSET (arcturus-engine checks the mode, the
 * buffer and the offset at each draw, and refuses by name) */
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset
{
	_pass.visibility_mode = (unsigned)mode;
	_pass.visibility_offset = offset;
}

- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const MTLVertexAmplificationViewMapping *)mappings
{
	(void)mappings;
	if (count > 1) {
		hm_print("refused: vertex amplification count %lu; profile 0 amplifies nothing; the next draw is failed\n", (unsigned long)count);
		snprintf(_refused, sizeof(_refused), "vertex amplification count %lu is not served", (unsigned long)count);
	}
}

/* --- store actions set during the pass (Metal allows them when the descriptor said Unknown) --- */

- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index
{
	if (hm_fps_on()) {
		static unsigned told;
		if (told++ < 6) hm_print("fps: ... -setColorStoreAction:%lu atIndex:%lu\n", (unsigned long)action, (unsigned long)index);
	}
	BOOL resolves = action == MTLStoreActionMultisampleResolve || action == MTLStoreActionStoreAndMultisampleResolve;
	unsigned store;

	if (index >= 8 || (index == 0 ? _pass.color0 == NULL : _pass.more[index - 1].texture == NULL)) {
		hm_print("refused: a store action for colour attachment %lu, which this pass does not have; the next draw is failed\n", (unsigned long)index);
		snprintf(_refused, sizeof(_refused), "a store action for colour attachment %lu, which the pass does not have", (unsigned long)index);
		return;
	}
	if ((action != MTLStoreActionStore && action != MTLStoreActionDontCare && action != MTLStoreActionUnknown && !resolves) ||
	    (resolves && _resolveTo[index] == nil)) {
		hm_print("refused: colour store action %lu at %lu%s; Store, DontCare and a resolve into the pass's resolveTexture are served; the next "
			 "draw is failed\n", (unsigned long)action, (unsigned long)index, resolves ? " with no resolveTexture" : "");
		snprintf(_refused, sizeof(_refused), "colour store action %lu at %lu is not served", (unsigned long)action, (unsigned long)index);
		return;
	}
	if (_pass.resolve[index] != NULL) {
		/* the core resolves this one (the descriptor's resolve: hm_store_of): a resolve keeps it so, the samples kept or
		 * not by the action; a plain Store or DontCare takes the resolve away */
		store = action == MTLStoreActionMultisampleResolve ? (unsigned)MTLStoreActionDontCare
		      : action == MTLStoreActionStoreAndMultisampleResolve || action == MTLStoreActionUnknown ? (unsigned)MTLStoreActionStore : (unsigned)action;
		if (!resolves && action != MTLStoreActionUnknown) _pass.resolve[index] = NULL;
	} else {
		_resolving[index] = resolves;
		/* (the samples a resolve reads are stored: hm_store_of) */
		store = resolves || action == MTLStoreActionUnknown ? (unsigned)MTLStoreActionStore : (unsigned)action;
	}
	if (index == 0) {
		_pass.store_action = store;
	} else {
		_pass.more[index - 1].store_action = store;
	}
}

- (void)setDepthStoreAction:(MTLStoreAction)action
{
	if (hm_fps_on()) {
		static unsigned told;
		if (told++ < 3) hm_print("fps: ... -setDepthStoreAction:%lu\n", (unsigned long)action);
	}
	if (_pass.depth == NULL) {
		HM_ONCE("a depth store action (%lu) was set on a pass with no depth attachment; nothing to store\n", (unsigned long)action);
		return;
	}
	_pass.depth_store_action = action == MTLStoreActionUnknown ? (unsigned)MTLStoreActionStore : (unsigned)action;
}

- (void)setStencilStoreAction:(MTLStoreAction)action
{
	if (hm_fps_on()) {
		static unsigned told;
		if (told++ < 3) hm_print("fps: ... -setStencilStoreAction:%lu\n", (unsigned long)action);
	}
	if (_pass.stencil == NULL) {
		HM_ONCE("a stencil store action (%lu) was set on a pass with no stencil attachment; nothing to store\n", (unsigned long)action);
		return;
	}
	_pass.stencil_store_action = action == MTLStoreActionUnknown ? (unsigned)MTLStoreActionStore : (unsigned)action;
}

- (void)setColorStoreActionOptions:(MTLStoreActionOptions)options atIndex:(NSUInteger)index
{
	HM_ONCE("colour store action options %#lx at index %lu; one sample here, no custom sample positions to keep\n", (unsigned long)options, (unsigned long)index);
}

- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)options
{
	HM_ONCE("depth store action options %#lx on a pass with no depth attachment\n", (unsigned long)options);
}

- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)options
{
	HM_ONCE("stencil store action options %#lx on a pass with no stencil attachment\n", (unsigned long)options);
}

/* --- the draws --- */

/*
 * One whole pass of arcturus-engine's per call (begin, the state, the draw, the flushes that put the colour in memory): the
 * C interface's shape, chosen over a pass object because the private tree measured 41 us of fixed cost per draw and
 * nothing here yet draws more than once per pass. In sysmem mode Load and DontCare are the same thing (the RB writes the
 * memory as it draws, there is no tile to load into). A Clear belongs to the pass, not to each draw: the first draw
 * carries it (arcturus-engine fills the attachment with the 2D engine before that draw), and once it is recorded the
 * stored action becomes Load, so a second draw does not wipe the first; an encoder that ends with the Clear unspent
 * records it alone at -endEncoding. arcturus-engine judges the rest -- the program against the attachment's format, the primitive,
 * a zero vertex count, an instance count other than 1, a viewport or scissor outside the target, the buffer tables (step
 * one: empty) -- and refuses by name; the command buffer then ends in error with that sentence, printed here as well.
 */
- (void)darwinDraw:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances
{
	[self darwinDraw:primitive vertexStart:start vertexCount:count instanceCount:instances indexBuffer:nil indexType:MTLIndexTypeUInt16
	     indexOffset:0 baseVertex:0 baseInstance:0];
}

/* the draws in one: INDEX_BUFFER non-nil is an indexed draw (COUNT its indices, START unread); timed for metal_fps */
- (void)darwinDraw:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances
       indexBuffer:(id)indexBuffer indexType:(MTLIndexType)indexType indexOffset:(NSUInteger)indexOffset baseVertex:(NSInteger)baseVertex
      baseInstance:(NSUInteger)baseInstance
{
	const double began = hm_fps_on() ? hm_now() : 0;
	uint64_t tpidr = 0;

	if (began != 0) __asm__ volatile("mrs %0, TPIDR_EL0" : "=r"(tpidr));   /* (the processor number: set_thread_registers, cswitch.s) */
	if (began != 0 && hm_sampling()) {
		static dispatch_once_t once;
		dispatch_once(&once, ^{
			pthread_t th;
			pthread_create(&th, NULL, hm_sampler, NULL);
		});
		hm_sample_thread = mach_thread_self();
	}
	/* (and the process's page faults across the call: a draw call's words written into memory malloc gave back to the
	 * system fault the pages in again -- time the sampler counts at the writing instruction) */
	task_events_info_data_t ev0 = {0}, ev1 = {0};
	mach_msg_type_number_t evn = TASK_EVENTS_INFO_COUNT;
	if (began != 0 && hm_sampling()) task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&ev0, &evn);
	[self darwinDrawOnce:primitive vertexStart:start vertexCount:count instanceCount:instances indexBuffer:indexBuffer indexType:indexType
		 indexOffset:indexOffset baseVertex:baseVertex baseInstance:baseInstance];
	if (began != 0 && hm_sampling()) {
		evn = TASK_EVENTS_INFO_COUNT;
		if (task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&ev1, &evn) == KERN_SUCCESS) {
			__atomic_add_fetch(&hm_draw_faults, (uint64_t)(ev1.faults - ev0.faults), __ATOMIC_RELAXED);
			__atomic_add_fetch(&hm_draw_faulted_calls, 1, __ATOMIC_RELAXED);
		}
		const mach_port_t me = hm_sample_thread;
		hm_sample_thread = 0;
		mach_port_deallocate(mach_task_self(), me);
	}
	if (began != 0) hm_fps_drew(hm_now() - began, (unsigned)(tpidr & 0xfff));
	if (began != 0) hm_fps.lastTpidr = tpidr;
}

/* A draw of CoreAnimation's path renderer, or one that writes its mask, against the map (ca_paths.h): YES when it has
 * been drawn here (path_blit and path_clear, cut to the map, or not at all), NO when it is to be drawn as it is (the map
 * brought up to date with it first) */
- (BOOL)darwinPathDraw:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
	 instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)baseInstance
{
	const unsigned role = [_pipeline darwinPathRole];
	const struct ca_paths_viewport vp = _hasViewport ? (struct ca_paths_viewport){_viewport.x, _viewport.y, _viewport.width, _viewport.height}
						      : (struct ca_paths_viewport){0, 0, _mask.width, _mask.height};
	arcturus_engine_buffer *vs[HM_MAX_BUFFERS];

	for (unsigned i = 0; i < _vsHighest; i++) {
		vs[i] = _vsBuffers[i] != nil ? [_vsBuffers[i] darwinBuffer] : NULL;
	}
	if (role == CA_PATH_NONE) {
		if ([_pipeline darwinColorWrites] >> CA_PATHS_MASK & 1) {
			ca_paths_fill(&_mask);
			hm_paths_stat.fills++;
			strlcpy(hm_paths_stat.fillBy, arcturus_engine_program_name([_pipeline darwinProgram]), sizeof(hm_paths_stat.fillBy));
		}
		return NO;
	}
	/* (metal_gmem_off's 2048, a measurement: the path renderer's draws left out, to time the pass without them) */
	if ((hm_gmem_off() & 2048) != 0) {
		return YES;
	}
	const float *m = hm_vs_bytes(vs, _vsOffsets, _vsHighest, 2, 64);
	if (role == CA_PATH_RECT || role == CA_PATH_CUBIC) {
		const uint8_t *edges = hm_vs_bytes(vs, _vsOffsets, _vsHighest, 1, 1);
		const uint64_t room = edges != NULL ? arcturus_engine_buffer_length(vs[1]) - _vsOffsets[1] : 0;

		if (!ca_paths_cover(&_mask, (enum ca_path_role)role, [_pipeline darwinPathShift], &vp, m, hm_vs_bytes(vs, _vsOffsets, _vsHighest, 5, 16),
				    edges, room, (unsigned)instances, (unsigned)baseInstance)) {
			ca_paths_fill(&_mask);
			hm_paths_stat.fills++;
			strlcpy(hm_paths_stat.fillBy, "(edges it could not read)", sizeof(hm_paths_stat.fillBy));
		}
		return NO;
	}
	/* path_blit, path_clear: four vertices a rectangle (buffer 1), through the matrix at buffer 2 */
	const uint8_t *rects = hm_vs_bytes(vs, _vsOffsets, _vsHighest, 1, (uint64_t)(baseInstance + instances) * 24);
	if (m == NULL || rects == NULL || count != 4 || primitive != MTLPrimitiveTypeTriangleStrip || start != 0) {
		return NO;
	}
	rects += (size_t)baseInstance * 24;
	uint8_t cut[HM_MASK_CUT_MAX * 24];
	const int n = [_pipeline darwinPathKeepsOnZero] ? ca_paths_cut(&_mask, &vp, m, rects, (unsigned)instances, cut, HM_MASK_CUT_MAX) : -1;
	_inPathDraw = YES;
	hm_paths_stat.cut += n > 0, hm_paths_stat.rects += n > 0 ? (unsigned)n : 0, hm_paths_stat.left += n == 0, hm_paths_stat.asIs += n < 0;
	if (n > 0) {
		ArcturusBuffer *old = [_vsBuffers[1] retain];
		const uint64_t oldOffset = _vsOffsets[1];

		[self setVertexBytes:cut length:(NSUInteger)n * 24 atIndex:1];
		[self darwinDrawOnce:primitive vertexStart:start vertexCount:count instanceCount:(NSUInteger)n indexBuffer:nil indexType:MTLIndexTypeUInt16
			 indexOffset:0 baseVertex:0 baseInstance:0];
		[self setVertexBuffer:old offset:oldOffset atIndex:1];
		[old release];
	} else if (n < 0) {
		[self darwinDrawOnce:primitive vertexStart:start vertexCount:count instanceCount:instances indexBuffer:nil indexType:MTLIndexTypeUInt16
			 indexOffset:0 baseVertex:0 baseInstance:baseInstance];
	}
	/* (n 0: the mask is 0 under every rectangle, so the draw would change nothing) */
	_inPathDraw = NO;
	if ([_pipeline darwinPathZeroes]) {
		const unsigned scissor[4] = {_scissor.x, _scissor.y, _scissor.width, _scissor.height};
		static unsigned told;
		unsigned before = 0, after = 0;
		if (told < 2) {
			for (unsigned b = 0; b < _mask.bands; b++) before += _mask.hi[b] > _mask.lo[b];
		}
		ca_paths_zeroed(&_mask, &vp, m, rects, (unsigned)instances, _hasScissor ? scissor : NULL);
		/* (once or twice: a draw that wrote 0 and emptied no band of the map -- its rectangles, as the map read them) */
		if (told < 2) {
			for (unsigned b = 0; b < _mask.bands; b++) after += _mask.hi[b] > _mask.lo[b];
		}
		if (before != 0 && after == before && told < 2) {
			told++;
			NSMutableString *line = [NSMutableString string];
			for (unsigned i = 0; i < instances && i < 16; i++) {
				const float *r = (const float *)(rects + (size_t)i * 24);
				[line appendFormat:@" (%.4f,%.4f)-(%.4f,%.4f)", vp.x + (r[0] * m[0] + m[12] + 1) * 0.5 * vp.w, vp.y + (1 - (r[1] * m[5] + m[13])) * 0.5 * vp.h,
					vp.x + (r[2] * m[0] + m[12] + 1) * 0.5 * vp.w, vp.y + (1 - (r[3] * m[5] + m[13])) * 0.5 * vp.h];
			}
			hm_print("paths: %s wrote 0 and emptied none of %u bands; viewport %g,%g %gx%g, scissor %s %u,%u %ux%u; its %lu rectangles:%s\n",
				 role == CA_PATH_BLIT ? "path_blit" : "path_clear", before, vp.x, vp.y, vp.w, vp.h, _hasScissor ? "set" : "none", _scissor.x,
				 _scissor.y, _scissor.width, _scissor.height, (unsigned long)instances, [line UTF8String]);
		}
	}
	return YES;
}

- (void)darwinDrawOnce:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances
	   indexBuffer:(id)indexBuffer indexType:(MTLIndexType)indexType indexOffset:(NSUInteger)indexOffset baseVertex:(NSInteger)baseVertex
	  baseInstance:(NSUInteger)baseInstance
{
	if (_mask.bands != 0 && !_inPathDraw && _pipeline != nil && indexBuffer == nil && _indirectArgs == nil && _refused[0] == '\0' &&
	    [self darwinPathDraw:primitive vertexStart:start vertexCount:count instanceCount:instances baseInstance:baseInstance]) {
		return;
	}
	arcturus_engine_cb *cb = [self darwinCb];
	int drawn;
	/* an indirect draw's buffer, taken here so that no return below leaves it for the next draw */
	id indirectArgs = _indirectArgs;
	NSUInteger indirectOffset = _indirectOffset;
	_indirectArgs = nil;

	if (_pipeline == nil) {
		hm_print("refused: a draw with no render pipeline state; the command buffer is failed\n");
		arcturus_engine_cb_refuse(cb, "a draw with no render pipeline state");
		return;
	}
	if (_refused[0] != '\0') {
		hm_print("refused: this draw, because %s; the command buffer is failed\n", _refused);
		arcturus_engine_cb_refuse(cb, _refused);
		return;
	}
	if (hm_canary_on()) {
		for (unsigned i = 0; i < _vsHighest; i++) {
			if (_vsBuffers[i] != nil) [_commandBuffer darwinCanaryNote:_vsBuffers[i] offset:_vsOffsets[i] stage:0 index:i];
		}
		for (unsigned i = 0; i < _fsHighest; i++) {
			if (_fsBuffers[i] != nil) [_commandBuffer darwinCanaryNote:_fsBuffers[i] offset:_fsOffsets[i] stage:1 index:i];
		}
	}
	if (hm_timeline_on()) {
		for (unsigned i = 0; i < _fsHighestTexture; i++) {
			if (_fsTextures[i] != nil) {
				unsigned kind = [_fsTextures[i] darwinStorageKind];
				const unsigned origin = arcturus_engine_texture_origin(_fsTexPtr[i]);
				if (origin == 2) kind = 2;   /* (over a buffer's rows: counted where managed was, which iOS has not) */
				if (origin == 3) kind = 5;   /* (compressed) */
				const double bytes = 4.0 * [_fsTextures[i] width] * [_fsTextures[i] height];
				if (kind < 6 && bytes >= 65536) {
					pthread_mutex_lock(&hm_fps.lock);
					hm_fps.sampledBytes[kind] += bytes;
					/* ...and by size and origin, the 16 first kinds seen */
					const unsigned w = (unsigned)[_fsTextures[i] width], h = (unsigned)[_fsTextures[i] height];
					unsigned k = 0;
					while (k < 16 && hm_fps.bySize[k].bytes != 0 && !(hm_fps.bySize[k].w == w && hm_fps.bySize[k].h == h && hm_fps.bySize[k].origin == origin)) k++;
					if (k < 16) {
						hm_fps.bySize[k].w = w, hm_fps.bySize[k].h = h, hm_fps.bySize[k].origin = origin;
						hm_fps.bySize[k].bytes += bytes;
					}
					pthread_mutex_unlock(&hm_fps.lock);
				}
			}
		}
	}
	if (_vsTexDirty || _vsHighestTexture != 0 || _vsHighestSampler != 0) {
		arcturus_engine_cb_set_vertex_textures(cb, _vsTexPtr, _vsHighestTexture, _vsSampPtr, _vsHighestSampler);
		_vsTexDirty = NO;
	}
	arcturus_engine_program *program = [_pipeline darwinProgramFor:_fsBufPtr offsets:_fsOffsets count:_fsHighest];

	hm_dump_config(arcturus_engine_program_name(program), _fsBufPtr, _fsOffsets, _fsHighest);
	hm_geom(arcturus_engine_program_name(program), _vsBufPtr, _vsOffsets, _vsHighest, (unsigned)count, (unsigned)instances, (unsigned)baseInstance, &_pass);
	if (hm_trace_draw([_pipeline darwinProgram], arcturus_engine_program_name([_pipeline darwinProgram]), &_pass, _fsTexPtr, _fsHighestTexture, (unsigned)primitive, 0)) {
		return;
	}
	if (hm_luma_boost_left_out(arcturus_engine_program_name([_pipeline darwinProgram]))) {
		return;
	}
	if (indexBuffer != nil && ![indexBuffer isKindOfClass:[ArcturusBuffer class]]) {
		hm_print("refused: an indexed draw from a %s, not a buffer of this device; the command buffer is failed\n", class_getName(object_getClass(indexBuffer)));
		arcturus_engine_cb_refuse(cb, "an indexed draw from a buffer that is not this device's");
		return;
	}
	/* a word this encoder has not counted into yet starts from zero: Metal's result is the pass's count */
	if (_pass.visibility_mode != 0) {
		if (_visibilityCounted == nil) _visibilityCounted = [[NSMutableIndexSet alloc] init];
		_pass.visibility_reset = ![_visibilityCounted containsIndex:(NSUInteger)(_pass.visibility_offset / 8)];
	}
	if (indirectArgs != nil) {
		if (![indirectArgs isKindOfClass:[ArcturusBuffer class]]) {
			hm_print("refused: an indirect draw whose arguments are in a %s, not a buffer of this device; the command buffer is failed\n",
				 class_getName(object_getClass(indirectArgs)));
			arcturus_engine_cb_refuse(cb, "an indirect draw's arguments in a buffer that is not this device's");
			return;
		}
		arcturus_engine_cb_set_indirect(cb, [(ArcturusBuffer *)indirectArgs darwinBuffer], (uint64_t)indirectOffset);
	}
	const double coreBegan = hm_fps_on() ? hm_now() : 0;
	if (indexBuffer != nil) {
		drawn = arcturus_engine_cb_draw_indexed(cb, program, &_pass, _hasViewport ? &_viewport : NULL, _hasScissor ? &_scissor : NULL,
						     (unsigned)primitive, (unsigned)count, (unsigned)indexType, [(ArcturusBuffer *)indexBuffer darwinBuffer],
						     (uint64_t)indexOffset, (unsigned)instances, (int)baseVertex, (unsigned)baseInstance, _vsBufPtr, _vsOffsets, _vsHighest, _fsBufPtr,
						     _fsOffsets, _fsHighest, _fsTexPtr, _fsHighestTexture, _fsSampPtr, _fsHighestSampler);
	} else {
		drawn = arcturus_engine_cb_draw3(cb, program, &_pass, _hasViewport ? &_viewport : NULL, _hasScissor ? &_scissor : NULL,
					      (unsigned)primitive, (unsigned)start, (unsigned)count, (unsigned)instances, (unsigned)baseInstance,
					      _vsBufPtr, _vsOffsets, _vsHighest, _fsBufPtr, _fsOffsets, _fsHighest, _fsTexPtr, _fsHighestTexture, _fsSampPtr, _fsHighestSampler);
	}
	if (coreBegan != 0) hm_fps_core(hm_now() - coreBegan);
	if (drawn == 0 && _pass.visibility_mode != 0) {
		[_visibilityCounted addIndex:(NSUInteger)(_pass.visibility_offset / 8)];
	}
	if (drawn != 0) {
		hm_print("refused: a draw of %s, primitive %lu, %lu vertices from %lu, %lu instance(s), load %u store %u, %u vertex and %u fragment "
			 "buffer slots: %s\n", arcturus_engine_program_name([_pipeline darwinProgram]), (unsigned long)primitive, (unsigned long)count,
			 (unsigned long)start, (unsigned long)instances, _pass.load_action, _pass.store_action, _vsHighest, _fsHighest, arcturus_engine_error());
		arcturus_engine_cb_refuse(cb, arcturus_engine_error());
		return;
	}
	hm_spend_clears(&_pass);   /* the fills are recorded: the pass's later draws load what they left */
}

- (void)drawPrimitives:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
{
	[self darwinDraw:primitive vertexStart:start vertexCount:count instanceCount:1];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances
{
	[self darwinDraw:primitive vertexStart:start vertexCount:count instanceCount:instances];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances
	  baseInstance:(NSUInteger)baseInstance
{
	[self darwinDraw:primitive vertexStart:start vertexCount:count instanceCount:instances indexBuffer:nil indexType:MTLIndexTypeUInt16
	     indexOffset:0 baseVertex:0 baseInstance:baseInstance];
}

/* Indirect, patch and mesh draws: each is refused by name AND fails the command buffer at once, because a draw that
 * vanishes without a word is the worst outcome available (the compute encoder's indirect dispatch rule). Indirect ones
 * need a grid read by the GPU, patches the tessellation stages (HS/DS off here), mesh draws the object/mesh stages. */
- (void)darwinRefuseDraw:(SEL)sel what:(const char *)what
{
	hm_refusal(self, sel, what);
	arcturus_engine_cb_refuse([self darwinCb], "a draw of a kind that is not served (indexed, indirect, patches or mesh)");
}

/* Indexed draws: arcturus-engine's 7-word CP_DRAW_INDX_OFFSET with Metal's primitive restart; it refuses by name what it
 * does not serve (a negative base vertex, an offset that is not a multiple of the index size) */
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexCount:(NSUInteger)indexCount indexType:(MTLIndexType)indexType
		  indexBuffer:(id)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset
{
	if (indexBuffer == nil) {
		hm_print("refused: an indexed draw with no index buffer; the command buffer is failed\n");
		arcturus_engine_cb_refuse([self darwinCb], "an indexed draw with no index buffer");
		return;
	}
	[self darwinDraw:primitive vertexStart:0 vertexCount:indexCount instanceCount:1 indexBuffer:indexBuffer indexType:indexType
	     indexOffset:indexBufferOffset baseVertex:0 baseInstance:0];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexCount:(NSUInteger)indexCount indexType:(MTLIndexType)indexType
		  indexBuffer:(id)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instances
{
	if (indexBuffer == nil) {
		hm_print("refused: an indexed draw with no index buffer; the command buffer is failed\n");
		arcturus_engine_cb_refuse([self darwinCb], "an indexed draw with no index buffer");
		return;
	}
	[self darwinDraw:primitive vertexStart:0 vertexCount:indexCount instanceCount:instances indexBuffer:indexBuffer indexType:indexType
	     indexOffset:indexBufferOffset baseVertex:0 baseInstance:0];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexCount:(NSUInteger)indexCount indexType:(MTLIndexType)indexType
		  indexBuffer:(id)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instances
		   baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance
{
	if (indexBuffer == nil) {
		hm_print("refused: an indexed draw with no index buffer; the command buffer is failed\n");
		arcturus_engine_cb_refuse([self darwinCb], "an indexed draw with no index buffer");
		return;
	}
	[self darwinDraw:primitive vertexStart:0 vertexCount:indexCount instanceCount:instances indexBuffer:indexBuffer indexType:indexType
	     indexOffset:indexBufferOffset baseVertex:baseVertex baseInstance:baseInstance];
}

/* Indirect draws: the counts, starts and bases are read by the GPU as it runs the draw (CP_DRAW_INDIRECT_MULTI), so
 * the counts handed on here are placeholders the core does not read */
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexType:(MTLIndexType)indexType indexBuffer:(id)indexBuffer
	    indexBufferOffset:(NSUInteger)indexBufferOffset indirectBuffer:(id)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset
{
	if (indexBuffer == nil || indirectBuffer == nil) {
		hm_print("refused: an indirect indexed draw with no %s; the command buffer is failed\n", indexBuffer == nil ? "index buffer" : "argument buffer");
		arcturus_engine_cb_refuse([self darwinCb], "an indirect indexed draw with a buffer missing");
		return;
	}
	_indirectArgs = indirectBuffer;
	_indirectOffset = indirectBufferOffset;
	[self darwinDraw:primitive vertexStart:0 vertexCount:1 instanceCount:1 indexBuffer:indexBuffer indexType:indexType
	     indexOffset:indexBufferOffset baseVertex:0 baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitive indirectBuffer:(id)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset
{
	if (indirectBuffer == nil) {
		hm_print("refused: an indirect draw with no argument buffer; the command buffer is failed\n");
		arcturus_engine_cb_refuse([self darwinCb], "an indirect draw with no argument buffer");
		return;
	}
	_indirectArgs = indirectBuffer;
	_indirectOffset = indirectBufferOffset;
	[self darwinDraw:primitive vertexStart:0 vertexCount:1 instanceCount:1 indexBuffer:nil indexType:MTLIndexTypeUInt16
	     indexOffset:0 baseVertex:0 baseInstance:0];
}

- (void)drawPatches:(NSUInteger)patches patchStart:(NSUInteger)patchStart patchCount:(NSUInteger)patchCount patchIndexBuffer:(id)patchIndexBuffer
     patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)baseInstance
{
	(void)patches; (void)patchStart; (void)patchCount; (void)patchIndexBuffer; (void)patchIndexBufferOffset; (void)instances; (void)baseInstance;
	[self darwinRefuseDraw:_cmd what:"has no tessellation stages (HS and DS are off); the command buffer is failed"];
}

- (void)drawPatches:(NSUInteger)patches patchIndexBuffer:(id)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
     indirectBuffer:(id)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset
{
	(void)patches; (void)patchIndexBuffer; (void)patchIndexBufferOffset; (void)indirectBuffer; (void)indirectBufferOffset;
	[self darwinRefuseDraw:_cmd what:"has no tessellation stages (HS and DS are off); the command buffer is failed"];
}

- (void)drawIndexedPatches:(NSUInteger)patches patchStart:(NSUInteger)patchStart patchCount:(NSUInteger)patchCount patchIndexBuffer:(id)patchIndexBuffer
    patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset controlPointIndexBuffer:(id)controlPointIndexBuffer
 controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)baseInstance
{
	(void)patches; (void)patchStart; (void)patchCount; (void)patchIndexBuffer; (void)patchIndexBufferOffset; (void)controlPointIndexBuffer;
	(void)controlPointIndexBufferOffset; (void)instances; (void)baseInstance;
	[self darwinRefuseDraw:_cmd what:"has no tessellation stages (HS and DS are off); the command buffer is failed"];
}

- (void)drawIndexedPatches:(NSUInteger)patches patchIndexBuffer:(id)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
   controlPointIndexBuffer:(id)controlPointIndexBuffer controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset
	    indirectBuffer:(id)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset
{
	(void)patches; (void)patchIndexBuffer; (void)patchIndexBufferOffset; (void)controlPointIndexBuffer; (void)controlPointIndexBufferOffset;
	(void)indirectBuffer; (void)indirectBufferOffset;
	[self darwinRefuseDraw:_cmd what:"has no tessellation stages (HS and DS are off); the command buffer is failed"];
}

/* the mesh draws are REAL in _MTLCommandEncoder (they re-send themselves), so they are overridden rather than left to
 * reach code written for Apple's mesh encoder */
- (void)drawMeshThreadgroups:(MTLSize)groups threadsPerObjectThreadgroup:(MTLSize)objectThreads threadsPerMeshThreadgroup:(MTLSize)meshThreads
{
	(void)groups; (void)objectThreads; (void)meshThreads;
	[self darwinRefuseDraw:_cmd what:"has no mesh or object stages; the command buffer is failed"];
}

- (void)drawMeshThreads:(MTLSize)threads threadsPerObjectThreadgroup:(MTLSize)objectThreads threadsPerMeshThreadgroup:(MTLSize)meshThreads
{
	(void)threads; (void)objectThreads; (void)meshThreads;
	[self darwinRefuseDraw:_cmd what:"has no mesh or object stages; the command buffer is failed"];
}

- (void)drawMeshThreadgroupsWithIndirectBuffer:(id)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset
		   threadsPerObjectThreadgroup:(MTLSize)objectThreads threadsPerMeshThreadgroup:(MTLSize)meshThreads
{
	(void)indirectBuffer; (void)indirectBufferOffset; (void)objectThreads; (void)meshThreads;
	[self darwinRefuseDraw:_cmd what:"has no mesh or object stages; the command buffer is failed"];
}

- (void)executeCommandsInBuffer:(id)icb withRange:(NSRange)range
{
	(void)icb; (void)range;
	[self darwinRefuseDraw:_cmd what:"has no indirect command buffers (the GPU reads no draw arguments here); the command buffer is failed"];
}

- (void)executeCommandsInBuffer:(id)icb indirectBuffer:(id)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset
{
	(void)icb; (void)indirectBuffer; (void)indirectBufferOffset;
	[self darwinRefuseDraw:_cmd what:"has no indirect command buffers (the GPU reads no draw arguments here); the command buffer is failed"];
}

/*
 * Served by construction, as in the compute encoder: each draw here is a whole pass whose tail flushes the CCU and the
 * caches (PC_CCU_FLUSH_COLOR_TS, CACHE_FLUSH_TS) and whose head invalidates them, one queue runs its command buffers
 * in commit order, and every allocation is resident for its whole life. A barrier, a fence or a residency request asks
 * for an ordering that is already the only one there is.
 */
- (void)updateFence:(id)fence afterStages:(MTLRenderStages)stages  { (void)fence; (void)stages; }
- (void)waitForFence:(id)fence beforeStages:(MTLRenderStages)stages { (void)fence; (void)stages; }
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before
{
	(void)scope; (void)after; (void)before;
}
- (void)memoryBarrierWithResources:(const id *)resources count:(NSUInteger)count afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before
{
	(void)resources; (void)count; (void)after; (void)before;
}
- (void)useResource:(id)resource usage:(MTLResourceUsage)usage { (void)resource; (void)usage; }
- (void)useResource:(id)resource usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages { (void)resource; (void)usage; (void)stages; }
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage { (void)resources; (void)count; (void)usage; }
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages
{
	(void)resources; (void)count; (void)usage; (void)stages;
}
- (void)useHeap:(id)heap { (void)heap; }
- (void)useHeap:(id)heap stages:(MTLRenderStages)stages { (void)heap; (void)stages; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count { (void)heaps; (void)count; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count stages:(MTLRenderStages)stages { (void)heaps; (void)count; (void)stages; }

/* abstract in _MTLCommandEncoder (inheriting it aborts); a packing hint the compiler decides for itself here */
- (void)setThreadgroupPackingDisabled:(BOOL)disabled { (void)disabled; }

/* The tile an Apple GPU's imageblock covers, which the protocol lets a client read at any time. This GPU draws straight
 * into memory and has no tile here; the honest number is 0, and a READER is not a binding -- left to the catch-all it
 * would fail the next draw, which only a dropped input deserves -- so both are answered here, with a line once. */
- (NSUInteger)tileWidth
{
	HM_ONCE("a render encoder's tile width or height was asked for; this GPU draws in sysmem with no tile memory, and 0 is answered\n");
	return 0;
}

- (NSUInteger)tileHeight
{
	HM_ONCE("a render encoder's tile width or height was asked for; this GPU draws in sysmem with no tile memory, and 0 is answered\n");
	return 0;
}

/* tile shading (setTileBytes:, dispatchThreadsPerTile:, setThreadgroupMemoryLength:offset:atIndex:), function tables,
 * tessellation factor buffers, counter sampling and the object/mesh setters are declared by <MTLRenderCommandEncoder>
 * and refused through -forwardInvocation: (or Metal's own abstract bodies) above, by name */

- (void)endEncoding
{
	/* a Clear no draw spent: the pass still owes it (a pass that only clears is how many clients wipe a drawable) */
	/* (not on a command buffer a refused draw already failed -- it holds an error before commit: its first sentence is the one that matters) */
	if (hm_owes_clear(&_pass) && arcturus_engine_cb_error([self darwinCb])[0] == '\0' &&
	    arcturus_engine_cb_clear([self darwinCb], &_pass) != 0) {
		hm_print("refused: a pass that only clears: %s\n", arcturus_engine_error());
		arcturus_engine_cb_refuse([self darwinCb], arcturus_engine_error());
	}
	hm_spend_clears(&_pass);
	/* the resolves, after the pass: each multisample attachment's samples into its resolveTexture, pixel for pixel (the
	 * blit closes the pass first, so it reads what the draws wrote) */
	for (unsigned i = 0; i < 8; i++) {
		if (!_resolving[i] || arcturus_engine_cb_error([self darwinCb])[0] != '\0') {
			continue;
		}
		if (arcturus_engine_cb_blit([self darwinCb], [_resolveFrom[i] darwinTexture], 0, 0, 0, (unsigned)[_resolveFrom[i] width],
					 (unsigned)[_resolveFrom[i] height], [_resolveTo[i] darwinTexture], _resolveLevel[i], 0, 0,
					 (unsigned)[_resolveFrom[i] width], (unsigned)[_resolveFrom[i] height], 0) != 0) {
			hm_print("refused: the resolve of colour attachment %u: %s\n", i, arcturus_engine_error());
			arcturus_engine_cb_refuse([self darwinCb], arcturus_engine_error());
		}
	}
	/* the bindings were handed to arcturus-engine at each draw, which holds them until the GPU is done */
	[_scratch release];
	_scratch = nil;
	[super endEncoding];   /* MUST: the base class retains the command buffer and this is what releases it */
}

@end

@implementation ArcturusParallelRenderCommandEncoder

+ (void)load
{
	hm_adopt(self, @protocol(MTLParallelRenderCommandEncoder), "MTLParallelRenderCommandEncoder");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithDarwinCommandBuffer:(ArcturusCommandBuffer *)commandBuffer pass:(const struct arcturus_engine_render_pass *)pass
			       colorTexture:(ArcturusTexture *)texture descriptor:(MTLRenderPassDescriptor *)descriptor
{
	self = [super initWithCommandBuffer:commandBuffer];   /* retains the buffer; -endEncoding gives it back */
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;
	_pass = *pass;
	_colorTexture = [texture retain];
	_descriptor = [descriptor copy];
	_subs = [[NSMutableArray alloc] init];
	_lock = [[NSLock alloc] init];
	return self;
}

- (void)dealloc
{
	for (NSValue *v in _subs) arcturus_engine_cb_free((arcturus_engine_cb *)[v pointerValue]);
	[_subs release];
	[_lock release];
	[_descriptor release];
	[_colorTexture release];
	[super dealloc];
}

- (id)device { return [_commandBuffer device]; }

/* a sub-encoder: the pass as the descriptor gave it for the first, loading what came before for the rest; storing
 * always, since the next one (or the resolve) reads it */
- (id)renderCommandEncoder
{
	struct arcturus_engine_render_pass pass = _pass;
	arcturus_engine_cb *sub = arcturus_engine_cb_new([(ArcturusCommandQueue *)[_commandBuffer commandQueue] darwinQueue]);
	if (sub != NULL) {
		arcturus_engine_cb_skip_refused(sub, !hm_strict());
	}

	[_lock lock];
	const BOOL first = [_subs count] == 0;
	[_subs addObject:[NSValue valueWithPointer:sub]];
	[_lock unlock];
	if (!first) {
		pass.load_action = MTLLoadActionLoad;
		pass.depth_load_action = MTLLoadActionLoad;
		pass.stencil_load_action = MTLLoadActionLoad;
		for (unsigned i = 0; i < 7; i++) pass.more[i].load_action = MTLLoadActionLoad;
	}
	pass.store_action = MTLStoreActionStore;
	pass.depth_store_action = MTLStoreActionStore;
	pass.stencil_store_action = MTLStoreActionStore;
	for (unsigned i = 0; i < 7; i++) pass.more[i].store_action = MTLStoreActionStore;
	return [[[ArcturusRenderCommandEncoder alloc] initWithDarwinCommandBuffer:_commandBuffer pass:&pass colorTexture:_colorTexture
										  sub:sub] autorelease];
}

/* every sub-encoder stores (above); a resolve asked for here is read from the descriptor's store action at the end */
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index
{
	if (index < 8) [[[_descriptor colorAttachments] objectAtIndexedSubscript:index] setStoreAction:action];
}
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)options atIndex:(NSUInteger)index { (void)options; (void)index; }
- (void)setDepthStoreAction:(MTLStoreAction)action { (void)action; }
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)options { (void)options; }
- (void)setStencilStoreAction:(MTLStoreAction)action { (void)action; }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)options { (void)options; }

- (void)endEncoding
{
	arcturus_engine_cb *cb = [_commandBuffer darwinCommandBuffer];

	[_lock lock];
	for (NSValue *v in _subs) {
		arcturus_engine_cb *sub = (arcturus_engine_cb *)[v pointerValue];

		if (arcturus_engine_cb_append(cb, sub) != 0) {
			hm_print("refused: a parallel render pass's sub-encoder: %s\n", arcturus_engine_error());
		}
		arcturus_engine_cb_free(sub);
	}
	const BOOL none = [_subs count] == 0;
	[_subs removeAllObjects];
	[_lock unlock];
	/* no sub-encoder at all: the pass's own Clear is still owed */
	if (none && hm_owes_clear(&_pass) && arcturus_engine_cb_error(cb)[0] == '\0' && arcturus_engine_cb_clear(cb, &_pass) != 0) {
		hm_print("refused: a parallel pass that only clears: %s\n", arcturus_engine_error());
		arcturus_engine_cb_refuse(cb, arcturus_engine_error());
	}
	/* the resolves, once, over everything the sub-encoders drew */
	for (NSUInteger i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *c = [[_descriptor colorAttachments] objectAtIndexedSubscript:i];
		const MTLStoreAction a = [c storeAction];
		ArcturusTexture *from = (ArcturusTexture *)[c texture], *to = (ArcturusTexture *)[c resolveTexture];

		if (from == nil || to == nil || arcturus_engine_cb_error(cb)[0] != '\0' ||
		    !(a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve || a == MTLStoreActionUnknown)) {
			continue;
		}
		if (arcturus_engine_cb_blit(cb, [from darwinTexture], 0, 0, 0, (unsigned)[from width], (unsigned)[from height], [to darwinTexture],
					 (unsigned)[c resolveLevel], 0, 0, (unsigned)[from width], (unsigned)[from height], 0) != 0) {
			hm_print("refused: the resolve of colour attachment %lu: %s\n", (unsigned long)i, arcturus_engine_error());
			arcturus_engine_cb_refuse(cb, arcturus_engine_error());
		}
	}
	[super endEncoding];   /* MUST: the base class retains the command buffer and this is what releases it */
}

@end

/*
 * The render encoder.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/* --- CoreAnimation's path renderer: where its coverage mask can be other than 0 (plugin/ca_paths.h says what and why)
 * ---------------------------------------------------------------------------------------------------------------------
 * The home screen's main pass, path_blit and path_clear over the whole screen for each stripe of the wallpaper: 36 ms on
 * the GPU; cut to the map, 18 (metal_gmem_cycle=0,256@20), 220 of their 480 draws in 2 s left out
 * and the rest cut to some 53 rectangles each. The picture is the same to the pixel. Boot-arg metal_paths=0 draws them as
 * CoreAnimation asks. */
#define HM_MASK_CUT_MAX 512         /* rectangles a cut draw may have; more and it goes as it is */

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
	hm_not_taken(&_notTaken, HM_FOR_GOOD, 0, "-%s was refused on this encoder", sel_getName([invocation selector]));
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

/*
 * _pass has the core's textures, which are the Metal objects' own: they stay for as long as the encoder does, as Metal has
 * it. Only colour attachment 0 did, and a wallpaper of iOS 27 (Unity2025Poster), which gives up its depth texture as soon as
 * it has the encoder, had every draw of the pass read a texture that was no more.
 */
- (void)darwinKeepAttachments:(MTLRenderPassDescriptor *)descriptor
{
	for (NSUInteger i = 1; i < 8; i++) {
		_attached[i - 1] = [[[[descriptor colorAttachments] objectAtIndexedSubscript:i] texture] retain];
	}
	_attached[7] = [[[descriptor depthAttachment] texture] retain];
	_attached[8] = [[[descriptor stencilAttachment] texture] retain];
	_attached[9] = [[descriptor visibilityResultBuffer] retain];
}

- (void)darwinTakeResolves:(MTLRenderPassDescriptor *)descriptor
{
	hm_depth_resolve_take(&_depthResolve, descriptor);
	hm_stencil_resolve_take(&_stencilResolve, descriptor);
	for (NSUInteger i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *c = [[descriptor colorAttachments] objectAtIndexedSubscript:i];
		MTLStoreAction a = [c storeAction];

		if (c == nil || !hm_color_resolve_take(&_resolve[i], c)) {
			continue;
		}
		/* (the pass resolves into it itself when the descriptor said so: hm_store_of gave the core its RESOLVE) */
		_resolving[i] = _pass.resolve[i] == NULL &&
				(a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve || a == MTLStoreActionUnknown);
	}
}

- (void)dealloc
{
	for (unsigned i = 0; i < 8; i++) {
		hm_color_resolve_drop(&_resolve[i]);
	}
	hm_depth_resolve_drop(&_depthResolve);
	hm_depth_resolve_drop(&_stencilResolve);
	[_colorTexture release];
	for (unsigned i = 0; i < sizeof(_attached) / sizeof(_attached[0]); i++) {
		[_attached[i] release];
	}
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
		hm_not_taken(&_notTaken, HM_PIPELINE, 0, "the render pipeline state is not this device's");
		return;
	}
	hm_taken(&_notTaken, HM_PIPELINE, 0);
	[state retain];
	[_pipeline release];
	_pipeline = state;
}

/* --- viewport and scissor: stored, handed to the draw; unset means the whole attachment (znear 0, zfar 1) --- */

- (void)setViewport:(MTLViewport)viewport
{
	hm_taken(&_notTaken, HM_VIEWPORT, 0);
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
	if (count == 0 || viewports == NULL) {
		hm_not_taken(&_notTaken, HM_VIEWPORT, 0, "%lu viewports were set", (unsigned long)count);
		return;
	}
	/* a primitive goes to the first unless its vertex stage names another, and one that does is refused at its draw */
	[self setViewport:viewports[0]];
}

- (void)setScissorRect:(MTLScissorRect)rect
{
	hm_taken(&_notTaken, HM_SCISSOR, 0);
	_scissor.x = (unsigned)rect.x;
	_scissor.y = (unsigned)rect.y;
	_scissor.width = (unsigned)rect.width;
	_scissor.height = (unsigned)rect.height;
	_hasScissor = YES;
}

- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count
{
	if (count == 0 || rects == NULL) {
		hm_not_taken(&_notTaken, HM_SCISSOR, 0, "%lu scissor rectangles were set", (unsigned long)count);
		return;
	}
	[self setScissorRect:rects[0]];
}

/* --- the buffer tables, one per stage, stored by index as the compute encoder stores its own --- */

/* a buffer of this device at INDEX of TABLE, or the reason it cannot be; nil unbinds */
- (void)darwinBind:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index stage:(const char *)stage
	     table:(ArcturusBuffer **)table ptrs:(arcturus_engine_buffer **)ptrs offsets:(uint64_t *)offsets highest:(unsigned *)highest
{
	const enum hm_place place = table == _vsBuffers ? HM_VERTEX_BUFFER : HM_FRAGMENT_BUFFER;

	if (index >= HM_MAX_BUFFERS) {
		hm_print("refused: %s buffer index %lu is past ArcturusEngine's table of %d\n", stage, (unsigned long)index, HM_MAX_BUFFERS);
		hm_not_taken(&_notTaken, place, index, "a %s buffer index past %d", stage, HM_MAX_BUFFERS);
		return;
	}
	if (buffer != nil && ![buffer isKindOfClass:[ArcturusBuffer class]]) {
		hm_print("refused: the %s buffer at index %lu is a %s, not a buffer of this device\n", stage, (unsigned long)index,
			 class_getName(object_getClass(buffer)));
		hm_not_taken(&_notTaken, place, index, "the %s buffer at index %lu is not this device's", stage, (unsigned long)index);
		return;
	}
	hm_taken(&_notTaken, place, index);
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
		hm_not_taken(&_notTaken, stage[0] == 'v' ? HM_VERTEX_BUFFER : HM_FRAGMENT_BUFFER, index, "no scratch buffer for %lu %s bytes at index %lu", (unsigned long)length, stage, (unsigned long)index);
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
	const enum hm_place place = vertex ? HM_VERTEX_TEXTURE : HM_FRAGMENT_TEXTURE;
	if (index >= HM_MAX_TEXTURES) {
		hm_print("refused: %s texture index %lu is past ArcturusEngine's table of %d\n", stage, (unsigned long)index, HM_MAX_TEXTURES);
		hm_not_taken(&_notTaken, place, index, "a %s texture index past %d", stage, HM_MAX_TEXTURES);
		return;
	}
	if (texture != nil && ![texture isKindOfClass:[ArcturusTexture class]]) {
		hm_print("refused: the %s texture at index %lu is a %s, not a texture of this device\n", stage, (unsigned long)index,
			 class_getName(object_getClass(texture)));
		hm_not_taken(&_notTaken, place, index, "the %s texture at index %lu is not this device's", stage, (unsigned long)index);
		return;
	}
	ArcturusTexture **table = vertex ? _vsTextures : _fsTextures;
	arcturus_engine_texture **ptrs = vertex ? _vsTexPtr : _fsTexPtr;
	unsigned *highest = vertex ? &_vsHighestTexture : &_fsHighestTexture;
	hm_taken(&_notTaken, place, index);
	if (table[index] != texture) {
		[texture retain];
		[table[index] release];
		table[index] = texture;
		ptrs[index] = texture != nil ? [(ArcturusTexture *)texture darwinTexture] : NULL;
	}
	if (vertex) {
		_vsTexDirty = YES;
	}
	hm_shadow_bound(texture, (id<MTLCommandBuffer>)_commandBuffer);
	if (texture != nil && index + 1 > *highest) {
		*highest = (unsigned)index + 1;
	}
}
- (void)darwinSetSampler:(id)sampler atIndex:(NSUInteger)index vertex:(BOOL)vertex
{
	const char *stage = vertex ? "vertex" : "fragment";
	const enum hm_place place = vertex ? HM_VERTEX_SAMPLER : HM_FRAGMENT_SAMPLER;
	if (index >= HM_MAX_SAMPLERS) {
		hm_print("refused: %s sampler index %lu is past ArcturusEngine's table of %d\n", stage, (unsigned long)index, HM_MAX_SAMPLERS);
		hm_not_taken(&_notTaken, place, index, "a %s sampler index past %d", stage, HM_MAX_SAMPLERS);
		return;
	}
	if (sampler != nil && ![sampler isKindOfClass:[ArcturusSamplerState class]]) {
		hm_print("refused: the %s sampler at index %lu is a %s, not a sampler state of this device\n", stage, (unsigned long)index,
			 class_getName(object_getClass(sampler)));
		hm_not_taken(&_notTaken, place, index, "the %s sampler at index %lu is not this device's", stage, (unsigned long)index);
		return;
	}
	ArcturusSamplerState **table = vertex ? _vsSamplers : _fsSamplers;
	arcturus_engine_sampler **ptrs = vertex ? _vsSampPtr : _fsSampPtr;
	unsigned *highest = vertex ? &_vsHighestSampler : &_fsHighestSampler;
	hm_taken(&_notTaken, place, index);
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
	[self setVertexSamplerState:hm_clamped(sampler, lodMinClamp, lodMaxClamp) atIndex:index];
}

- (void)setFragmentSamplerState:(id)sampler lodMinClamp:(float)lodMinClamp lodMaxClamp:(float)lodMaxClamp atIndex:(NSUInteger)index
{
	[self setFragmentSamplerState:hm_clamped(sampler, lodMinClamp, lodMaxClamp) atIndex:index];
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
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexSamplerState:samplers[i] lodMinClamp:lodMinClamps[i] lodMaxClamp:lodMaxClamps[i] atIndex:range.location + i];
	}
}

- (void)setFragmentSamplerStates:(const id *)samplers lodMinClamps:(const float *)lodMinClamps lodMaxClamps:(const float *)lodMaxClamps withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentSamplerState:samplers[i] lodMinClamp:lodMinClamps[i] lodMaxClamp:lodMaxClamps[i] atIndex:range.location + i];
	}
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

/* --- rasterizer state: the pass struct's, which every draw after reads --- */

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

/* a triangle filled, or its edges alone (a wireframe) */
- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode
{
	_pass.outlined = fillMode == MTLTriangleFillModeLines;
}

/* whether what lies past the near and far planes is cut off (Clip, Metal's default) or drawn at their depth */
- (void)setDepthClipMode:(MTLDepthClipMode)mode
{
	_pass.depth_clamp = mode == MTLDepthClipModeClamp;
}

/* The depth test each later draw runs (nil: Metal's default, no test). A foreign object fails the next draw by name;
 * a test with no depth attachment is arcturus-engine's refusal at the draw. */
- (void)setDepthStencilState:(id)state
{
	if (state == nil) {
		hm_taken(&_notTaken, HM_DEPTH_STATE, 0);
		_pass.depth_state_set = 0;
		_pass.stencil_state_set = 0;
		return;
	}
	if (![state isKindOfClass:[ArcturusDepthStencilState class]]) {
		hm_print("refused: a depth/stencil state that is a %s, not one of this device's; the next draw is failed\n", class_getName(object_getClass(state)));
		hm_not_taken(&_notTaken, HM_DEPTH_STATE, 0, "a depth/stencil state that is not this device's was bound");
		return;
	}
	hm_taken(&_notTaken, HM_DEPTH_STATE, 0);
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

/* what each later draw of triangles adds to its depth */
- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp
{
	_pass.depth_bias = depthBias;
	_pass.depth_bias_slope = slopeScale;
	_pass.depth_bias_clamp = clamp;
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
		hm_not_taken(&_notTaken, HM_AMPLIFICATION, 0, "vertex amplification count %lu is not served", (unsigned long)count);
	} else {
		hm_taken(&_notTaken, HM_AMPLIFICATION, 0);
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
		hm_not_taken(&_notTaken, HM_FOR_GOOD, 0, "a store action for colour attachment %lu, which the pass does not have", (unsigned long)index);
		return;
	}
	if ((action != MTLStoreActionStore && action != MTLStoreActionDontCare && action != MTLStoreActionUnknown && !resolves) ||
	    (resolves && _resolve[index].to == nil)) {
		hm_print("refused: colour store action %lu at %lu%s; Store, DontCare and a resolve into the pass's resolveTexture are served; the next "
			 "draw is failed\n", (unsigned long)action, (unsigned long)index, resolves ? " with no resolveTexture" : "");
		hm_not_taken(&_notTaken, HM_FOR_GOOD, 0, "colour store action %lu at %lu is not served", (unsigned long)action, (unsigned long)index);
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
	_depthResolve.on = hm_depth_resolves(action, (id<MTLTexture>)_depthResolve.to);
	/* (a stencil resolved by its samples' depths reads them too) */
	_pass.depth_store_action = hm_depth_store(action, _depthResolve.on || (_stencilResolve.on && _stencilResolve.filter != 0));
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
	_stencilResolve.on = hm_depth_resolves(action, (id<MTLTexture>)_stencilResolve.to);
	_pass.stencil_store_action = hm_depth_store(action, _stencilResolve.on);
	if (_stencilResolve.on && _stencilResolve.filter != 0 && _pass.depth != NULL) _pass.depth_store_action = (unsigned)MTLStoreActionStore;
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

/* YES when a draw of six vertices is a rectangle of CoreAnimation's that covers the target (ca_quads.h), its pipeline one that
 * does not blend. Boot-arg metal_hidden=0: never, and every layer is drawn whatever lies on it */
- (BOOL)darwinCovers:(id)indexBuffer type:(MTLIndexType)type offset:(NSUInteger)offset start:(NSUInteger)start base:(NSInteger)base
{
	static int on = -1;
	unsigned index[6], most = 0;

	if (on < 0) {
		on = hm_boot_arg_int("metal_hidden=", 1) != 0;
	}
	if (!on || [_pipeline darwinBlends] || _vsHighest < 3 || _pass.color0 == NULL || !ca_quads_reads(arcturus_engine_program_name([_pipeline darwinProgram]))) {
		return NO;
	}
	if (indexBuffer != nil) {
		arcturus_engine_buffer *from = [(ArcturusBuffer *)indexBuffer darwinBuffer];
		const NSUInteger bytes = type == MTLIndexTypeUInt16 ? 2 : 4;
		const uint8_t *at = (const uint8_t *)arcturus_engine_buffer_contents(from);

		if (at == NULL || offset % bytes != 0 || offset > arcturus_engine_buffer_length(from) || arcturus_engine_buffer_length(from) - offset < 6 * bytes) {
			return NO;
		}
		/* (read at once: it is the GPU's memory, which the processor's cache does not hold) */
		uint32_t given[6];
		memcpy(given, at + offset, 6 * bytes);
		for (unsigned i = 0; i < 6; i++) {
			const NSInteger v = base + (NSInteger)(bytes == 2 ? ((const uint16_t *)given)[i] : given[i]);

			if (v < 0 || v > 0xffff) {
				return NO;
			}
			index[i] = (unsigned)v;
		}
	} else {
		for (unsigned i = 0; i < 6; i++) index[i] = (unsigned)(start + i);
	}
	for (unsigned i = 0; i < 6; i++) most = MAX(most, index[i]);
	arcturus_engine_buffer *vs[HM_MAX_BUFFERS];
	for (unsigned i = 0; i < _vsHighest; i++) vs[i] = _vsBuffers[i] != nil ? [_vsBuffers[i] darwinBuffer] : NULL;
	const float *m = hm_vs_bytes(vs, _vsOffsets, _vsHighest, 2, 64);
	const uint8_t *vertices = hm_vs_bytes(vs, _vsOffsets, _vsHighest, 1, ((uint64_t)most + 1) * CA_QUADS_STRIDE);
	const double w = arcturus_engine_texture_width(_pass.color0) >> _pass.color0_level, h = arcturus_engine_texture_height(_pass.color0) >> _pass.color0_level;
	const struct ca_paths_viewport port = _hasViewport ? (struct ca_paths_viewport){_viewport.x, _viewport.y, _viewport.width, _viewport.height}
							     : (struct ca_paths_viewport){0, 0, w, h};
	return m != NULL && vertices != NULL && ca_quads_covers(vertices, index, m, &port, w, h) != 0;
}

- (void)darwinDrawOnce:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances
	   indexBuffer:(id)indexBuffer indexType:(MTLIndexType)indexType indexOffset:(NSUInteger)indexOffset baseVertex:(NSInteger)baseVertex
	  baseInstance:(NSUInteger)baseInstance
{
	if (_mask.bands != 0 && !_inPathDraw && _pipeline != nil && indexBuffer == nil && _indirectArgs == nil && _notTaken.count == 0 &&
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
	if (_notTaken.count != 0) {
		hm_print("refused: this draw, because %s; the command buffer is failed\n", _notTaken.of[0].why);
		arcturus_engine_cb_refuse(cb, _notTaken.of[0].why);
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
	if (hm_luma_boost_left_out(arcturus_engine_program_name([_pipeline darwinProgram])) || hm_skip_draw(++_drawNumber, &_pass)) {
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
	if (count == 6 && _drawNumber > 1 && instances == 1 && indirectArgs == nil && primitive == MTLPrimitiveTypeTriangle &&
	    [self darwinCovers:indexBuffer type:indexType offset:indexOffset start:start base:baseVertex]) {
		arcturus_engine_cb_set_covers(cb);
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
	_drew = YES;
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
 * does not serve (an offset that is not a multiple of the index size) */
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
 * Served by construction, as in the compute encoder: a pass's tail flushes the CCU and the
 * caches (PC_CCU_FLUSH_COLOR_TS, CACHE_FLUSH_TS) and its head invalidates them, one queue runs its command buffers
 * in commit order, and every allocation is resident for its whole life. A fence or a residency request asks for an
 * ordering that is already the only one there is. Not so a barrier: an encoder's draws are one pass, and what one of
 * them stores reaches the next when the pass is cut there (a pass that stores nothing is not).
 */
- (void)updateFence:(id)fence afterStages:(MTLRenderStages)stages  { (void)fence; (void)stages; }
- (void)waitForFence:(id)fence beforeStages:(MTLRenderStages)stages { (void)fence; (void)stages; }
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before
{
	(void)scope; (void)after; (void)before;
	arcturus_engine_cb_barrier([self darwinCb]);
}
- (void)memoryBarrierWithResources:(const id *)resources count:(NSUInteger)count afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before
{
	(void)resources; (void)count; (void)after; (void)before;
	arcturus_engine_cb_barrier([self darwinCb]);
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
	const BOOL owed = hm_owes_clear(&_pass);

	if (owed && arcturus_engine_cb_error([self darwinCb])[0] == '\0' && arcturus_engine_cb_clear([self darwinCb], &_pass) != 0) {
		hm_print("refused: a pass that only clears: %s\n", arcturus_engine_error());
		arcturus_engine_cb_refuse([self darwinCb], arcturus_engine_error());
	}
	hm_spend_clears(&_pass);
	/* the resolves, after the pass: each multisample attachment's samples into its resolveTexture, pixel for pixel. The core's own
	 * are part of a pass, and one that loads and draws nothing never came to be: an M1 resolves what was loaded */
	for (unsigned i = 0; i < 8; i++) {
		if (_resolving[i] || (_pass.resolve[i] != NULL && !_drew && !owed)) {
			hm_color_resolve_do(&_resolve[i], i, &_pass, owed, [self darwinCb]);
		}
	}
	hm_depth_resolve_do(&_depthResolve, &_pass, owed, [self darwinCb]);
	hm_stencil_resolve_do(&_stencilResolve, &_pass, owed, [self darwinCb]);
	/* the bindings were handed to arcturus-engine at each draw, which holds them until the GPU is done */
	[_scratch release];
	_scratch = nil;
	[super endEncoding];   /* MUST: the base class retains the command buffer and this is what releases it */
}

@end

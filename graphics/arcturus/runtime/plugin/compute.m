/*
 * The compute encoder: bindings and dispatches, each dispatch recorded into arcturus-engine's command buffer.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

@implementation ArcturusComputeCommandEncoder

+ (void)load
{
	hm_adopt(self, @protocol(MTLComputeCommandEncoder), "MTLComputeCommandEncoder");
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
	NSMethodSignature *s = [super methodSignatureForSelector:sel];

	return s != nil ? s : hm_signature([self class], sel);
}

/* A refused binding (a function table, a stage-in region, an acceleration structure ...) is remembered, and the next
 * dispatch is FAILED by it: a kernel run without one of its inputs computes something, and that something would look
 * like a result. Textures and samplers no longer come this way: they have methods below. */
- (void)forwardInvocation:(NSInvocation *)invocation
{
	hm_forward(self, invocation);
	if (_refused[0] == '\0') {
		snprintf(_refused, sizeof(_refused), "-%s was refused on this encoder", sel_getName([invocation selector]));
	}
}

- (void)doesNotRecognizeSelector:(SEL)sel
{
	hm_refusal(self, sel, "is declared by no protocol in this process and implemented by nothing in its class chain; it raises");
	[super doesNotRecognizeSelector:sel];
}

- (instancetype)initWithDarwinCommandBuffer:(ArcturusCommandBuffer *)commandBuffer
{
	self = [super initWithCommandBuffer:commandBuffer];
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;
	return self;
}

- (void)dealloc
{
	[_pipeline release];
	for (unsigned i = 0; i < HM_MAX_BUFFERS; i++) {
		[_buffers[i] release];
	}
	for (unsigned i = 0; i < HM_MAX_TEXTURES; i++) {
		[_textures[i] release];
	}
	for (unsigned i = 0; i < HM_MAX_SAMPLERS; i++) {
		[_samplers[i] release];
	}
	[_scratch release];
	[super dealloc];
}

- (id)device { return [_commandBuffer device]; }
- (MTLDispatchType)dispatchType { return MTLDispatchTypeSerial; }

- (void)setComputePipelineState:(id)state
{
	if (state != nil && ![state isKindOfClass:[ArcturusComputePipelineState class]]) {
		hm_print("refused: a pipeline state of class %s is not this device's\n", class_getName(object_getClass(state)));
		snprintf(_refused, sizeof(_refused), "the pipeline state is not this device's");
		return;
	}
	[state retain];
	[_pipeline release];
	_pipeline = state;
}

- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= HM_MAX_BUFFERS) {
		hm_print("refused: buffer index %lu is past ArcturusEngine's table of %d\n", (unsigned long)index, HM_MAX_BUFFERS);
		snprintf(_refused, sizeof(_refused), "a buffer index past %d", HM_MAX_BUFFERS);
		return;
	}
	if (buffer != nil && ![buffer isKindOfClass:[ArcturusBuffer class]]) {
		hm_print("refused: the buffer at index %lu is a %s, not a buffer of this device\n", (unsigned long)index,
			 class_getName(object_getClass(buffer)));
		snprintf(_refused, sizeof(_refused), "the buffer at index %lu is not this device's", (unsigned long)index);
		return;
	}
	[buffer retain];
	[_buffers[index] release];
	_buffers[index] = buffer;
	_offsets[index] = offset;
	if (buffer != nil && index + 1 > _highest) {
		_highest = (unsigned)index + 1;
	}
}

/* Metal's rule: this moves a buffer already bound at the index, so with nothing bound there is nothing to move */
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index < HM_MAX_BUFFERS && _buffers[index] != nil) {
		_offsets[index] = offset;
	}
}

- (void)setBuffers:(const id *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}

/* Metal's shorthand for small constant data: a buffer here, because that is what the kernel's binding is: a piece of the
 * command buffer's arena (hm_arena_*), or for more than an arena holds a buffer of its own, the encoder's until
 * -endEncoding; arcturus-engine keeps either alive past that until the GPU is done with it. */
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger at = 0;
	ArcturusBuffer *arena = [_commandBuffer darwinArenaBytes:bytes length:length offset:&at];

	if (arena != nil) {
		[self setBuffer:arena offset:at atIndex:index];
		return;
	}
	ArcturusBuffer *buffer = [[self device] newBufferWithBytes:bytes length:length options:0];

	if (buffer == nil) {
		snprintf(_refused, sizeof(_refused), "no scratch buffer for %lu bytes at index %lu", (unsigned long)length, (unsigned long)index);
		return;
	}
	if (_scratch == nil) {
		_scratch = [[NSMutableArray alloc] init];
	}
	[_scratch addObject:buffer];
	[self setBuffer:buffer offset:0 atIndex:index];
	[buffer release];
}

/*
 * Textures and samplers, stored BY INDEX and nothing more: Metal allows -setTexture: before -setComputePipelineState:, so
 * the kernel cannot be consulted here, and it is the dispatch (arcturus_engine_cb_dispatch2, from the kernel's own declaration
 * of each index as a sampled texture or a written image) that routes a Metal texture index to a TEX_CONST slot or an IBO
 * slot, matches the texture's format against the kernel's element class and refuses by name what does not fit. The class
 * check is the one -setBuffer: makes: an object of another device, or one standing in for a texture, fails the dispatch.
 * Bound objects are retained until the encoder goes, as the buffers are; the dispatch keeps its own references past that.
 */
- (void)setTexture:(id)texture atIndex:(NSUInteger)index
{
	if (index >= HM_MAX_TEXTURES) {
		hm_print("refused: texture index %lu is past ArcturusEngine's table of %d\n", (unsigned long)index, HM_MAX_TEXTURES);
		snprintf(_refused, sizeof(_refused), "a texture index past %d", HM_MAX_TEXTURES);
		return;
	}
	if (texture != nil && ![texture isKindOfClass:[ArcturusTexture class]]) {
		hm_print("refused: the texture at index %lu is a %s, not a texture of this device\n", (unsigned long)index,
			 class_getName(object_getClass(texture)));
		snprintf(_refused, sizeof(_refused), "the texture at index %lu is not this device's", (unsigned long)index);
		return;
	}
	[texture retain];
	[_textures[index] release];
	_textures[index] = texture;
	/* a surface read through a copy: the copy as the surface is now, and what a kernel writes back into the surface
	 * once the command buffer is done */
	[(ArcturusTexture *)texture darwinRefreshShadow];
	if ([(ArcturusTexture *)texture darwinIsShadow] && ([(ArcturusTexture *)texture usage] & MTLTextureUsageShaderWrite) != 0) {
		ArcturusTexture *written = [(ArcturusTexture *)texture retain];
		[_commandBuffer addCompletedHandler:^(id<MTLCommandBuffer> cb) {
			(void)cb;
			[written darwinWriteBackShadow];
			[written release];
		}];
	}
	if (texture != nil && index + 1 > _highestTexture) {
		_highestTexture = (unsigned)index + 1;
	}
}

- (void)setTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setTexture:textures[i] atIndex:range.location + i];
	}
}

- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	if (index >= HM_MAX_SAMPLERS) {
		hm_print("refused: sampler index %lu is past ArcturusEngine's table of %d\n", (unsigned long)index, HM_MAX_SAMPLERS);
		snprintf(_refused, sizeof(_refused), "a sampler index past %d", HM_MAX_SAMPLERS);
		return;
	}
	if (sampler != nil && ![sampler isKindOfClass:[ArcturusSamplerState class]]) {
		hm_print("refused: the sampler at index %lu is a %s, not a sampler state of this device\n", (unsigned long)index,
			 class_getName(object_getClass(sampler)));
		snprintf(_refused, sizeof(_refused), "the sampler at index %lu is not this device's", (unsigned long)index);
		return;
	}
	[sampler retain];
	[_samplers[index] release];
	_samplers[index] = sampler;
	if (sampler != nil && index + 1 > _highestSampler) {
		_highestSampler = (unsigned)index + 1;
	}
}

- (void)setSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setSamplerState:samplers[i] atIndex:range.location + i];
	}
}

/* The LOD clamps narrow a sampler's range per binding; on this GPU they are TEX_SAMP_1's MIN_LOD/MAX_LOD (Mesa
 * fd6_texture.cc:285-286), which arcturus-engine computes once per sampler state and the C interface takes no per-binding
 * variant of yet. So the sampler is bound as made, and the clamps are applied only when they ask for nothing the default
 * does not already give: a minimum of 0 and a maximum at or beyond 1000 (Metal's FLT_MAX default, far past any level a
 * one-level texture has). Anything narrower is said once, not silently dropped. */
- (void)setSamplerState:(id)sampler lodMinClamp:(float)lodMinClamp lodMaxClamp:(float)lodMaxClamp atIndex:(NSUInteger)index
{
	if (!(lodMinClamp == 0.0f && lodMaxClamp >= 1000.0f)) {
		HM_ONCE("a sampler was bound with LOD clamps %g..%g at index %lu; this plug-in binds the sampler as it was made and "
			"does NOT apply per-binding clamps yet (the textures here have one level, which the clamps could only hide)\n",
			(double)lodMinClamp, (double)lodMaxClamp, (unsigned long)index);
	}
	[self setSamplerState:sampler atIndex:index];
}

- (void)setSamplerStates:(const id *)samplers lodMinClamps:(const float *)lodMinClamps lodMaxClamps:(const float *)lodMaxClamps withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setSamplerState:samplers[i] lodMinClamp:lodMinClamps[i] lodMaxClamp:lodMaxClamps[i] atIndex:range.location + i];
	}
}

/*
 * Threadgroup memory a kernel declares without a size, for the encoder to supply ([[threadgroup(n)]] with no bound).
 * The front end places the arguments past the kernel's static arrays, end to end in index order (each rounded up to
 * 16, Metal's rule for the lengths), and each dispatch that follows is given the lengths
 * (arcturus_engine_cb_set_threadgroup_length_at); the second and later read their bases from constants the dispatch
 * fills. Eight indices are kept; a length past them fails the encoder's dispatches rather than have the kernel read
 * memory nobody gave it. (The compositor sends index 0 for its display-dimming kernel; VFX's bounding-box kernels 0
 * and 1.)
 */
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
	if (index < 8) {
		_threadgroupLengths[index] = length;
		if (index == 0) {
			_threadgroupLength = length;
		}
		return;
	}
	if (length != 0) {
		hm_print("refused: %lu bytes of threadgroup memory at index %lu: indices 0 to 7 are served; "
			 "this encoder's dispatches are failed\n", (unsigned long)length, (unsigned long)index);
		snprintf(_refused, sizeof(_refused), "%lu bytes of dynamic threadgroup memory at index %lu cannot be given",
			 (unsigned long)length, (unsigned long)index);
	}
}

- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)threads
{
	[self darwinDispatch:groups indirect:nil offset:0 threads:threads];
}

/* both dispatches: GROUPS, or (ARGS not nil) the counts three words at OFFSET of ARGS, read by the GPU as it runs */
- (void)darwinDispatch:(MTLSize)groups indirect:(id)args offset:(NSUInteger)offset threads:(MTLSize)threads
{
	arcturus_engine_cb *cb = [_commandBuffer darwinCommandBuffer];
	arcturus_engine_buffer *buffers[HM_MAX_BUFFERS];
	uint64_t offsets[HM_MAX_BUFFERS];
	arcturus_engine_texture *textures[HM_MAX_TEXTURES];
	arcturus_engine_sampler *samplers[HM_MAX_SAMPLERS];
	const unsigned g[3] = { (unsigned)groups.width, (unsigned)groups.height, (unsigned)groups.depth };
	const unsigned t[3] = { (unsigned)threads.width, (unsigned)threads.height, (unsigned)threads.depth };

	if (_pipeline == nil) {
		hm_print("refused: a dispatch with no pipeline state; the command buffer is failed\n");
		arcturus_engine_cb_refuse(cb, "a dispatch with no pipeline state");
		return;
	}
	if (_refused[0] != '\0') {
		hm_print("refused: this dispatch, because %s; the command buffer is failed\n", _refused);
		arcturus_engine_cb_refuse(cb, _refused);
		return;
	}
	for (unsigned i = 0; i < _highest; i++) {
		buffers[i] = _buffers[i] != nil ? [_buffers[i] darwinBuffer] : NULL;
		offsets[i] = _offsets[i];
	}
	for (unsigned i = 0; i < _highestTexture; i++) {
		textures[i] = _textures[i] != nil ? [_textures[i] darwinTexture] : NULL;
	}
	for (unsigned i = 0; i < _highestSampler; i++) {
		samplers[i] = _samplers[i] != nil ? [_samplers[i] darwinSampler] : NULL;
	}
	/* arcturus-engine judges the bindings against the kernel's own declaration (a missing buffer, texture or sampler, an
	 * offset that is not a multiple of 4, a size the metadata contradicts, a texture whose format is not the kernel's
	 * element class or that was made without write usage where the kernel writes) and refuses by name; the command
	 * buffer then ends in error with that sentence, and it is printed here as well. The arrays go up to their
	 * watermarks: an entry past what the kernel declares is ignored there, as Metal ignores it. */
	arcturus_engine_cb_set_threadgroup_length(cb, (unsigned)_threadgroupLength);
	for (unsigned i = 1; i < 8; i++) {
		arcturus_engine_cb_set_threadgroup_length_at(cb, i, (unsigned)_threadgroupLengths[i]);
	}
	if (args != nil && ![args respondsToSelector:@selector(darwinBuffer)]) {
		hm_print("refused: an indirect dispatch whose argument buffer is not this device's; the command buffer is failed\n");
		arcturus_engine_cb_refuse(cb, "an indirect dispatch's argument buffer from another device");
		return;
	}
	if (args != nil ? arcturus_engine_cb_dispatch_indirect(cb, [_pipeline darwinKernel], [(ArcturusBuffer *)args darwinBuffer], (uint64_t)offset, t,
							    buffers, offsets, _highest, textures, _highestTexture, samplers, _highestSampler) != 0
			: arcturus_engine_cb_dispatch2(cb, [_pipeline darwinKernel], g, t, buffers, offsets, _highest, textures, _highestTexture,
						    samplers, _highestSampler) != 0) {
		hm_print("refused: a dispatch of %s over %ux%ux%u groups of %ux%ux%u with %u buffer, %u texture and %u sampler slots: %s\n",
			 arcturus_engine_kernel_name([_pipeline darwinKernel]), g[0], g[1], g[2], t[0], t[1], t[2], _highest, _highestTexture,
			 _highestSampler, arcturus_engine_error());
		arcturus_engine_cb_refuse(cb, arcturus_engine_error());
	}
}

/* Metal counts threads here and threadgroups above; a grid that does not divide evenly is refused rather than rounded,
 * because rounding would run threads the application did not ask for (arcturus-engine has no partial-group support) */
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)size
{
	MTLSize groups;

	if (size.width == 0 || size.height == 0 || size.depth == 0 || threads.width % size.width != 0 ||
	    threads.height % size.height != 0 || threads.depth % size.depth != 0) {
		hm_print("refused: %lux%lux%lu threads do not divide into groups of %lux%lux%lu; the command buffer is failed\n",
			 (unsigned long)threads.width, (unsigned long)threads.height, (unsigned long)threads.depth,
			 (unsigned long)size.width, (unsigned long)size.height, (unsigned long)size.depth);
		arcturus_engine_cb_refuse([_commandBuffer darwinCommandBuffer], "a thread grid that does not divide into its threadgroups");
		return;
	}
	groups = MTLSizeMake(threads.width / size.width, threads.height / size.height, threads.depth / size.depth);
	[self dispatchThreadgroups:groups threadsPerThreadgroup:size];
}

/* An indirect dispatch reads its grid out of GPU memory as it runs (CP_EXEC_CS_INDIRECT): an earlier dispatch may
 * write it, so nothing here reads it; the core copies it where the kernel's own grid constants load from */
- (void)dispatchThreadgroupsWithIndirectBuffer:(id)buffer indirectBufferOffset:(NSUInteger)offset threadsPerThreadgroup:(MTLSize)size
{
	[self darwinDispatch:MTLSizeMake(0, 0, 0) indirect:buffer offset:offset threads:size];
}

/*
 * Served by construction, every one of these: arcturus-engine invalidates the GPU's caches before each dispatch and
 * flushes them after it, one queue runs its command buffers in commit order, and every allocation is resident for its
 * whole life. A barrier, a fence or a residency request asks for an ordering that is already the only one there is.
 */
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope { (void)scope; }
- (void)memoryBarrierWithResources:(const id *)resources count:(NSUInteger)count { (void)resources; (void)count; }
- (void)updateFence:(id)fence  { (void)fence; }
- (void)waitForFence:(id)fence { (void)fence; }
- (void)useResource:(id)resource usage:(MTLResourceUsage)usage { (void)resource; (void)usage; }
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage { (void)resources; (void)count; (void)usage; }
- (void)useHeap:(id)heap { (void)heap; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count { (void)heaps; (void)count; }

/* abstract in _MTLCommandEncoder (inheriting it aborts); a packing hint the compiler decides for itself here */
- (void)setThreadgroupPackingDisabled:(BOOL)disabled { (void)disabled; }

/* The three the AGX compute context answers and <MTLComputeCommandEncoderSPI> declares (a protocol not in this
 * process): substreams are an Apple GPU's several independent streams, ordered by progress counters. There is one
 * stream here, replayed in record order, so selecting another cannot move work, a signal has nobody to reach and a
 * wait is already satisfied -- stricter ordering than asked for, which is the safe direction. A non-zero substream is
 * the case where that argument stops being true, hence the line. */
- (void)setSubstream:(unsigned)substream
{
	if (substream != 0) {
		HM_ONCE("a dispatch was directed to substream %u; one stream here, so it runs in record order instead\n", substream);
	}
}
- (void)signalProgress:(unsigned)value { (void)value; }
- (void)waitForProgress:(unsigned)value { (void)value; }

/* function tables, acceleration structures, stage-in regions, imageblocks and indirect command buffers are declared by
 * <MTLComputeCommandEncoder> and refused through -forwardInvocation: above, by name */

- (void)endEncoding
{
	/* the bindings were handed to arcturus-engine at each dispatch, which holds them until the GPU is done */
	[_scratch release];
	_scratch = nil;
	[super endEncoding];   /* MUST: the base class retains the command buffer and this is what releases it */
}

@end

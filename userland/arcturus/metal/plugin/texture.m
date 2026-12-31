/*
 * The texture: arcturus-engine's GPU memory in the GPU's own layout, with Metal's vocabulary for a texture over it.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

static uint8_t hm_clamp8(float v) { return v <= 0 ? 0 : v >= 255 ? 255 : (uint8_t)(v + 0.5f); }

@implementation ArcturusTexture

- (BOOL)darwinMemoryless { return _memoryless; }

- (void)darwinKeepMemoryAs:(const unsigned *)shape
{
	_poolable = YES;
	memcpy(_shape, shape, sizeof(_shape));
}

- (unsigned)darwinStorageKind
{
	return _iosurface != NULL ? 0 : 1 + (unsigned)((_askedOptions >> MTLResourceStorageModeShift) & 0xf);
}

/* The four protocols a texture answers, declared at metal because no base class brings them: the public <MTLTexture>
 * (compiled into this image by the @protocol() reference) and three of Metal.framework's own, which are in every process
 * that loaded Metal. Where Metal tests a texture's conformance at all it tests MTLTextureImplementation, not MTLTexture
 * (-[MTLRenderPassColorAttachmentDescriptorInternal setTexture:], a render path); the compute path tests nothing. */
+ (void)load
{
	hm_adopt(self, @protocol(MTLTexture), "MTLTexture");
	hm_adopt(self, objc_getProtocol("MTLTextureSPI"), "MTLTextureSPI");
	hm_adopt(self, objc_getProtocol("MTLTextureImplementation"), "MTLTextureImplementation");
	hm_adopt(self, objc_getProtocol("MTLResourceSPI"), "MTLResourceSPI");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithDarwinDevice:(ArcturusDevice *)device texture:(arcturus_engine_texture *)texture
			  descriptor:(MTLTextureDescriptor *)descriptor usage:(MTLTextureUsage)usage
{
	/* -[_MTLObjectWithLabel init] is the designated initialiser of a resource: _MTLResource adds no ivars and no
	 * initialiser of its own, and Apple's own texture chain ends in the same init */
	self = [super init];
	if (self == nil) {
		arcturus_engine_texture_free(texture);
		return nil;
	}
	_device = [device retain];
	_texture = texture;
	_usage = usage;
	_askedOptions = [descriptor resourceOptions];
	_memoryless = [descriptor storageMode] == MTLStorageModeMemoryless;
	_allowGPUOptimizedContents = [descriptor allowGPUOptimizedContents];
	_uniqueIdentifier = hm_next_resource_id();
	return self;
}

- (void)dealloc
{
	if (_texture != NULL && _parent == nil && _poolable && _iosurface == NULL) {
		hm_memoryless_give(_texture, _shape[0], _shape[1], _shape[2], _shape[3], _shape[4], _usage);
	} else if (_texture != NULL && (_parent == nil || _ownsView)) {
		arcturus_engine_texture_free(_texture);   /* a command buffer still using it keeps its memory */
	}
	if (_iosurface != NULL) {
		CFRelease(_iosurface);
	}
	free(_shadowBase);
	if (_turnedSurface != NULL) {
		arcturus_engine_texture_free(_turnedSurface);
	}
	[_parent release];
	if (_deallocator != nil) {
		_deallocator(_deallocBytes, _deallocLength);
		Block_release(_deallocator);
	}
	hm_heap_part_end(&_part);
	[_device release];
	[super dealloc];
}

- (arcturus_engine_texture *)darwinTexture { return _texture; }

- (void)darwinSetDeallocator:(void (^)(void *, NSUInteger))deallocator bytes:(void *)bytes length:(NSUInteger)length
{
	_deallocator = Block_copy(deallocator);
	_deallocBytes = bytes;
	_deallocLength = length;
}

/* --- <MTLResource>: one kind of memory, described as what it is (the buffer says the same) --- */

- (id)device                                { return _device; }
- (MTLStorageMode)storageMode               { return MTLStorageModeShared; }
- (MTLCPUCacheMode)cpuCacheMode             { return MTLCPUCacheModeWriteCombined; }
- (MTLResourceOptions)resourceOptions       { return MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
/* (a view's are its parent's: the memory is) */
- (id)heap                                  { return _parent != nil ? [_parent heap] : _part.heap; }
- (NSUInteger)heapOffset                    { return _parent != nil ? [_parent heapOffset] : _part.offset; }
- (BOOL)isAliasable                         { return _parent != nil ? [_parent isAliasable] : _part.aliasable; }
- (void)darwinSetHeapPart:(struct hm_heap_part)part { _part = part; }

/* the layout's own bytes, every level and slice of it (the core's plan, which -heapTextureSizeAndAlignWithDescriptor:
 * answers with too, so that a heap counts a texture as it sized it); a view's are its parent's memory */
- (NSUInteger)allocatedSize
{
	return (NSUInteger)arcturus_engine_texture_allocated_bytes(_texture);
}

/* its room in the heap is the next resource's; its memory stays its own (ArcturusHeap) */
- (void)makeAliasable
{
	if (_parent != nil) {
		[_parent makeAliasable];
	} else {
		hm_heap_part_alias(&_part);
	}
}

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
	if (state == MTLPurgeableStateVolatile || state == MTLPurgeableStateEmpty) {
		HM_ONCE("a texture was asked to become purgeable; the kernel does not purge GPU memory here, so it stays non-volatile\n");
	}
	return MTLPurgeableStateNonVolatile;
}

/* --- <MTLResourceSPI> --- */

/* complete the moment it exists: the memory is mapped and -replaceRegion: has copied when it returns; nothing is deferred
 * (CoreAnimation's finish_image waits on this, and NO would be a wait for ever) */
- (BOOL)isComplete                               { return YES; }
- (void)waitUntilComplete                        { }
- (MTLResourceOptions)unfilteredResourceOptions  { return _askedOptions; }
- (NSUInteger)protectionOptions                  { return 0; }   /* no protected memory on this port */
- (BOOL)isPurgeable                              { return NO; }
- (BOOL)doesAliasResource:(id)resource           { (void)resource; return NO; }
- (BOOL)doesAliasAnyResources:(const id *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (BOOL)doesAliasAllResources:(const id *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (int)responsibleProcess                        { return 0; }   /* no accounting of GPU memory by process in this kernel */
- (void)setResponsibleProcess:(int)pid           { (void)pid; }

/* --- <MTLTexture>: the shape --- */

- (NSUInteger)width                 { return arcturus_engine_texture_width(_texture); }
- (NSUInteger)height                { return arcturus_engine_texture_height(_texture); }
- (NSUInteger)depth                 { return arcturus_engine_texture_type(_texture) == MTLTextureType3D ? arcturus_engine_texture_depth(_texture) : 1; }
- (MTLPixelFormat)pixelFormat       { return _ycbcr != 0 ? _ycbcrFormat : _askedFormat != 0 ? _askedFormat : (MTLPixelFormat)arcturus_engine_texture_format(_texture); }
- (void)darwinAskedFormat:(MTLPixelFormat)format { _askedFormat = format; }
- (MTLTextureType)textureType       { return (MTLTextureType)arcturus_engine_texture_type(_texture); }
- (MTLTextureUsage)usage            { return _usage; }
- (NSUInteger)mipmapLevelCount      { return arcturus_engine_texture_levels(_texture); }
- (NSUInteger)arrayLength
{
	const unsigned type = arcturus_engine_texture_type(_texture);

	return type == MTLTextureType2DArray || type == MTLTextureType1DArray ? arcturus_engine_texture_depth(_texture) :
	       type == MTLTextureTypeCubeArray ? arcturus_engine_texture_depth(_texture) / 6 : 1;
}
- (NSUInteger)sampleCount           { return _askedSamples != 0 ? _askedSamples : arcturus_engine_texture_samples(_texture); }
- (void)darwinAskedSamples:(NSUInteger)count { _askedSamples = count; }
- (BOOL)isFramebufferOnly           { return NO; }    /* every texture here can be read back and written by the processor */
- (BOOL)allowGPUOptimizedContents   { return _allowGPUOptimizedContents; }
- (id)parentTexture                 { return _parent; }
- (NSUInteger)parentRelativeLevel   { return _parentLevel; }
- (NSUInteger)parentRelativeSlice   { return _parentSlice; }
- (id)rootResource                  { return _parent != nil ? [_parent rootResource] : self; }
- (id)buffer                        { return nil; }   /* not a view of an MTLBuffer either: the memory is the texture's own */
- (NSUInteger)bufferOffset          { return 0; }
- (NSUInteger)bufferBytesPerRow     { return (NSUInteger)arcturus_engine_texture_bytes_per_row(_texture); }   /* the GPU's pitch */
- (IOSurfaceRef)iosurface           { return _iosurface; }
- (NSUInteger)iosurfacePlane        { return _iosurfacePlane; }
/* A surface whose rows the GPU cannot take as they lie (a pitch that is not a multiple of 64 bytes: a client that chose
 * its own bytesPerRow, 480 for a 120-pixel BGRA picture) is read through a copy of its rows in a texture of the GPU's
 * layout. The copy is made again whenever the surface's seed has moved, which IOSurface does on every unlock after a
 * write, at the moment the texture is bound for a draw -- so a draw sees the surface as it was when the draw was encoded,
 * which is what a sample of a surface another program is still writing could show anyway. */
/* (a view's are its parent's: what is drawn through it has the same way to go) */
- (BOOL)darwinIsShadow { return _parent != nil ? [_parent darwinIsShadow] : _shadow; }
- (BOOL)darwinIsTurned { return _parent != nil ? [_parent darwinIsTurned] : _turnedSurface != NULL; }

- (void)darwinSetTurned:(arcturus_engine_texture *)surface rotation:(unsigned)rotation
{
	_turnedSurface = surface;
	_turn = rotation;
}

/* the framebuffer as drawn, turned into the surface the display scans out */
- (void)darwinTurnInto:(arcturus_engine_cb *)cb
{
	if (_parent != nil) {
		[_parent darwinTurnInto:cb];
		return;
	}
	if (_turnedSurface != NULL && arcturus_engine_cb_blit_rotated(cb, _texture, _turnedSurface, _turn) != 0) {
		HM_ONCE("refused: a turned framebuffer's copy into its surface: %s\n", arcturus_engine_error());
	}
}

/* A copy a kernel or a pass may have written: its rows back into the surface, the surface's seed moving as for any
 * write, and the copy then current with it (the next refresh does not read back what was just written). */
- (void)darwinWriteBackShadow
{
	if (_parent != nil) {
		[_parent darwinWriteBackShadow];
		return;
	}
	if (!_shadow || _iosurface == NULL || (_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) == 0) {
		return;
	}
	/* Only the bytes the GPU changed from the base go back. CoreAnimation draws one surface (the App Library's
	 * snapshot) in several passes through several textures, each a copy of its own, and the next pass's copy is taken
	 * when it is encoded -- before the last one's command buffer has written back when the GPU is busy. Writing a
	 * whole copy back then put its stale rows over what the other pass drew: black bands that moved from frame to
	 * frame. Against the base, each copy carries only its own drawing, and passes into different parts merge. */
	const size_t bytes = IOSurfaceGetBytesPerRow(_iosurface) * IOSurfaceGetHeight(_iosurface);
	const double began = hm_now();
	uint8_t *now = malloc(bytes);

	if (now == NULL || IOSurfaceLock(_iosurface, 0, NULL) != kIOReturnSuccess) {
		free(now);
		return;
	}
	uint8_t *surface = IOSurfaceGetBaseAddress(_iosurface);

	memcpy(now, _shadowBase != NULL ? _shadowBase : surface, bytes);
	(void)arcturus_engine_texture_read(_texture, 0, 0, arcturus_engine_texture_width(_texture), arcturus_engine_texture_height(_texture), now,
					(uint64_t)IOSurfaceGetBytesPerRow(_iosurface));
	if (_shadowBase == NULL) {
		memcpy(surface, now, bytes);
	} else {
		for (size_t i = 0; i < bytes; i++) {
			if (now[i] != _shadowBase[i]) {
				surface[i] = now[i];
			}
		}
	}
	IOSurfaceUnlock(_iosurface, 0, NULL);
	free(_shadowBase);
	_shadowBase = now;
	_shadowSeed = IOSurfaceGetSeed(_iosurface);
	hm_fps_shadow(NO, hm_now() - began);
}

- (void)darwinShadow:(IOSurfaceRef)surface
{
	[self darwinSetIOSurface:surface plane:0];
	_shadow = YES;
	_shadowSeed = IOSurfaceGetSeed(surface) + 1;   /* (not the surface's seed: the first refresh copies) */
	[self darwinRefreshShadow];
}

/* A '420f' or '420v' surface sampled as Metal's private format 500. Apple's texture unit converts YCbCr to RGB as it
 * samples, and CoreAnimation's shader (fixed_frag_lph_cph) takes the sample as the colour: it does no conversion of
 * its own. The A6xx texture unit has no such conversion -- it returns (Y, Cb, Cr) as they are (probe 9m2), which drew
 * the home screen's wallpaper with its orange pink and its teal olive. So such a texture is an RGBA8 copy converted
 * here, from the surface's matrix (its IOSurfaceYCbCrMatrix attachment: BT.709 when it says so, BT.601 otherwise,
 * which is what the wallpaper's own HEIC declares) and range, made again when the surface's seed moves as the other
 * copies are. Each 2x2 block of luma takes its one chroma sample (the 4:2:0 siting). */
- (void)darwinShadowYCbCr:(IOSurfaceRef)surface format:(MTLPixelFormat)format
{
	CFTypeRef matrix = IOSurfaceCopyValue(surface, CFSTR("IOSurfaceYCbCrMatrix"));

	_ycbcr = 1;
	_ycbcrFormat = format;
	if (matrix != NULL) {
		if (CFGetTypeID(matrix) == CFStringGetTypeID() && CFStringFind((CFStringRef)matrix, CFSTR("709"), 0).location != kCFNotFound) {
			_ycbcr = 2;
		}
		CFRelease(matrix);
	}
	_ycbcrFull = IOSurfaceGetPixelFormat(surface) != 0x34323076;   /* not '420v' */
	[self darwinShadow:surface];
}

- (void)darwinConvertYCbCr
{
	const size_t w = arcturus_engine_texture_width(_texture), h = arcturus_engine_texture_height(_texture);
	const uint8_t *luma = IOSurfaceGetBaseAddressOfPlane(_iosurface, 0), *chroma = IOSurfaceGetBaseAddressOfPlane(_iosurface, 1);
	const size_t lumaRow = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 0), chromaRow = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 1);
	const size_t cw = IOSurfaceGetWidthOfPlane(_iosurface, 1), ch = IOSurfaceGetHeightOfPlane(_iosurface, 1);
	/* Kr, Kb of the matrix; G from Y = Kr R + Kg G + Kb B */
	const float kr = _ycbcr == 2 ? 0.2126f : 0.299f, kb = _ycbcr == 2 ? 0.0722f : 0.114f, kg = 1.0f - kr - kb;
	const float ys = _ycbcrFull ? 1.0f : 255.0f / 219.0f, yo = _ycbcrFull ? 0.0f : 16.0f, cs = _ycbcrFull ? 1.0f : 255.0f / 224.0f;
	uint8_t *rows = malloc(w * h * 4);

	if (rows == NULL || luma == NULL || chroma == NULL || cw == 0 || ch == 0) {
		free(rows);
		return;
	}
	for (size_t j = 0; j < h; j++) {
		const uint8_t *yl = luma + j * lumaRow, *cl = chroma + MIN(j / 2, ch - 1) * chromaRow;
		uint8_t *out = rows + j * w * 4;

		for (size_t i = 0; i < w; i++) {
			const size_t c = MIN(i / 2, cw - 1) * 2;

			/* RGB8_420_2P (540) is the planes as they are, the chroma at each pixel: R Cr, G Y, B Cb. VideoToolbox's
			 * converter samples it, takes (G, B, R) as (Y, Cb, Cr) and applies the matrix itself; converted here
			 * too, the live wallpaper came out in colours it never had. */
			if (_ycbcrFormat == (MTLPixelFormat)540) {
				out[4 * i] = cl[c + 1];
				out[4 * i + 1] = yl[i];
				out[4 * i + 2] = cl[c];
				out[4 * i + 3] = 255;
				continue;
			}
			const float y = (yl[i] - yo) * ys, cb = (cl[c] - 128.0f) * cs, cr = (cl[c + 1] - 128.0f) * cs;
			const float r = y + 2.0f * (1.0f - kr) * cr, b = y + 2.0f * (1.0f - kb) * cb;
			const float g = (y - kr * r - kb * b) / kg;

			out[4 * i] = hm_clamp8(r);
			out[4 * i + 1] = hm_clamp8(g);
			out[4 * i + 2] = hm_clamp8(b);
			out[4 * i + 3] = 255;
		}
	}
	(void)arcturus_engine_texture_replace(_texture, 0, 0, (unsigned)w, (unsigned)h, rows, (uint64_t)w * 4);
	free(rows);
}

- (void)darwinRefreshShadow
{
	if (_parent != nil) {
		[_parent darwinRefreshShadow];   /* the rows a view reads are its parent's, copy included */
		return;
	}
	uint32_t seed;

	if (!_shadow || _iosurface == NULL || (seed = IOSurfaceGetSeed(_iosurface)) == _shadowSeed) {
		return;
	}
	if (IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) {
		return;
	}
	const double began = hm_now();
	if (_ycbcr != 0) {
		[self darwinConvertYCbCr];
	} else {
		(void)arcturus_engine_texture_replace(_texture, 0, 0, arcturus_engine_texture_width(_texture), arcturus_engine_texture_height(_texture),
						   IOSurfaceGetBaseAddress(_iosurface), (uint64_t)IOSurfaceGetBytesPerRow(_iosurface));
		/* a copy something writes keeps what it took, for -darwinWriteBackShadow to tell its own drawing from */
		if ((_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) != 0) {
			const size_t bytes = IOSurfaceGetBytesPerRow(_iosurface) * IOSurfaceGetHeight(_iosurface);

			if (_shadowBase == NULL) {
				_shadowBase = malloc(bytes);
			}
			if (_shadowBase != NULL) {
				memcpy(_shadowBase, IOSurfaceGetBaseAddress(_iosurface), bytes);
			}
		}
	}
	IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, NULL);
	_shadowSeed = seed;
	hm_fps_shadow(YES, hm_now() - began);
}

- (void)darwinSetIOSurface:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
	if (surface != NULL) {
		CFRetain(surface);
	}
	if (_iosurface != NULL) {
		CFRelease(_iosurface);
	}
	_iosurface = surface;
	_iosurfacePlane = plane;
}
- (BOOL)isShareable                 { return NO; }
- (BOOL)isSparse                    { return NO; }
- (NSUInteger)firstMipmapInTail     { return 0; }
- (NSUInteger)tailSizeInBytes       { return 0; }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
/* the identity: red 2, green 3, blue 4, alpha 5 (MTLTextureSwizzle). The catch-all's zeros would be four
 * MTLTextureSwizzleZero, a texture every channel of which reads 0. */
- (MTLTextureSwizzleChannels)swizzle { return _swizzled ? _swizzle : MTLTextureSwizzleChannelsDefault; }

/* what an argument buffer holds for this texture: the core's id, which a draw or dispatch reading the buffer finds the
 * texture by (a view of a level or slices is a texture of its own, with its own) */
- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { arcturus_engine_texture_resource_id(_texture) };

	return rid;
}

/* A shared texture handle names GPU memory to another process; the kernel's allocations are per client here. */
- (id)newSharedTextureHandle
{
	hm_refusal(self, _cmd, "has no shared textures to hand across processes; it returns nil");
	return nil;
}

/* A view is a second descriptor over the same memory: another format of the same size, some of the levels or slices, a
 * swizzle (arcturus_engine_texture_new_view). One that changes nothing -- sokol-gfx asks for it of every image it
 * samples, for it binds views and never images -- shares the parent's own. Either keeps the parent alive, and what cannot
 * be made is refused out loud, because of what a quiet nil did in the earlier plug-in: CoreAnimation's update_image
 * stored it, unchecked, over a texture it already had, and images composited as nothing. */
/* the texture's slices, as Metal counts a view's: an array's layers, a cube's six faces (an array of cubes' too), one of
 * anything else, a 3D texture's planes among it */
- (NSUInteger)darwinSlices
{
	return [self textureType] == MTLTextureType3D ? 1 : arcturus_engine_texture_slices(_texture);
}

- (id)darwinViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)type levels:(NSRange)levels
			 slices:(NSRange)slices asked:(SEL)cmd
{
	ArcturusTexture *view;
	arcturus_engine_texture *own = NULL;
	/* (a Depth16Unorm texture is a Depth32Float one that answers so, and so is a view of it: hm_depth16) */
	const BOOL depth16 = pixelFormat == MTLPixelFormatDepth16Unorm && _askedFormat == MTLPixelFormatDepth16Unorm;

	/* the whole texture as it is shares its handle; anything else (a level, a slice, another format of the same size a
	 * pixel -- MPS takes each level of a pyramid so) is the core's own view of the same memory */
	if (pixelFormat != [self pixelFormat] || type != [self textureType] || levels.location != 0 ||
	    levels.length != [self mipmapLevelCount] || slices.location != 0 || slices.length != [self darwinSlices]) {
		own = arcturus_engine_texture_new_view(_texture, (unsigned)(depth16 ? MTLPixelFormatDepth32Float : pixelFormat), (unsigned)type, (unsigned)levels.location, (unsigned)levels.length,
						    (unsigned)slices.location, (unsigned)slices.length);
		if (own == NULL) {
			hm_print("refused: -[%s %s] format %lu type %lu levels %lu+%lu slices %lu+%lu of a texture of format %lu type %lu "
				 "with %lu levels: %s; it returns nil\n",
				 class_getName(object_getClass(self)), sel_getName(cmd), (unsigned long)pixelFormat, (unsigned long)type,
				 (unsigned long)levels.location, (unsigned long)levels.length, (unsigned long)slices.location,
				 (unsigned long)slices.length, (unsigned long)[self pixelFormat], (unsigned long)[self textureType],
				 (unsigned long)[self mipmapLevelCount], arcturus_engine_error());
			return nil;
		}
	}
	view = [[ArcturusTexture alloc] init];   /* -[_MTLObjectWithLabel init], as the designated initialiser above */
	if (view == nil) {
		if (own != NULL) arcturus_engine_texture_free(own);
		return nil;
	}
	view->_parent = [self retain];
	view->_device = [_device retain];
	view->_texture = own != NULL ? own : _texture;
	view->_ownsView = own != NULL;
	view->_parentLevel = levels.location;
	view->_parentSlice = slices.location;
	view->_usage = _usage;
	view->_askedOptions = _askedOptions;
	view->_memoryless = _memoryless;
	view->_allowGPUOptimizedContents = _allowGPUOptimizedContents;
	view->_uniqueIdentifier = hm_next_resource_id();
	view->_swizzled = _swizzled;           /* (the core's view keeps it) */
	view->_swizzle = _swizzle;
	view->_askedFormat = depth16 ? pixelFormat : 0;
	view->_askedSamples = _askedSamples;
	if (own == NULL) {
		view->_ycbcr = _ycbcr;
		view->_ycbcrFormat = _ycbcrFormat;
	}
	if (_iosurface != NULL) {
		view->_iosurface = (IOSurfaceRef)CFRetain(_iosurface);
		view->_iosurfacePlane = _iosurfacePlane;
	}
	return view;
}

- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
{
	return [self darwinViewWithPixelFormat:pixelFormat textureType:[self textureType]
					levels:NSMakeRange(0, [self mipmapLevelCount]) slices:NSMakeRange(0, [self darwinSlices]) asked:_cmd];
}

- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices
{
	return [self darwinViewWithPixelFormat:pixelFormat textureType:type levels:levels slices:slices asked:_cmd];
}

- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices
			    swizzle:(MTLTextureSwizzleChannels)swizzle
{
	ArcturusTexture *view = [self darwinViewWithPixelFormat:pixelFormat textureType:type levels:levels slices:slices asked:_cmd];
	arcturus_engine_texture *swizzled;

	if (view == nil || (swizzle.red == MTLTextureSwizzleRed && swizzle.green == MTLTextureSwizzleGreen &&
			    swizzle.blue == MTLTextureSwizzleBlue && swizzle.alpha == MTLTextureSwizzleAlpha)) {
		return view;
	}
	/* the same memory through a descriptor of its own, its swizzle over the view's (the core composes them) */
	swizzled = arcturus_engine_texture_new_swizzled(view->_texture, swizzle.red, swizzle.green, swizzle.blue, swizzle.alpha);
	if (swizzled == NULL) {
		hm_print("refused: a view swizzled (%u %u %u %u): %s; it returns nil\n", swizzle.red, swizzle.green, swizzle.blue, swizzle.alpha,
			 arcturus_engine_error());
		[view release];
		return nil;
	}
	if (view->_ownsView) arcturus_engine_texture_free(view->_texture);
	view->_texture = swizzled;
	view->_ownsView = YES;
	[view darwinSetSwizzle:swizzle];
	return view;
}

/* the texture reads through SWIZZLE, over what it read through before: a component naming red names what red was */
- (void)darwinSetSwizzle:(MTLTextureSwizzleChannels)swizzle
{
	const MTLTextureSwizzleChannels under = [self swizzle];
	const MTLTextureSwizzle was[6] = { MTLTextureSwizzleZero, MTLTextureSwizzleOne, under.red, under.green, under.blue, under.alpha };

	_swizzled = YES;
	_swizzle = MTLTextureSwizzleChannelsMake(was[swizzle.red], was[swizzle.green], was[swizzle.blue], was[swizzle.alpha]);
}

/* --- <MTLTexture>: the bytes --- */

/* a level or slice this texture has not got, a region with depth, or no bytes at all: refused by name and nothing is
 * copied, because a copy into level 0 instead would read as a result */
- (BOOL)darwinRegion:(MTLRegion)region level:(NSUInteger)level slice:(NSUInteger)slice bytes:(const void *)bytes isFor:(const char *)what
{
	const BOOL layered = hm_layered(arcturus_engine_texture_type(_texture));
	if (level >= arcturus_engine_texture_levels(_texture) || (slice != 0 && !(layered && slice < arcturus_engine_texture_depth(_texture)))) {
		hm_print("refused: %s of level %lu, slice %lu: this texture has %u level(s) and one slice; nothing is copied\n",
			 what, (unsigned long)level, (unsigned long)slice, arcturus_engine_texture_levels(_texture));
		return NO;
	}
	if ((region.origin.z != 0 || region.size.depth != 1) && arcturus_engine_texture_type(_texture) != MTLTextureType3D) {
		hm_print("refused: %s of a region at z %lu with depth %lu: a 2D texture has z 0 and depth 1; nothing is copied\n",
			 what, (unsigned long)region.origin.z, (unsigned long)region.size.depth);
		return NO;
	}
	if (bytes == NULL) {
		hm_print("refused: %s with no bytes; nothing is copied\n", what);
		return NO;
	}
	return YES;
}

/* a Depth16Unorm texture's rows, which it keeps as floats (hm_depth16): the engine's to turn into 16 bits a depth and back.
 * NO: not such a texture */
- (BOOL)darwinDepth16:(MTLRegion)region level:(NSUInteger)level slice:(NSUInteger)slice from:(const void *)from to:(void *)to row:(NSUInteger)row
{
	const unsigned x = (unsigned)region.origin.x, y = (unsigned)region.origin.y, w = (unsigned)region.size.width, h = (unsigned)region.size.height;

	if (_askedFormat != MTLPixelFormatDepth16Unorm) {
		return NO;
	}
	if ((from != NULL ? arcturus_engine_texture_replace_plane(_texture, ARCTURUS_ENGINE_PLANE_DEPTH16, (unsigned)level, (unsigned)slice, x, y, w, h, from, row)
			  : arcturus_engine_texture_read_plane(_texture, ARCTURUS_ENGINE_PLANE_DEPTH16, (unsigned)level, (unsigned)slice, x, y, w, h, to, row)) != 0) {
		hm_print("refused: %s of %ux%u of a Depth16Unorm texture: %s; nothing is copied\n", from != NULL ? "replaceRegion" : "getBytes", w, h,
			 arcturus_engine_error());
	}
	return YES;
}

/* The 4-argument form is Apple's own convenience over the 6-argument one: -[IOGPUMetalTexture replaceRegion:mipmapLevel:
 * withBytes:bytesPerRow:] sends the 6-argument form with slice 0 and bytesPerImage 0, and AGXTexture overrides only the
 * 6-argument forms. The same shape here, so that one implementation holds every rule. */
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bytesPerRow
{
	[self replaceRegion:region mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:bytesPerRow bytesPerImage:0];
}

- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes
	  bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage
{
	HM_MAIN_TIMED("replaceRegion");
	if (![self darwinRegion:region level:level slice:slice bytes:bytes isFor:"replaceRegion"] ||
	    [self darwinDepth16:region level:level slice:slice from:bytes to:NULL row:bytesPerRow]) {
		return;
	}
	[self darwinRefreshShadow];
	/* a 2D array's layer SLICE, or a cube's face: the core's slice copy, one slice at the layer */
	if (hm_layered(arcturus_engine_texture_type(_texture))) {
		if (arcturus_engine_texture_replace_3d(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y, (unsigned)slice, (unsigned)region.size.width,
						    (unsigned)region.size.height, 1, bytes, bytesPerRow, bytesPerImage) != 0) {
			hm_print("refused: replaceRegion of %lux%lu of layer %lu of a 2D array: %s; nothing is copied\n", (unsigned long)region.size.width,
				 (unsigned long)region.size.height, (unsigned long)slice, arcturus_engine_error());
		}
		return;
	}
	/* a 3D texture's slices, each image BYTES_PER_IMAGE further on in the caller's memory (ignored for one image) */
	if (arcturus_engine_texture_type(_texture) == MTLTextureType3D) {
		if (arcturus_engine_texture_replace_3d(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y, (unsigned)region.origin.z,
						    (unsigned)region.size.width, (unsigned)region.size.height, (unsigned)region.size.depth, bytes,
						    bytesPerRow, bytesPerImage) != 0) {
			hm_print("refused: replaceRegion of %lux%lux%lu of a 3D texture: %s; nothing is copied\n", (unsigned long)region.size.width,
				 (unsigned long)region.size.height, (unsigned long)region.size.depth, arcturus_engine_error());
		}
		return;
	}
	/* BYTES_PER_ROW is the CALLER's stride for the caller's memory; the texture's rows are arcturus-engine's pitch apart, and
	 * the core copies row by row between the two (a region outside the texture, or a stride shorter than its rows, is
	 * its refusal, with the numbers) */
	if (arcturus_engine_texture_replace_level(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y,
					       (unsigned)region.size.width, (unsigned)region.size.height, bytes, bytesPerRow) != 0) {
		hm_print("refused: replaceRegion of %lux%lu at (%lu, %lu), the caller's rows %lu bytes apart: %s; nothing is copied\n",
			 (unsigned long)region.size.width, (unsigned long)region.size.height, (unsigned long)region.origin.x,
			 (unsigned long)region.origin.y, (unsigned long)bytesPerRow, arcturus_engine_error());
	}
	[self darwinWriteBackShadow];   /* (a surface behind a copy has them too) */
}

- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bytesPerRow fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level
{
	[self getBytes:bytes bytesPerRow:bytesPerRow bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
}

- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
{
	HM_MAIN_TIMED("getBytes");
	if (![self darwinRegion:region level:level slice:slice bytes:bytes isFor:"getBytes"] ||
	    [self darwinDepth16:region level:level slice:slice from:NULL to:bytes row:bytesPerRow]) {
		return;
	}
	[self darwinRefreshShadow];
	if (hm_layered(arcturus_engine_texture_type(_texture))) {
		if (arcturus_engine_texture_read_3d(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y, (unsigned)slice, (unsigned)region.size.width,
						 (unsigned)region.size.height, 1, bytes, bytesPerRow, bytesPerImage) != 0) {
			hm_print("refused: getBytes of %lux%lu of layer %lu of a 2D array: %s; nothing is copied\n", (unsigned long)region.size.width,
				 (unsigned long)region.size.height, (unsigned long)slice, arcturus_engine_error());
		}
		return;
	}
	if (arcturus_engine_texture_type(_texture) == MTLTextureType3D) {
		if (arcturus_engine_texture_read_3d(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y, (unsigned)region.origin.z,
						 (unsigned)region.size.width, (unsigned)region.size.height, (unsigned)region.size.depth, bytes, bytesPerRow,
						 bytesPerImage) != 0) {
			hm_print("refused: getBytes of %lux%lux%lu of a 3D texture: %s; nothing is copied\n", (unsigned long)region.size.width,
				 (unsigned long)region.size.height, (unsigned long)region.size.depth, arcturus_engine_error());
		}
		return;
	}
	if (arcturus_engine_texture_read_level(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y,
					    (unsigned)region.size.width, (unsigned)region.size.height, bytes, bytesPerRow) != 0) {
		hm_print("refused: getBytes of %lux%lu at (%lu, %lu), the caller's rows %lu bytes apart: %s; nothing is copied\n",
			 (unsigned long)region.size.width, (unsigned long)region.size.height, (unsigned long)region.origin.x,
			 (unsigned long)region.origin.y, (unsigned long)bytesPerRow, arcturus_engine_error());
	}
}

/* --- <MTLTextureSPI> --- */

- (BOOL)isCompressed                      { return NO; }   /* linear rows; no lossless compression on this GPU's path */
- (NSInteger)compressionFeedback          { return 0; }
- (BOOL)isDrawable                        { return NO; }   /* no CAMetalLayer hands these out */
- (unsigned)swizzleKey                    { return 0; }    /* the identity swizzle's key */
- (NSUInteger)numFaces
{
	return [self textureType] == MTLTextureTypeCube || [self textureType] == MTLTextureTypeCubeArray ? 6 : 1;
}
- (NSUInteger)rotation                    { return 0; }
- (uint64_t)uniqueIdentifier              { return _uniqueIdentifier; }
- (uint64_t)gpuHandle                     { return _uniqueIdentifier; }
- (uint64_t)gpuAddress                    { return arcturus_engine_texture_gpu_address(_texture); }   /* real: the Bo's */
- (uint64_t)sparseSurfaceDefaultValue     { return 0; }    /* nothing is sparse, so nothing is unmapped */

/* the index in a resource table, for argument buffers: there is no table here (the dispatch binds by descriptor), so the
 * answer is 0 and the line is what makes a caller that writes it somewhere readable in the log */
- (NSUInteger)resourceIndex
{
	HM_ONCE("a texture's resourceIndex was asked for; this plug-in has no resource table (no argument buffers), and answers 0\n");
	return 0;
}

/* --- <MTLTextureImplementation> --- */

/* what Metal's diagnostics print for this texture; the argument is Apple's indent level */
- (NSString *)formattedDescription:(NSUInteger)level
{
	(void)level;
	return [NSString stringWithFormat:@"<%s %p \"%@\": %lux%lu, pixel format %lu, usage %#lx, rows %lu bytes apart (the GPU's "
					  "pitch), GPU address %#llx, id %llu>", class_getName(object_getClass(self)), self, [self label],
					  (unsigned long)[self width], (unsigned long)[self height], (unsigned long)[self pixelFormat],
					  (unsigned long)_usage, (unsigned long)[self bufferBytesPerRow],
					  (unsigned long long)arcturus_engine_texture_gpu_address(_texture), (unsigned long long)_uniqueIdentifier];
}

@end

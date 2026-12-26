/*
 * The blit encoder: copy and fill, by the GPU's command processor.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/* a buffer of another device, or an object standing in for one, cannot be bound here; said by name */
static arcturus_engine_buffer *
hm_buffer_of(id self, id object, const char *what)
{
	if (object == nil) {
		hm_print("refused: a blit on %s without a %s buffer\n", class_getName(object_getClass(self)), what);
		return NULL;
	}
	if (![object isKindOfClass:[ArcturusBuffer class]]) {
		hm_print("refused: the %s buffer is a %s, not a buffer of this device\n", what, class_getName(object_getClass(object)));
		return NULL;
	}
	return [(ArcturusBuffer *)object darwinBuffer];
}

/* a texture of this device, or a refusal by name (the command buffer ends in error) */
static arcturus_engine_texture *
hm_blit_texture(arcturus_engine_cb *cb, id object, const char *what)
{
	if (object == nil || ![object isKindOfClass:[ArcturusTexture class]]) {
		char why[160];

		snprintf(why, sizeof(why), "a texture copy's %s is %s, not a texture of this device", what,
			 object != nil ? class_getName(object_getClass(object)) : "nil");
		hm_print("refused: %s\n", why);
		arcturus_engine_cb_refuse(cb, why);
		return NULL;
	}
	/* (a surface read through a copy: the copy as the surface is now) */
	[(ArcturusTexture *)object darwinRefreshShadow];
	return [(ArcturusTexture *)object darwinTexture];
}

/* where a region of DEPTH images starting at SLICE and Z lies in TEXTURE's slices: planes of a 3D texture, which has no
 * layers, or one layer of an array, one face of a cube, or the 0 of anything else. NO: not a region Metal has */
static BOOL
hm_place(arcturus_engine_texture *texture, NSUInteger slice, NSUInteger z, NSUInteger depth, unsigned *first)
{
	const BOOL planes = arcturus_engine_texture_type(texture) == MTLTextureType3D;

	*first = (unsigned)(planes ? z : slice);
	return planes ? slice == 0 : z == 0 && depth == 1;
}

static BOOL
hm_is_pvrtc(arcturus_engine_texture *texture)
{
	const unsigned format = arcturus_engine_texture_format(texture);

	return format >= MTLPixelFormatPVRTC_RGB_2BPP && format <= MTLPixelFormatPVRTC_RGBA_4BPP_sRGB;
}

/* the plane of TEXTURE that a buffer's rows are to hold, by the copy's options: ARCTURUS_ENGINE_PLANE_*, or -1 where the
 * texture's own rows are meant */
static int
hm_plane_of(id texture, MTLBlitOption options)
{
	if (options & MTLBlitOptionStencilFromDepthStencil) {
		return ARCTURUS_ENGINE_PLANE_STENCIL;
	}
	/* (Depth16Unorm is kept in floats, hm_depth16, and its rows have 16 bits a depth) */
	return [texture pixelFormat] == MTLPixelFormatDepth16Unorm ? ARCTURUS_ENGINE_PLANE_DEPTH16 : -1;
}

/* a refusal, said and given to the command buffer */
static void
hm_refuse_copy(arcturus_engine_cb *cb, const char *what, MTLSize size, NSUInteger slice, NSUInteger z, const char *why)
{
	char said[320];

	snprintf(said, sizeof(said), "%s of %lux%lux%lu, slice %lu, z %lu: %s", what, (unsigned long)size.width, (unsigned long)size.height,
		 (unsigned long)size.depth, (unsigned long)slice, (unsigned long)z, why);
	hm_print("refused: %s\n", said);
	arcturus_engine_cb_refuse(cb, said);
}

@implementation ArcturusBlitCommandEncoder

+ (void)load
{
	hm_adopt(self, @protocol(MTLBlitCommandEncoder), "MTLBlitCommandEncoder");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithDarwinCommandBuffer:(ArcturusCommandBuffer *)commandBuffer
{
	self = [super initWithCommandBuffer:commandBuffer];   /* retains the buffer; -endEncoding gives it back */
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;
	return self;
}

- (id)device { return [_commandBuffer device]; }

- (void)copyFromBuffer:(id)source sourceOffset:(NSUInteger)sourceOffset toBuffer:(id)destination
     destinationOffset:(NSUInteger)destinationOffset size:(NSUInteger)size
{
	arcturus_engine_buffer *from = hm_buffer_of(self, source, "source");
	arcturus_engine_buffer *to = hm_buffer_of(self, destination, "destination");
	arcturus_engine_cb *cb = [_commandBuffer darwinCommandBuffer];

	if (from == NULL || to == NULL) {
		arcturus_engine_cb_refuse(cb, "a buffer copy named a buffer that is not this device's");
		return;
	}
	if (arcturus_engine_cb_copy(cb, from, sourceOffset, to, destinationOffset, size) != 0) {
		hm_print("refused: a copy of %lu bytes: %s\n", (unsigned long)size, arcturus_engine_error());   /* (left out, or the buffer ends in error: hm_strict) */
	}
}

- (void)fillBuffer:(id)buffer range:(NSRange)range value:(uint8_t)value
{
	arcturus_engine_buffer *target = hm_buffer_of(self, buffer, "fill");
	arcturus_engine_cb *cb = [_commandBuffer darwinCommandBuffer];

	if (target == NULL) {
		arcturus_engine_cb_refuse(cb, "a fill named a buffer that is not this device's");
		return;
	}
	if (arcturus_engine_cb_fill(cb, target, range.location, range.length, value) != 0) {
		hm_print("refused: a fill of %lu bytes: %s\n", (unsigned long)range.length, arcturus_engine_error());
	}
}

/* Correct as nothing, and a statement about this device rather than a shortcut: a fence orders passes within a queue,
 * and this queue runs every command buffer, and every command in it, in order -- arcturus-engine invalidates the GPU's
 * caches before a dispatch and flushes them after it, so what a blit wrote is what the next dispatch reads. */
- (void)updateFence:(id)fence  { (void)fence; }
- (void)waitForFence:(id)fence { (void)fence; }

/* Texture copies are arcturus-engine's 2D engine (arcturus_engine_cb_copy_slice: turnip's r2d copy, one pixel format, texel
 * for texel), an image at a time: a 3D texture's planes one after another. */
- (void)copyFromTexture:(id)sourceTexture sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel
	   sourceOrigin:(MTLOrigin)sourceOrigin sourceSize:(MTLSize)sourceSize toTexture:(id)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin
{
	arcturus_engine_cb *cb = [_commandBuffer darwinCommandBuffer];
	arcturus_engine_texture *from = hm_blit_texture(cb, sourceTexture, "source");
	arcturus_engine_texture *to = from != NULL ? hm_blit_texture(cb, destinationTexture, "destination") : NULL;
	unsigned first, into;

	if (to == NULL) {
		return;
	}
	hm_shadow_target(destinationTexture, (id<MTLCommandBuffer>)_commandBuffer);
	if (!hm_place(from, sourceSlice, sourceOrigin.z, sourceSize.depth, &first) ||
	    !hm_place(to, destinationSlice, destinationOrigin.z, sourceSize.depth, &into)) {
		hm_refuse_copy(cb, "a texture copy", sourceSize, sourceSlice, sourceOrigin.z,
			       "a depth and a z are a 3D texture's, a slice any other's");
		return;
	}
	for (NSUInteger i = 0; i < sourceSize.depth; i++) {
		if (arcturus_engine_cb_copy_slice(cb, from, first + (unsigned)i, (unsigned)sourceLevel, (unsigned)sourceOrigin.x,
					       (unsigned)sourceOrigin.y, (unsigned)sourceSize.width, (unsigned)sourceSize.height, to,
					       into + (unsigned)i, (unsigned)destinationLevel, (unsigned)destinationOrigin.x,
					       (unsigned)destinationOrigin.y) != 0) {
			/* the buffer ends in error; what was asked, for telling a copy of a texture onto itself from two textures
			 * that share their memory */
			hm_print("refused: a texture copy: %s (%s texture %p, level %lu, slice %u, %lux%lu at (%lu, %lu), into %p level %lu, slice %u at (%lu, %lu))\n",
				 arcturus_engine_error(), sourceTexture == destinationTexture ? "one" : "two", (void *)sourceTexture,
				 (unsigned long)sourceLevel, first + (unsigned)i, (unsigned long)sourceSize.width, (unsigned long)sourceSize.height,
				 (unsigned long)sourceOrigin.x, (unsigned long)sourceOrigin.y, (void *)destinationTexture,
				 (unsigned long)destinationLevel, into + (unsigned)i, (unsigned long)destinationOrigin.x,
				 (unsigned long)destinationOrigin.y);
			return;
		}
	}
}

/* levelCount levels from sourceLevel, each whole, of sliceCount slices, into the same from destinationLevel and
 * destinationSlice */
- (void)copyFromTexture:(id)sourceTexture sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel
	      toTexture:(id)destinationTexture destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel sliceCount:(NSUInteger)sliceCount levelCount:(NSUInteger)levelCount
{
	for (NSUInteger s = 0; s < sliceCount; s++) {
		for (NSUInteger l = 0; l < levelCount; l++) {
			const NSUInteger w = [sourceTexture width] >> (sourceLevel + l), h = [sourceTexture height] >> (sourceLevel + l);
			const NSUInteger d = [sourceTexture textureType] == MTLTextureType3D ? [sourceTexture depth] >> (sourceLevel + l) : 1;

			[self copyFromTexture:sourceTexture sourceSlice:sourceSlice + s sourceLevel:sourceLevel + l
				 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(MAX(w, 1), MAX(h, 1), MAX(d, 1))
				    toTexture:destinationTexture destinationSlice:destinationSlice + s destinationLevel:destinationLevel + l
			    destinationOrigin:MTLOriginMake(0, 0, 0)];
		}
	}
}

/* every level of every slice, each whole: the two textures of one size, level and slice count (Metal's own rule for this form) */
- (void)copyFromTexture:(id)sourceTexture toTexture:(id)destinationTexture
{
	const NSUInteger levels = MIN([sourceTexture mipmapLevelCount], [destinationTexture mipmapLevelCount]);
	const NSUInteger cube = [sourceTexture textureType] == MTLTextureTypeCube || [sourceTexture textureType] == MTLTextureTypeCubeArray ? 6 : 1;

	[self copyFromTexture:sourceTexture sourceSlice:0 sourceLevel:0 toTexture:destinationTexture destinationSlice:0 destinationLevel:0
		   sliceCount:[sourceTexture arrayLength] * cube levelCount:levels];
}

/* each level from the one above, halved with linear filtering (arcturus_engine_cb_generate_mipmaps) */
- (void)generateMipmapsForTexture:(id)texture
{
	arcturus_engine_cb *cb = [_commandBuffer darwinCommandBuffer];
	arcturus_engine_texture *t = hm_blit_texture(cb, texture, "texture");

	if (t != NULL && arcturus_engine_cb_generate_mipmaps(cb, t) != 0) {
		hm_print("refused: generateMipmaps of a %lux%lu texture of %lu levels: %s\n", (unsigned long)[texture width],
			 (unsigned long)[texture height], (unsigned long)[texture mipmapLevelCount], arcturus_engine_error());
	}
}

/* the options a copy between a buffer and a texture is served with: none, and either plane of a combined format. PVRTC's rows
 * are refused by name */
static BOOL
hm_blit_options(arcturus_engine_cb *cb, MTLBlitOption options)
{
	char why[120];

	if (options == MTLBlitOptionNone || options == MTLBlitOptionDepthFromDepthStencil || options == MTLBlitOptionStencilFromDepthStencil) {
		return YES;
	}
	snprintf(why, sizeof(why), "a copy with blit options %#lx: none, DepthFromDepthStencil and StencilFromDepthStencil are served", (unsigned long)options);
	hm_print("refused: %s\n", why);
	arcturus_engine_cb_refuse(cb, why);
	return NO;
}

- (void)copyFromBuffer:(id)sourceBuffer sourceOffset:(NSUInteger)sourceOffset sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage sourceSize:(MTLSize)sourceSize toTexture:(id)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin
{
	[self copyFromBuffer:sourceBuffer sourceOffset:sourceOffset sourceBytesPerRow:sourceBytesPerRow sourceBytesPerImage:sourceBytesPerImage
		  sourceSize:sourceSize toTexture:destinationTexture destinationSlice:destinationSlice destinationLevel:destinationLevel
	   destinationOrigin:destinationOrigin options:MTLBlitOptionNone];
}

- (void)copyFromBuffer:(id)sourceBuffer sourceOffset:(NSUInteger)sourceOffset sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage sourceSize:(MTLSize)sourceSize toTexture:(id)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin options:(MTLBlitOption)options
{
	arcturus_engine_cb *cb = [_commandBuffer darwinCommandBuffer];

	if (!hm_blit_options(cb, options)) {
		return;
	}
	arcturus_engine_buffer *from = hm_buffer_of(self, sourceBuffer, "source");
	arcturus_engine_texture *to = from != NULL ? hm_blit_texture(cb, destinationTexture, "destination") : NULL;
	const unsigned w = (unsigned)sourceSize.width, h = (unsigned)sourceSize.height, d = (unsigned)sourceSize.depth;
	const unsigned x = (unsigned)destinationOrigin.x, y = (unsigned)destinationOrigin.y, level = (unsigned)destinationLevel;
	unsigned first;
	const int plane = hm_plane_of(destinationTexture, options);
	int failed;

	if (from == NULL) {
		arcturus_engine_cb_refuse(cb, "a buffer-to-texture copy named a buffer that is not this device's");
		return;
	}
	if (to == NULL) {
		return;
	}
	hm_shadow_target(destinationTexture, (id<MTLCommandBuffer>)_commandBuffer);
	if (!hm_place(to, destinationSlice, destinationOrigin.z, sourceSize.depth, &first)) {
		hm_refuse_copy(cb, "a buffer-to-texture copy", sourceSize, destinationSlice, destinationOrigin.z,
			       "a depth and a z are a 3D texture's, a slice any other's");
		return;
	}
	if (plane >= 0) {
		failed = arcturus_engine_cb_copy_plane_in(cb, from, sourceOffset, sourceBytesPerRow, to, (unsigned)plane, level, x, y, first, w, h);
	} else if (!hm_is_pvrtc(to)) {
		failed = arcturus_engine_cb_copy_rows_in(cb, from, sourceOffset, sourceBytesPerRow, sourceBytesPerImage, to, level, x, y, first, w, h, d);
	} else {
		/* PVRTC: this GPU does not sample it, its texture holds RGBA8, and the processor decodes the blocks out of the
		 * buffer's memory -- when the copy is encoded, not when it runs: what an engine wrote into its staging buffer
		 * before encoding the upload, as engines do. (The offset and the stride are the caller's: what the copy reads is
		 * checked against the buffer before it is read.) */
		const BOOL sliced = arcturus_engine_texture_slices(to) > 1;
		const uint8_t *base = arcturus_engine_buffer_contents(from);

		if (base == NULL) {
			hm_refuse_copy(cb, "a buffer-to-texture copy", sourceSize, destinationSlice, destinationOrigin.z, "the buffer is mapped nowhere");
			return;
		}
		failed = arcturus_engine_buffer_holds_region(from, sourceOffset, to, w, h, sliced ? 1 : 0, sourceBytesPerRow, sourceBytesPerImage);
		if (failed == 0) {
			failed = sliced ? arcturus_engine_texture_replace_3d(to, level, x, y, first, w, h, 1, base + sourceOffset, sourceBytesPerRow,
									  sourceBytesPerImage) :
					  arcturus_engine_texture_replace_level(to, level, x, y, w, h, base + sourceOffset, sourceBytesPerRow);
		}
	}
	if (failed != 0) {
		hm_refuse_copy(cb, "a buffer-to-texture copy", sourceSize, destinationSlice, destinationOrigin.z, arcturus_engine_error());
	}
}

- (void)copyFromTexture:(id)sourceTexture sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel
	   sourceOrigin:(MTLOrigin)sourceOrigin sourceSize:(MTLSize)sourceSize toBuffer:(id)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
    destinationBytesPerImage:(NSUInteger)destinationBytesPerImage options:(MTLBlitOption)options
{
	arcturus_engine_cb *cb = [_commandBuffer darwinCommandBuffer];

	if (!hm_blit_options(cb, options)) {
		return;
	}
	arcturus_engine_texture *from = hm_blit_texture(cb, sourceTexture, "source");
	arcturus_engine_buffer *to = from != NULL ? hm_buffer_of(self, destinationBuffer, "destination") : NULL;
	const int plane = hm_plane_of(sourceTexture, options);
	unsigned first;

	if (from == NULL) {
		return;
	}
	if (to == NULL) {
		arcturus_engine_cb_refuse(cb, "a texture-to-buffer copy named a buffer that is not this device's");
		return;
	}
	if (!hm_place(from, sourceSlice, sourceOrigin.z, sourceSize.depth, &first)) {
		hm_refuse_copy(cb, "a texture-to-buffer copy", sourceSize, sourceSlice, sourceOrigin.z,
			       "a depth and a z are a 3D texture's, a slice any other's");
		return;
	}
	/* (what lies between the rows in the destination is the caller's and is not written) */
	const unsigned level = (unsigned)sourceLevel, x = (unsigned)sourceOrigin.x, y = (unsigned)sourceOrigin.y;
	const unsigned w = (unsigned)sourceSize.width, h = (unsigned)sourceSize.height, d = (unsigned)sourceSize.depth;
	int failed;

	if (plane >= 0) {
		failed = arcturus_engine_cb_copy_plane_out(cb, to, destinationOffset, destinationBytesPerRow, from, (unsigned)plane, level, x, y, first, w, h);
	} else {
		failed = arcturus_engine_cb_copy_rows_out(cb, to, destinationOffset, destinationBytesPerRow, destinationBytesPerImage, from, level, x, y,
							  first, w, h, d);
	}
	if (failed != 0) {
		hm_refuse_copy(cb, "a texture-to-buffer copy", sourceSize, sourceSlice, sourceOrigin.z, arcturus_engine_error());
	}
}

- (void)copyFromTexture:(id)sourceTexture sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel
	   sourceOrigin:(MTLOrigin)sourceOrigin sourceSize:(MTLSize)sourceSize toBuffer:(id)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
    destinationBytesPerImage:(NSUInteger)destinationBytesPerImage
{
	[self copyFromTexture:sourceTexture sourceSlice:sourceSlice sourceLevel:sourceLevel sourceOrigin:sourceOrigin sourceSize:sourceSize
		     toBuffer:destinationBuffer destinationOffset:destinationOffset destinationBytesPerRow:destinationBytesPerRow
     destinationBytesPerImage:destinationBytesPerImage options:MTLBlitOptionNone];
}

/* indirect command buffers: every one of those selectors is declared by <MTLBlitCommandEncoder>, so each is refused
 * through -forwardInvocation: with its name and its caller */

/* the base class retains the command buffer in its initialiser and releases it only here; its -dealloc aborts on an
 * encoder released without this */
- (void)endEncoding
{
	[super endEncoding];
}

@end

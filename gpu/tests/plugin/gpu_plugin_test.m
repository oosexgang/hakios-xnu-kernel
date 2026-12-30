/*
 * The Metal plug-in (metal/plugin/, as the phone's image has it) on this Mac: the same files built for macOS, its device
 * made by hand the way Metal makes it (-initWithAcceleratorPort:), and what a program does with buffers, textures, blits and
 * passes checked on what it leaves in memory. gpu-plugin-test.sh builds it and runs it twice, over the engine's fake GPU
 * and over the processor's device.
 *
 * What this shows and what it does not. Metal's private classes on a Mac are not iOS 16.5's (the plug-in's own are
 * subclasses of _MTLDevice, _MTLCommandBuffer and theirs, which both systems have), so this checks the plug-in's logic, not
 * that the phone's Metal is content with it. No shader is compiled unless the engine was built with Mesa's compiler.
 *
 * Copyright 2026 the Darwin / XNU authors
 *
 * SPDX-License-Identifier: MIT
 */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "gpu/gpu.h"

static int failures;

static void
check(const char *what, BOOL ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	failures += !ok;
}

/* one command buffer, recorded by WORK and run to its end; its status */
static MTLCommandBufferStatus
run(id<MTLCommandQueue> queue, void (^work)(id<MTLCommandBuffer>))
{
	@autoreleasepool {
		id<MTLCommandBuffer> cb = [queue commandBuffer];

		work(cb);
		[cb commit];
		[cb waitUntilCompleted];
		if ([cb error] != nil) {
			printf("     (%s)\n", [[[cb error] localizedDescription] UTF8String]);
		}
		return [cb status];
	}
}

static MTLCommandBufferStatus
blit(id<MTLCommandQueue> queue, void (^work)(id<MTLBlitCommandEncoder>))
{
	return run(queue, ^(id<MTLCommandBuffer> cb) {
		id<MTLBlitCommandEncoder> encoder = [cb blitCommandEncoder];

		work(encoder);
		[encoder endEncoding];
	});
}

static void
fill(id<MTLBuffer> buffer, uint32_t salt)
{
	uint8_t *p = [buffer contents];

	for (NSUInteger i = 0; i < [buffer length]; i++) {
		p[i] = (uint8_t)(1 + (i * 7 + i / 251 + salt) % 200);   /* never 0, which a new texture holds, nor 0xee */
	}
}

static id<MTLTexture>
texture(id<MTLDevice> device, MTLTextureType type, MTLPixelFormat format, NSUInteger side, NSUInteger depth, NSUInteger layers, NSUInteger levels,
	MTLTextureUsage usage)
{
	MTLTextureDescriptor *d = [[MTLTextureDescriptor new] autorelease];

	d.textureType = type;
	d.pixelFormat = format;
	d.width = d.height = side;
	d.depth = depth;
	d.arrayLength = layers;
	d.mipmapLevelCount = levels;
	d.usage = usage;
	d.storageMode = MTLStorageModeShared;
	return [device newTextureWithDescriptor:d];
}

static void
devices(id<MTLDevice> device)
{
	const MTLSize most = [device maxThreadsPerThreadgroup];

	check("the device conforms to MTLDevice, and has a name", [(id)device conformsToProtocol:@protocol(MTLDevice)] && [[device name] length] != 0);
	check("it shares the system's memory", [device hasUnifiedMemory]);
	check("what CoreImage asks of a device's limits is answered (no memory of its own, the system's shared)",
	    ((uint64_t (*)(id, SEL))objc_msgSend)((id)device, sel_registerName("sharedMemorySize")) == [[NSProcessInfo processInfo] physicalMemory] &&
	    ((uint64_t (*)(id, SEL))objc_msgSend)((id)device, sel_registerName("dedicatedMemorySize")) == 0);
	check("maxThreadsPerThreadgroup is 1024 a side", most.width == 1024 && most.height == 1024 && most.depth == 1024);
}

static void
buffers(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
	id<MTLBuffer> b = [device newBufferWithLength:10000 options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
	const char text[] = "copied, not kept";
	id<MTLBuffer> c = [device newBufferWithBytes:text length:sizeof(text) options:0];
	__block int handled = 0;

	check("newBufferWithLength: of that length, zeroed, a MTLBuffer", b != nil && [b length] == 10000 && ((uint8_t *)[b contents])[9999] == 0 &&
	    [(id)b conformsToProtocol:@protocol(MTLBuffer)]);
	check("its options: shared storage, write-combined", [b storageMode] == MTLStorageModeShared &&
	    [b cpuCacheMode] == MTLCPUCacheModeWriteCombined && [b allocatedSize] >= 10000 && [b device] == device);
	[b setLabel:@"a buffer"];
	check("a label is kept", [[b label] isEqualToString:@"a buffer"]);
	check("newBufferWithBytes: a copy", c != nil && [c contents] != text && memcmp([c contents], text, sizeof(text)) == 0);
	[c release];
	c = [device newBufferWithLength:10000 options:0];
	fill(b, 0);
	check("a copy and a fill, at bytes that are no whole words, and a handler", run(queue, ^(id<MTLCommandBuffer> cb) {
		id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];

		[e copyFromBuffer:b sourceOffset:41 toBuffer:c destinationOffset:3 size:5001];
		[e fillBuffer:c range:NSMakeRange(7001, 999) value:0xa5];
		[e endEncoding];
		[cb addCompletedHandler:^(id<MTLCommandBuffer> done) { handled = [done status] == MTLCommandBufferStatusCompleted ? 1 : -1; }];
	}) == MTLCommandBufferStatusCompleted && handled == 1);
	const uint8_t *from = [b contents], *to = [c contents];
	check("... the bytes are there and the ones beside them are not touched", memcmp(to + 3, from + 41, 5001) == 0 && to[2] == 0 && to[5004] == 0 &&
	    to[7000] == 0 && to[7001] == 0xa5 && to[7999] == 0xa5 && to[8000] == 0);
	void (^past)(id<MTLBlitCommandEncoder>) = ^(id<MTLBlitCommandEncoder> e) {
		[e copyFromBuffer:b sourceOffset:9999 toBuffer:c destinationOffset:0 size:2];
		[e fillBuffer:c range:NSMakeRange(9000, 1) value:0x5a];
	};
	memset([c contents], 0x77, 2);
	check("a copy past a buffer's end is left out, and what follows it done", blit(queue, past) == MTLCommandBufferStatusCompleted &&
	    to[0] == 0x77 && to[1] == 0x77 && to[9000] == 0x5a);
	setenv("GPU_STRICT", "1", 1);
	check("... and where the device is strict it ends its command buffer in error", blit(queue, past) == MTLCommandBufferStatusError);
	unsetenv("GPU_STRICT");
	[b release];
	[c release];
}

/* a picture from a buffer into a texture, into another of its kind, and out into a second buffer */
static void
pictures(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
	static const struct {
		const char *what;
		MTLTextureType type;
		MTLPixelFormat format;
		NSUInteger side, depth, layers, levels, level, slice, z, w, h, d, row, rows, bytesPerRow, bytesPerImage;
	} cases[] = {
		{"a 2D texture", MTLTextureType2D, MTLPixelFormatRGBA8Unorm, 64, 1, 1, 1, 0, 0, 0, 64, 64, 1, 256, 64, 256, 0},
		{"a level, packed rows", MTLTextureType2D, MTLPixelFormatBGRA8Unorm, 64, 1, 1, 7, 2, 0, 0, 13, 16, 1, 52, 16, 52, 0},
		{"an array's layer", MTLTextureType2DArray, MTLPixelFormatRGBA16Float, 32, 1, 5, 2, 1, 3, 0, 16, 16, 1, 128, 16, 128, 0},
		{"a cube's face", MTLTextureTypeCube, MTLPixelFormatRGBA8Unorm, 32, 1, 1, 1, 0, 4, 0, 32, 32, 1, 128, 32, 132, 0},
		{"a 3D texture's planes", MTLTextureType3D, MTLPixelFormatR8Unorm, 32, 9, 1, 1, 0, 0, 2, 32, 32, 6, 32, 32, 40, 1300},
		{"blocks of ASTC", MTLTextureType2D, MTLPixelFormatASTC_4x4_LDR, 64, 1, 1, 1, 0, 0, 0, 64, 64, 1, 256, 16, 272, 0},
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		const typeof(cases[0]) c = cases[i];
		const NSUInteger offset = 16, length = offset + (c.d - 1) * c.bytesPerImage + (c.rows - 1) * c.bytesPerRow + c.row;
		id<MTLTexture> a = texture(device, c.type, c.format, c.side, c.depth, c.layers, c.levels, MTLTextureUsageShaderRead);
		id<MTLTexture> b = texture(device, c.type, c.format, c.side, c.depth, c.layers, c.levels, MTLTextureUsageShaderRead);
		id<MTLBuffer> source = [device newBufferWithLength:length options:0], staging = [device newBufferWithLength:length options:0];
		id<MTLBuffer> out = [device newBufferWithLength:length options:0];
		const MTLSize size = MTLSizeMake(c.w, c.h, c.d);
		const MTLOrigin at = MTLOriginMake(0, 0, c.z);
		char label[160];

		snprintf(label, sizeof(label), "%s: made", c.what);
		check(label, a != nil && b != nil && [a textureType] == c.type && [a pixelFormat] == c.format && [a mipmapLevelCount] == c.levels);
		fill(source, (uint32_t)i);
		memset([out contents], 0xee, length);
		/* the staging buffer is filled by the GPU first: what it holds as this is recorded is not what is to be copied */
		const MTLCommandBufferStatus status = blit(queue, ^(id<MTLBlitCommandEncoder> e) {
			[e copyFromBuffer:source sourceOffset:0 toBuffer:staging destinationOffset:0 size:length];
			[e copyFromBuffer:staging sourceOffset:offset sourceBytesPerRow:c.bytesPerRow sourceBytesPerImage:c.bytesPerImage sourceSize:size
				toTexture:a destinationSlice:c.slice destinationLevel:c.level destinationOrigin:at];
			[e copyFromTexture:a sourceSlice:c.slice sourceLevel:c.level sourceOrigin:at sourceSize:size toTexture:b destinationSlice:c.slice
			  destinationLevel:c.level destinationOrigin:at];
			[e copyFromTexture:b sourceSlice:c.slice sourceLevel:c.level sourceOrigin:at sourceSize:size toBuffer:out destinationOffset:offset
			  destinationBytesPerRow:c.bytesPerRow destinationBytesPerImage:c.bytesPerImage];
		});
		const uint8_t *in = [source contents], *got = [out contents];
		NSUInteger wrong = 0;

		for (NSUInteger n = 0; n < length; n++) {
			const NSUInteger p = n - offset, z = c.d > 1 ? p / c.bytesPerImage : 0, q = p - z * c.bytesPerImage;
			const BOOL inside = n >= offset && z < c.d && q / c.bytesPerRow < c.rows && q % c.bytesPerRow < c.row;

			wrong += got[n] != (inside ? in[n] : 0xee);
		}
		snprintf(label, sizeof(label), "%s: in, into another and out again, the bytes between the rows left alone", c.what);
		check(label, status == MTLCommandBufferStatusCompleted && wrong == 0);
		[a release];
		[b release];
		[source release];
		[staging release];
		[out release];
	}
}

/* what a program writes and reads itself, whole textures copied, mip chains */
static void
slices(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
	id<MTLTexture> a = texture(device, MTLTextureType2DArray, MTLPixelFormatRGBA8Unorm, 8, 1, 3, 2, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
	id<MTLTexture> b = texture(device, MTLTextureType2DArray, MTLPixelFormatRGBA8Unorm, 8, 1, 3, 2, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
	uint32_t whole[64], half[16];
	BOOL same = YES;

	for (NSUInteger s = 0; s < 3; s++) {
		for (NSUInteger i = 0; i < 64; i++) {
			whole[i] = 0x01010101u * (uint32_t)(0x20 * (s + 1));
		}
		[a replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:s withBytes:whole bytesPerRow:32 bytesPerImage:256];
	}
	check("a mip chain and a whole array copied", blit(queue, ^(id<MTLBlitCommandEncoder> e) {
		[e generateMipmapsForTexture:a];
		[e copyFromTexture:a toTexture:b];
	}) == MTLCommandBufferStatusCompleted);
	for (NSUInteger s = 0; s < 3; s++) {
		memset(half, 0, sizeof(half));
		[b getBytes:whole bytesPerRow:32 bytesPerImage:256 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:s];
		[b getBytes:half bytesPerRow:16 bytesPerImage:64 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:1 slice:s];
		same = same && whole[63] == 0x01010101u * (uint32_t)(0x20 * (s + 1)) && half[0] == whole[63] && half[15] == whole[63];
	}
	check("... every layer and level of it", same);
	/* (the plug-in's rule for a frame: what is wrong in it is said and left out, the rest runs. metal_strict=1 is the other) */
	check("a copy from a slice past the last is left out, the rest of its command buffer runs", blit(queue, ^(id<MTLBlitCommandEncoder> e) {
		[e copyFromTexture:a sourceSlice:3 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1) toTexture:b
		  destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
	}) == MTLCommandBufferStatusCompleted);
	[b getBytes:whole bytesPerRow:32 bytesPerImage:256 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:0];
	check("... and what it would have written is as it was", whole[0] == 0x20202020u);

	/* a pass that draws nothing clears what it names, that layer and level alone */
	check("a pass that only clears", run(queue, ^(id<MTLCommandBuffer> cb) {
		MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];

		pass.colorAttachments[0].texture = b;
		pass.colorAttachments[0].slice = 1;
		pass.colorAttachments[0].loadAction = MTLLoadActionClear;
		pass.colorAttachments[0].storeAction = MTLStoreActionStore;
		pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
		[[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
	}) == MTLCommandBufferStatusCompleted);
	uint32_t corner[3];
	for (NSUInteger s = 0; s < 3; s++) {
		[b getBytes:&corner[s] bytesPerRow:32 bytesPerImage:256 fromRegion:MTLRegionMake2D(7, 7, 1, 1) mipmapLevel:0 slice:s];
	}
	check("... its layer, red, and not the two beside it", corner[0] == 0x20202020u && corner[1] == 0xff0000ffu && corner[2] == 0x60606060u);

	id<MTLTexture> layer = [b newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(2, 1)];
	uint32_t seen = 0;
	[layer getBytes:&seen bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
	check("a view of one layer reads that layer, and keeps its texture", layer != nil && seen == 0x60606060u && [layer parentTexture] == b);
	[layer release];
	[a release];
	[b release];
}

/* what a pass resolves: colour, by a pass and by a parallel one; depth not, which must not cost the pass its colour */
static void
resolves(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
	d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
	id<MTLTexture> flat = [device newTextureWithDescriptor:d];
	d.usage = MTLTextureUsageRenderTarget;
	d.storageMode = MTLStorageModePrivate;
	d.textureType = MTLTextureType2DMultisample;
	d.sampleCount = 4;
	id<MTLTexture> samples = [device newTextureWithDescriptor:d];
	d.pixelFormat = MTLPixelFormatDepth32Float;
	id<MTLTexture> depth = [device newTextureWithDescriptor:d];
	d.textureType = MTLTextureType2D;
	d.sampleCount = 1;
	id<MTLTexture> flatDepth = [device newTextureWithDescriptor:d];
	const char *strict = getenv("GPU_STRICT");
	char kept[8] = "";

	check("4x colour and depth, and the textures they resolve into", flat != nil && samples != nil && depth != nil && flatDepth != nil);
	if (strict != NULL) {
		strlcpy(kept, strict, sizeof(kept));
	}
	for (int parallel = 0; parallel < 2; parallel++) {
		for (int asked = 0; asked < 2; asked++) {
			const uint32_t want = parallel ? 0xff00ff00u : 0xff0000ffu;     /* green, red */
			uint32_t zero[256] = { 0 }, seen = 0;

			setenv("GPU_STRICT", asked ? "1" : "0", 1);
			[flat replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:zero bytesPerRow:64];
			const MTLCommandBufferStatus ended = run(queue, ^(id<MTLCommandBuffer> cb) {
				MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];

				pass.colorAttachments[0].texture = samples;
				pass.colorAttachments[0].resolveTexture = flat;
				pass.colorAttachments[0].loadAction = MTLLoadActionClear;
				pass.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
				pass.colorAttachments[0].clearColor = parallel ? MTLClearColorMake(0, 1, 0, 1) : MTLClearColorMake(1, 0, 0, 1);
				pass.depthAttachment.texture = depth;
				pass.depthAttachment.resolveTexture = flatDepth;
				pass.depthAttachment.loadAction = MTLLoadActionClear;
				pass.depthAttachment.storeAction = MTLStoreActionMultisampleResolve;
				if (parallel) {
					id<MTLParallelRenderCommandEncoder> p = [cb parallelRenderCommandEncoderWithDescriptor:pass];
					id<MTLRenderCommandEncoder> one = [p renderCommandEncoder], two = [p renderCommandEncoder];
					[two endEncoding];
					[one endEncoding];
					[p endEncoding];
				} else {
					[[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
				}
			});
			[flat getBytes:&seen bytesPerRow:64 fromRegion:MTLRegionMake2D(15, 15, 1, 1) mipmapLevel:0];
			if (asked == 0) {
				check(parallel ? "a parallel pass with a depth resolve is drawn, and its colour resolved" :
				    "a pass with a depth resolve is drawn, and its colour resolved", ended == MTLCommandBufferStatusCompleted && seen == want);
			} else if (parallel == 0) {
				/* (the depth is resolved by a shader of the engine's own) */
				check("... and, with no compiler, is an error where refusals are to be",
				    ended == (gpu_has_compiler() ? MTLCommandBufferStatusCompleted : MTLCommandBufferStatusError));
			}
		}
	}
	if (strict != NULL) {
		setenv("GPU_STRICT", kept, 1);
	} else {
		unsetenv("GPU_STRICT");
	}
	[flat release];
	[samples release];
	[depth release];
	[flatDepth release];
}

/* says that what it is attached to has gone */
static int let_go;
@interface LetGo : NSObject
@end
@implementation LetGo
- (void)dealloc
{
	let_go++;
	[super dealloc];
}
@end

/* a program lets go of everything of a pass as soon as it has the encoder: a second colour, the depth and the stencil in one
 * texture, the buffer of visibility results. They are there until the pass is over, by itself and in a parallel one */
static void
attachments_stay(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
	static char key;

	for (int parallel = 0; parallel < 2; parallel++) {
		__block int early = -1;

		let_go = 0;
		const MTLCommandBufferStatus ended = run(queue, ^(id<MTLCommandBuffer> cb) {
			id encoder;

			@autoreleasepool {
				MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
				d.usage = MTLTextureUsageRenderTarget;
				id<MTLTexture> first = [device newTextureWithDescriptor:d], second = [device newTextureWithDescriptor:d];
				d.pixelFormat = MTLPixelFormatDepth32Float_Stencil8;
				d.storageMode = MTLStorageModePrivate;
				id<MTLTexture> depth = [device newTextureWithDescriptor:d];
				id<MTLBuffer> seen = [device newBufferWithLength:64 options:0];
				MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];

				pass.colorAttachments[0].texture = first;
				pass.colorAttachments[1].texture = second;
				pass.depthAttachment.texture = pass.stencilAttachment.texture = depth;
				pass.visibilityResultBuffer = seen;
				encoder = [(parallel ? (id)[cb parallelRenderCommandEncoderWithDescriptor:pass] : (id)[cb renderCommandEncoderWithDescriptor:pass]) retain];
				for (id object in @[ first, second, depth, seen ]) {
					LetGo *last = [[LetGo alloc] init];

					objc_setAssociatedObject(object, &key, last, OBJC_ASSOCIATION_RETAIN);
					[last release];
					[object release];
				}
				/* (empty again: a descriptor may be used for the next pass) */
				pass.colorAttachments[0].texture = pass.colorAttachments[1].texture = nil;
				pass.depthAttachment.texture = pass.stencilAttachment.texture = nil;
				pass.visibilityResultBuffer = nil;
			}
			early = let_go;
			[encoder endEncoding];
			[encoder release];
		});
		check(parallel ? "... and a parallel pass" : "a pass keeps its attachments and its visibility buffer until it ends",
		    early == 0 && ended == MTLCommandBufferStatusCompleted);
		check("... and no longer", let_go == 4);
	}
}

/* the texel at X, Y of a level and a layer or plane of T */
static uint32_t
texel(id<MTLTexture> t, NSUInteger level, NSUInteger slice, NSUInteger x, NSUInteger y)
{
	const BOOL deep = [t textureType] == MTLTextureType3D;
	uint32_t seen = 0;

	[t getBytes:&seen bytesPerRow:256 bytesPerImage:256 fromRegion:MTLRegionMake3D(x, y, deep ? slice : 0, 1, 1, 1) mipmapLevel:level slice:deep ? 0 : slice];
	return seen;
}

/* a pass into a corner of its samples, resolved into a level and a slice: loaded with nothing drawn, and cleared */
static void
resolves_into_parts(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
	id<MTLTexture> samples, into[3];
	static const char *const names[3] = {"layer", "plane", "mip level"};

	d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
	d.textureType = MTLTextureType2DArray;
	d.arrayLength = 3;
	into[0] = [device newTextureWithDescriptor:d];
	d.textureType = MTLTextureType3D;
	d.arrayLength = 1;
	d.depth = 3;
	into[1] = [device newTextureWithDescriptor:d];
	d.textureType = MTLTextureType2D;
	d.depth = 1;
	d.width = d.height = 32;
	d.mipmapLevelCount = 2;
	into[2] = [device newTextureWithDescriptor:d];
	d.width = d.height = 16;
	d.mipmapLevelCount = 1;
	d.usage = MTLTextureUsageRenderTarget;
	d.storageMode = MTLStorageModePrivate;
	d.textureType = MTLTextureType2DMultisample;
	d.sampleCount = 4;
	samples = [device newTextureWithDescriptor:d];
	for (int way = 0; way < 6; way++) {
		const int k = way % 3, parallel = way / 3;
		const NSUInteger level = k == 2, slice = k == 2 ? 0 : 2;
		id<MTLTexture> to = into[k];
		__block int step;
		uint32_t zero[1024] = { 0 };
		char what[128];
		MTLCommandBufferStatus (^pass)(void) = ^{
			return run(queue, ^(id<MTLCommandBuffer> cb) {
				MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
				MTLRenderPassColorAttachmentDescriptor *c = p.colorAttachments[0];

				c.texture = samples;
				c.loadAction = step == 1 ? MTLLoadActionLoad : MTLLoadActionClear;
				c.clearColor = step == 0 ? MTLClearColorMake(1, 0, 0, 1) : MTLClearColorMake(0, 1, 0, 1);
				c.storeAction = MTLStoreActionStore;
				if (step > 0) {
					c.storeAction = MTLStoreActionStoreAndMultisampleResolve;
					c.resolveTexture = to;
					c.resolveLevel = level;
					if (k == 1) c.resolveDepthPlane = slice;
					else c.resolveSlice = slice;
					p.renderTargetWidth = 8;
					p.renderTargetHeight = 4;
					p.defaultRasterSampleCount = 4;
				}
				id<MTLCommandEncoder> e = parallel ? (id)[cb parallelRenderCommandEncoderWithDescriptor:p] : (id)[cb renderCommandEncoderWithDescriptor:p];
				[e endEncoding];
			});
		};

		[to replaceRegion:MTLRegionMake3D(0, 0, k == 1 ? slice : 0, 16, 16, 1) mipmapLevel:level slice:k == 0 ? slice : 0 withBytes:zero bytesPerRow:64 bytesPerImage:1024];
		[to replaceRegion:MTLRegionMake3D(0, 0, 0, 16, 16, 1) mipmapLevel:0 slice:0 withBytes:zero bytesPerRow:64 bytesPerImage:1024];
		step = 0;
		BOOL ended = pass() == MTLCommandBufferStatusCompleted;
		step = 1;
		ended = pass() == MTLCommandBufferStatusCompleted && ended;
		snprintf(what, sizeof(what), "a corner of loaded samples is resolved into a %s%s", names[k], parallel ? ", by a parallel pass" : "");
		check(what, ended && texel(to, level, slice, 0, 0) == 0xff0000ffu && texel(to, level, slice, 7, 3) == 0xff0000ffu &&
		    texel(to, level, slice, 8, 0) == 0 && texel(to, level, slice, 0, 4) == 0 && texel(to, 0, 0, 0, 0) == 0);
		step = 2;
		ended = pass() == MTLCommandBufferStatusCompleted;
		check("... and the whole of them, where it only clears", ended && texel(to, level, slice, 0, 0) == 0xff00ff00u &&
		    texel(to, level, slice, 15, 15) == 0xff00ff00u && texel(to, 0, 0, 0, 0) == 0);
	}
	for (int i = 0; i < 3; i++) [into[i] release];
	[samples release];
}

/* views, and textures over a surface */
static void
views(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
	const MTLTextureUsage usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
	id<MTLTexture> array = texture(device, MTLTextureType2DArray, MTLPixelFormatRGBA8Unorm, 8, 1, 3, 2, usage);
	id<MTLTexture> cube = texture(device, MTLTextureTypeCube, MTLPixelFormatRGBA8Unorm, 8, 1, 1, 1, usage);
	id<MTLTexture> srgb = [array newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];
	id<MTLTexture> faces = [cube newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];

	check("a view in another format has every layer and level of an array", srgb != nil && [srgb arrayLength] == 3 && [srgb mipmapLevelCount] == 2 &&
	    [srgb pixelFormat] == MTLPixelFormatRGBA8Unorm_sRGB && [srgb parentTexture] == array);
	check("... and every face of a cube", faces != nil && [faces textureType] == MTLTextureTypeCube);

	const MTLTextureSwizzleChannels bgr1 = { MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleOne };
	id<MTLTexture> turned = [array newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2DArray levels:NSMakeRange(0, 2)
							     slices:NSMakeRange(0, 3) swizzle:bgr1];
	id<MTLTexture> layer = [turned newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(1, 1)
							      slices:NSMakeRange(2, 1)];
	check("a view of a swizzled view is swizzled as it is", layer != nil && [layer swizzle].red == MTLTextureSwizzleBlue &&
	    [layer swizzle].alpha == MTLTextureSwizzleOne);
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
	d.swizzle = bgr1;
	id<MTLTexture> made = [device newTextureWithDescriptor:d];
	check("a texture is made with the swizzle its descriptor has", made != nil && [made swizzle].red == MTLTextureSwizzleBlue);

	d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth16Unorm width:8 height:8 mipmapped:NO];
	d.usage = usage;
	d.storageMode = MTLStorageModePrivate;
	id<MTLTexture> depth = [device newTextureWithDescriptor:d], depthView = [depth newTextureViewWithPixelFormat:MTLPixelFormatDepth16Unorm];
	check("a view of a Depth16Unorm texture is one", [depth pixelFormat] == MTLPixelFormatDepth16Unorm && [depthView pixelFormat] == MTLPixelFormatDepth16Unorm);

	/* a surface whose rows the GPU cannot take where they lie, drawn into through a copy, and through a view of the copy */
	NSDictionary *shape = @{ (id)kIOSurfaceWidth: @20, (id)kIOSurfaceHeight: @8, (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @80,
		(id)kIOSurfacePixelFormat: @((uint32_t)'BGRA') };
	IOSurfaceRef surface = IOSurfaceCreate((CFDictionaryRef)shape);
	d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:20 height:8 mipmapped:NO];
	d.usage = usage;
	id<MTLTexture> over = [device newTextureWithDescriptor:d iosurface:surface plane:0];
	id<MTLTexture> through = [over newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
	for (id<MTLTexture> t in @[ over, through ]) {
		const double green = t == over ? 1 : 0;
		const MTLCommandBufferStatus status = run(queue, ^(id<MTLCommandBuffer> cb) {
			MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];

			pass.colorAttachments[0].texture = t;
			pass.colorAttachments[0].loadAction = MTLLoadActionClear;
			pass.colorAttachments[0].storeAction = MTLStoreActionStore;
			pass.colorAttachments[0].clearColor = MTLClearColorMake(1, green, 0, 1);
			[[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
		});
		IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
		const uint32_t last = ((const uint32_t *)((const uint8_t *)IOSurfaceGetBaseAddress(surface) + 7 * IOSurfaceGetBytesPerRow(surface)))[19];
		IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
		check(t == over ? "a surface of rows 80 bytes apart is drawn into" : "... and through a view of its texture",
		    status == MTLCommandBufferStatusCompleted && last == (t == over ? 0xffffff00u : 0xffff0000u));
	}
	/* its bytes, by the processor and by a blit: the surface's as they are now, and into the surface */
	const uint32_t black = 0xff000000u, white = 0xffffffffu;
	uint32_t *pixels, seen = 0;
	id<MTLBuffer> out = [device newBufferWithLength:4 options:0];
	id<MTLBuffer> in = [device newBufferWithBytes:&white length:4 options:0];

	IOSurfaceLock(surface, 0, NULL);
	pixels = IOSurfaceGetBaseAddress(surface);
	pixels[1] = 0x12345678u;
	IOSurfaceUnlock(surface, 0, NULL);
	[over getBytes:&seen bytesPerRow:80 fromRegion:MTLRegionMake2D(1, 0, 1, 1) mipmapLevel:0];
	check("getBytes of a surface read through a copy: what the surface holds now", seen == 0x12345678u);
	[over replaceRegion:MTLRegionMake2D(2, 0, 1, 1) mipmapLevel:0 withBytes:&black bytesPerRow:80];
	IOSurfaceLock(surface, 0, NULL);
	const uint32_t replaced = pixels[2];
	pixels[1] = 0x87654321u;
	IOSurfaceUnlock(surface, 0, NULL);
	check("replaceRegion of it: into the surface", replaced == black);
	blit(queue, ^(id<MTLBlitCommandEncoder> e) {
		[e copyFromTexture:over sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(1, 0, 0) sourceSize:MTLSizeMake(1, 1, 1) toBuffer:out
		  destinationOffset:0 destinationBytesPerRow:4 destinationBytesPerImage:4];
		[e copyFromBuffer:in sourceOffset:0 sourceBytesPerRow:4 sourceBytesPerImage:4 sourceSize:MTLSizeMake(1, 1, 1) toTexture:over destinationSlice:0
		 destinationLevel:0 destinationOrigin:MTLOriginMake(3, 0, 0)];
	});
	IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
	check("a blit out of it and one into it: the same", *(uint32_t *)[out contents] == 0x87654321u && pixels[3] == white && pixels[1] == 0x87654321u);
	IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
	[out release];
	[in release];

	d.width = 24;
	check("a texture wider than its surface is refused", [device newTextureWithDescriptor:d iosurface:surface plane:0] == nil);
	d.width = 20;
	d.height = 9;
	check("... and one higher", [device newTextureWithDescriptor:d iosurface:surface plane:0] == nil);
	NSArray *planes = @[ @{ (id)kIOSurfacePlaneWidth: @32, (id)kIOSurfacePlaneHeight: @16, (id)kIOSurfacePlaneBytesPerElement: @1, (id)kIOSurfacePlaneBytesPerRow: @64,
				(id)kIOSurfacePlaneOffset: @0, (id)kIOSurfacePlaneSize: @1024 },
			     @{ (id)kIOSurfacePlaneWidth: @16, (id)kIOSurfacePlaneHeight: @8, (id)kIOSurfacePlaneBytesPerElement: @2, (id)kIOSurfacePlaneBytesPerRow: @64,
				(id)kIOSurfacePlaneOffset: @1024, (id)kIOSurfacePlaneSize: @512 } ];
	IOSurfaceRef video = IOSurfaceCreate((CFDictionaryRef)@{ (id)kIOSurfaceWidth: @32, (id)kIOSurfaceHeight: @16, (id)kIOSurfacePixelFormat: @((uint32_t)'420f'),
		(id)kIOSurfacePlaneInfo: planes, (id)kIOSurfaceAllocSize: @1536 });
	d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)500 width:32 height:16 mipmapped:NO];
	id<MTLTexture> picture = [device newTextureWithDescriptor:d iosurface:video plane:0];
	d.height = 64;
	check("a video frame is a texture of its size, and not of a larger one", picture != nil &&
	    [device newTextureWithDescriptor:d iosurface:video plane:0] == nil);

	for (id object in @[ array, cube, srgb, faces, turned, layer, made, depth, depthView, over, through, picture ]) {
		[object release];
	}
	CFRelease(surface);
	CFRelease(video);
}

/* the level range a sampler is bound with in place of its own, which the encoders ask the sampler for */
@interface NSObject (GpuSamplers)
- (id)darwinClampedFrom:(float)from to:(float)to;
@end

static void
samplers(id<MTLDevice> device)
{
	MTLSamplerDescriptor *d = [[MTLSamplerDescriptor new] autorelease];

	d.mipFilter = MTLSamplerMipFilterLinear;
	d.lodMinClamp = 1;
	d.lodMaxClamp = 4;
	id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:d];
	d.lodMaxClamp = 100;                    /* (the sampler is what it was made as) */
	id narrow = [(id)sampler darwinClampedFrom:2 to:3];
	check("a sampler bound with the range it has is itself", [(id)sampler darwinClampedFrom:1 to:4] == sampler);
	check("... with another, one of that range, and the same one again", narrow != nil && narrow != sampler &&
	    [(id)sampler darwinClampedFrom:2 to:3] == narrow && [(id)sampler darwinClampedFrom:2 to:4] != narrow);
	[sampler release];
}

unsigned hm_gmem_off(void);

/*
 * No refinement of tiled rendering is off unless it is asked for, in the window server as in any program: 128 was, there, and
 * with it the barrier before a tile's framebuffer fetch (render_pass.m, hm_gmem_off). Read once a process: called first.
 */
static void
tiles_as_they_should_be(void)
{
	char *own = strdup(getprogname());

	setprogname("backboardd");
	check("the window server draws in tiles with the barrier before a fetch", hm_gmem_off() == 0);
	setprogname(own);                       /* (kept: getprogname() answers this pointer from here on) */
}

const char *hm_boot_arg_in(const char *args, const char *what);

/* the kernel's line of arguments: an argument is a word of it, by either of its names */
static void
boot_args(void)
{
	static const char line[] = "nometal_strict metal_gmem=6 xmetal_skip=a metal_skip=b_c gpu_paths=0 metal_noubwc=0 metal_trace_release metal_fps=draws";
	const char *skip = hm_boot_arg_in(line, "metal_skip="), *gmem = hm_boot_arg_in(line, "metal_gmem=");

	check("an argument is found where a word starts", skip != NULL && strncmp(skip, "b_c ", 4) == 0 && hm_boot_arg_in(line, "metal_strict") == NULL);
	check("... with its value", gmem != NULL && atoi(gmem) == 6);
	check("... by its gpu_ name", hm_boot_arg_in(line, "metal_paths=0") != NULL);
	check("a flag is set as a word or with a value, not with =0", hm_boot_arg_in(line, "metal_trace_release") != NULL &&
		       hm_boot_arg_in(line, "metal_fps") != NULL && hm_boot_arg_in(line, "metal_noubwc") == NULL);
	check("... and is not the start of a longer one", hm_boot_arg_in(line, "metal_trace") == NULL && hm_boot_arg_in("", "metal_fps") == NULL);
}

BOOL hm_fold_load(const char *path, uint64_t key);
BOOL hm_fold_known(uint64_t key, uint8_t *fold, unsigned length);

/* which bytes choose a shader's path, read ahead from the stage cache: of every length a buffer that chooses one can have */
static void
folds(void)
{
	char path[] = "/tmp/gpu-fold.XXXXXX";
	uint8_t in[300], out[256];
	const int fd = mkstemp(path);
	static const unsigned lengths[] = { 1, 64, 255, 256 };
	BOOL all = fd >= 0;

	for (unsigned i = 0; i < sizeof(in); i++) in[i] = (uint8_t)(i * 7 + 1);
	for (unsigned i = 0; all && i < 4; i++) {
		all = ftruncate(fd, 0) == 0 && pwrite(fd, in, lengths[i], 0) == (ssize_t)lengths[i] && hm_fold_load(path, 0xf01d0000u + i) &&
		      hm_fold_known(0xf01d0000u + i, out, lengths[i]) && memcmp(in, out, lengths[i]) == 0;
	}
	check("a shader's choosing bytes are read ahead, 256 of them too", all);
	check("... and a file that is none of ours is not: empty, longer, missing", ftruncate(fd, 0) == 0 && !hm_fold_load(path, 0xf01d0010u) &&
		       pwrite(fd, in, 257, 0) == 257 && !hm_fold_load(path, 0xf01d0010u) && unlink(path) == 0 && !hm_fold_load(path, 0xf01d0010u));
	close(fd);
}

/* a texture's bytes staged ahead of it (ImageIO does): rows of blocks, a level after another, and nothing past a level */
@protocol Layout
- (NSUInteger)size;
- (void)copyFromLinearBytes:(const void *)linear linearOffset:(NSUInteger)linearOffset linearBytesPerRow:(NSUInteger)linearBytesPerRow
	linearBytesPerImage:(NSUInteger)linearBytesPerImage toTextureMemory:(void *)memory textureSlice:(NSUInteger)slice
	       textureLevel:(NSUInteger)level textureRegion:(MTLRegion)region;
@end
@protocol LayoutMaker
- (id<Layout>)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)descriptor isHeapOrBufferBacked:(BOOL)backed;
@end

static void
layouts(id<MTLDevice> device)
{
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatASTC_4x4_LDR width:10 height:10 mipmapped:YES];
	id<Layout> layout = [(id<LayoutMaker>)device newTextureLayoutWithDescriptor:d isHeapOrBufferBacked:NO];
	uint8_t from[1024], to[512];
	BOOL kept = YES;

	/* (levels of 10, 5, 2 and 1: 9, 4, 1 and 1 blocks of 16 bytes) */
	check("a layout is as long as its levels' blocks", [layout size] == (9 + 4 + 1 + 1) * 16);
	for (size_t i = 0; i < sizeof(from); i++) from[i] = (uint8_t)(i * 7 + 1);
	memset(to, 0xee, sizeof(to));
	[layout copyFromLinearBytes:from linearOffset:0 linearBytesPerRow:64 linearBytesPerImage:0 toTextureMemory:to textureSlice:0
		       textureLevel:1 textureRegion:MTLRegionMake2D(0, 0, 5, 5)];
	check("a level's blocks go where the layout has them", memcmp(to + 9 * 16, from, 32) == 0 && memcmp(to + 11 * 16, from + 64, 32) == 0 &&
		       to[9 * 16 - 1] == 0xee && to[13 * 16] == 0xee);
	memset(to, 0xee, sizeof(to));
	[layout copyFromLinearBytes:from linearOffset:0 linearBytesPerRow:64 linearBytesPerImage:0 toTextureMemory:to textureSlice:0
		       textureLevel:3 textureRegion:MTLRegionMake2D(0, 0, 4, 12)];
	[layout copyFromLinearBytes:from linearOffset:0 linearBytesPerRow:64 linearBytesPerImage:0 toTextureMemory:to textureSlice:0
		       textureLevel:0 textureRegion:MTLRegionMake2D(12, 0, 4, 4)];
	for (size_t i = 0; i < sizeof(to); i++) kept = kept && to[i] == 0xee;
	check("... and a region past its level's edge writes nothing", kept);
	[(id)layout release];
}

void hm_refusal(id self, SEL sel, const char *how);

/* selectors refused from eight threads at once, more of them than the plug-in keeps apart: said, and nothing written
 * past what it keeps them in */
static void
refusals(void)
{
	const int devnull = open("/dev/null", O_WRONLY), said = dup(2);

	fflush(stderr);
	dup2(devnull, 2);                       /* (a thousand lines) */
	dispatch_apply(8, dispatch_get_global_queue(0, 0), ^(size_t t) {
		@autoreleasepool {
			for (int i = 0; i < 400; i++) {
				char name[32];

				snprintf(name, sizeof(name), "refused%d", (int)(i + t) % 100);
				hm_refusal([NSObject class], sel_registerName(name), "is a test's");
			}
		}
	});
	dup2(said, 2);
	close(said);
	close(devnull);
	check("a hundred selectors refused from eight threads: no fault", YES);
}

NSArray *hm_refl_parse(const char *text);

/* a set as a function's metadata tells it, and the encoder a program gets for it: where each [[id]] lies */
static void
argument_buffers(id<MTLDevice> device)
{
	/* struct Lamp { texture2d<half> cookie; array<sampler, 2> how; float power; };
	 * struct Set { constant float4 *where [[id(0)]]; Lamp lamps[3] [[id(1)]]; half3x3 turn [[id(13)]]; }; */
	static const char text[] =
		"A\t2\t1\t0\t1\t144\t16\t2\tset\tSet\n"
		"M\t0\t0\t8\t0\t0\tb\twhere\tfloat4\t16\t16\t0\n"
		"M\t0\t8\t32\t3\t1\tx\tlamps\tLamp\t0\t0\t0\n"
		"M\t1\t0\t8\t0\t1\tt\tcookie\tmetal::texture2d_array<half, sample>\t0\t0\t0\n"
		"M\t1\t8\t8\t2\t2\ts\thow\tsampler\t0\t0\t0\n"
		"M\t1\t24\t4\t0\t4\tn\tpower\tfloat\t0\t0\t0\n"
		"M\t0\t104\t24\t0\t13\tn\tturn\thalf3x3\t0\t0\t0\n";
	NSArray *bindings = hm_refl_parse(text);
	id<MTLBufferBinding> set = [bindings firstObject];
	MTLStructMember *lamps = [[set bufferStructType] memberByName:@"lamps"];
	MTLStructMember *cookie = [[[lamps arrayType] elementStructType] memberByName:@"cookie"];
	id<MTLArgumentEncoder> encoder = [device newArgumentEncoderWithBufferBinding:set];
	id<MTLBuffer> buffer = [device newBufferWithLength:256 options:0], other = [device newBufferWithLength:64 options:0];
	id<MTLTexture> t = texture(device, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, 8, 1, 1, 1, MTLTextureUsageShaderRead);
	const uint8_t *bytes = [buffer contents];
	uint64_t word = 0;

	check("an array of structs in a set takes as many ids as its elements hold", [bindings count] == 1 && [[lamps arrayType] argumentIndexStride] == 4);
	check("a texture's type is known with its namespace too", [[cookie textureReferenceType] textureType] == MTLTextureType2DArray);
	[encoder setArgumentBuffer:buffer offset:0];
	[encoder setBuffer:other offset:16 atIndex:0];
	memcpy(&word, bytes, 8);
	check("a set's buffer is written at its place", word == [other gpuAddress] + 16);
	[encoder setTexture:t atIndex:9];               /* (the third lamp's: 1 + 2 x 4) */
	memcpy(&word, bytes + 8 + 2 * 32, 8);
	check("... a texture in the array's last struct", word != 0 && word == [t gpuResourceID]._impl);
	check("... a number there", [encoder constantDataAtIndex:8] == bytes + 8 + 32 + 24);
	check("... and what comes after the array", [encoder constantDataAtIndex:13] == bytes + 104);
	check("... and the set is as long as the shader has it", [encoder encodedLength] == 144);
	[encoder release];

	/* laid out from descriptors: a half matrix has its own size, not a descriptor's */
	MTLArgumentDescriptor *turn = [MTLArgumentDescriptor argumentDescriptor], *after = [MTLArgumentDescriptor argumentDescriptor];

	turn.dataType = MTLDataTypeHalf4x4, turn.index = 0;
	after.dataType = MTLDataTypeFloat, after.index = 1;
	encoder = [device newArgumentEncoderWithArguments:@[ after, turn ]];
	[encoder setArgumentBuffer:buffer offset:0];
	check("a half4x4 takes 32 bytes of a set", [encoder constantDataAtIndex:1] == bytes + 32);
	[encoder release];
	[t release];
	[other release];
	[buffer release];
}

/* A layer that gives no drawable for 400 ms is freed by turning its texture usage over (drawable.m), and it alone, and no
 * layer is kept for that once its call is over. QuartzCore's own -nextDrawable is played here, put in before the device is
 * made, as the plug-in wraps what it finds: STUCK's call takes 700 ms, any other's none. */
static id stuck;                                /* (assigned: not the reason a layer lives) */
static _Atomic int turnedStuck, turnedOther, gone;

@interface Gone : NSObject
@end
@implementation Gone
- (void)dealloc { gone++; [super dealloc]; }
@end

static void
play_layers(void)
{
	Class layer = objc_getClass("CAMetalLayer");

	if (layer == Nil) return;
	method_setImplementation(class_getInstanceMethod(layer, sel_getUid("nextDrawable")), imp_implementationWithBlock(^id(id self) {
		if (self == stuck) usleep(700 * 1000);
		return nil;
	}));
	method_setImplementation(class_getInstanceMethod(layer, sel_getUid("setTextureUsage:")), imp_implementationWithBlock(^(id self, NSUInteger usage) {
		(void)usage;
		if (self == stuck) turnedStuck++;
		else turnedOther++;
	}));
}

static void
drawables(void)
{
	Class layer = objc_getClass("CAMetalLayer");
	static char key;

	if (layer == Nil) return;
	@autoreleasepool {
		id slow = [[layer alloc] init], quick = [[layer alloc] init];
		dispatch_group_t group = dispatch_group_create();

		for (id l in @[ slow, quick ]) {
			Gone *g = [[Gone alloc] init];

			objc_setAssociatedObject(l, &key, g, OBJC_ASSOCIATION_RETAIN);
			[g release];
		}
		stuck = slow;
		turnedStuck = turnedOther = 0;
		dispatch_group_async(group, dispatch_get_global_queue(0, 0), ^{
			@autoreleasepool {
				(void)((id (*)(id, SEL))objc_msgSend)(slow, sel_getUid("nextDrawable"));
			}
		});
		usleep(100 * 1000);
		(void)((id (*)(id, SEL))objc_msgSend)(quick, sel_getUid("nextDrawable"));
		dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
		check("the layer that waits for a drawable is freed, not the last one asked", turnedStuck == 2 && turnedOther == 0);
		stuck = nil;
		dispatch_release(group);
		[slow release];
		[quick release];
	}
	/* (a new layer is held by the thread's transaction too, until that is flushed) */
	((void (*)(id, SEL))objc_msgSend)(objc_getClass("CATransaction"), sel_getUid("flush"));
	for (int i = 0; i < 100 && gone < 2; i++) usleep(10 * 1000);        /* (a look at the layer may be going on) */
	check("... and neither is kept after", gone == 2);
}

/* a heap is a budget: what is let go of is there to be had again */
static void
heaps(id<MTLDevice> device)
{
	MTLHeapDescriptor *d = [[MTLHeapDescriptor new] autorelease];
	id<MTLBuffer> last = nil;
	BOOL always = YES;

	d.size = 1 << 20;
	d.storageMode = MTLStorageModeShared;
	id<MTLHeap> heap = [device newHeapWithDescriptor:d];
	for (int i = 0; i < 100; i++) {
		id<MTLBuffer> b = [heap newBufferWithLength:600000 options:MTLResourceStorageModeShared];

		always = always && b != nil && [b heap] == heap && [heap usedSize] >= 600000;
		always = always && [heap newBufferWithLength:600000 options:MTLResourceStorageModeShared] == nil;
		[b release];
	}
	check("a heap gives its memory again once it is let go of, a hundred times", always && [heap usedSize] == 0);
	id<MTLBuffer> first = [heap newBufferWithLength:600000 options:MTLResourceStorageModeShared];
	[first makeAliasable];
	last = [heap newBufferWithLength:600000 options:MTLResourceStorageModeShared];
	check("... and while it is held, when it was made aliasable", first != nil && [first isAliasable] && last != nil && ![last isAliasable]);
	[first release];
	check("... which gives it back once", [heap usedSize] == [last allocatedSize]);
	[heap release];                 /* (its resource keeps it) */
	check("a resource outlives the program's hold on its heap", [[last heap] usedSize] == [last allocatedSize]);
	[last release];
}

/* what orders command buffers: they run as they were committed, and an event is signalled when its turn comes */
static void
order(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
	id<MTLBuffer> b = [device newBufferWithLength:4096 options:0];
	id<MTLSharedEvent> event = [device newSharedEvent];

	@autoreleasepool {
		id<MTLCommandBuffer> last = nil;

		for (int i = 1; i <= 100; i++) {
			last = [queue commandBuffer];
			id<MTLBlitCommandEncoder> e = [last blitCommandEncoder];

			[e fillBuffer:b range:NSMakeRange(0, 4096) value:(uint8_t)i];
			[e endEncoding];
			[last encodeSignalEvent:event value:(uint64_t)i];
			[last commit];
		}
		[last waitUntilCompleted];
	}
	check("a hundred command buffers, in the order they were committed", ((uint8_t *)[b contents])[0] == 100 && ((uint8_t *)[b contents])[4095] == 100);
	check("the shared event has the last value signalled", [event signaledValue] == 100);
	[event release];

	/* one command buffer that signals and then waits: the processor's turn in the middle of it */
	event = [device newSharedEvent];
	@autoreleasepool {
		id<MTLSharedEvent> theirs = event;
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLBuffer> out = [device newBufferWithLength:4 options:0];
		id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
		dispatch_semaphore_t done = dispatch_semaphore_create(0);
		__block BOOL seen = NO;

		[e fillBuffer:b range:NSMakeRange(0, 16) value:7];
		[e endEncoding];
		[cb encodeSignalEvent:event value:1];
		[cb encodeWaitForEvent:event value:1];          /* (its own: no wait at all) */
		[cb encodeWaitForEvent:event value:2];
		e = [cb blitCommandEncoder];
		[e copyFromBuffer:b sourceOffset:0 toBuffer:out destinationOffset:0 size:4];
		[e endEncoding];
		[cb encodeSignalEvent:event value:3];
		[cb addCompletedHandler:^(id<MTLCommandBuffer> which) {
			(void)which;
			dispatch_semaphore_signal(done);
		}];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if ([theirs waitUntilSignaledValue:1 timeoutMS:5000]) {
				seen = ((uint8_t *)[b contents])[0] == 7;
				memset([b contents], 9, 16);
			}
			theirs.signaledValue = 2;       /* (come what may: the test goes on) */
		});
		[cb commit];
		const BOOL ended = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0;
		check("a command buffer's signal comes before a wait after it", ended && seen);
		check("... and what follows the wait after the processor's part", ended && *(uint32_t *)[out contents] == 0x09090909u && [event signaledValue] == 3);
		check("... and it completes once, whole", [cb status] == MTLCommandBufferStatusCompleted && [cb error] == nil && [cb GPUEndTime] >= [cb GPUStartTime]);
		dispatch_release(done);
		[out release];
	}
	[event release];

	/* places kept with -enqueue: committed the other way round, by whoever has filled his first */
	@autoreleasepool {
		id<MTLCommandBuffer> cbs[4];

		for (int i = 0; i < 4; i++) {
			cbs[i] = [queue commandBuffer];
			if (i < 3) [cbs[i] enqueue];
		}
		check("a command buffer that was enqueued says so", [cbs[0] status] == MTLCommandBufferStatusEnqueued && [cbs[3] status] == MTLCommandBufferStatusNotEnqueued);
		for (int i = 3; i >= 0; i--) {          /* (the last without a place: behind all that have one) */
			id<MTLBlitCommandEncoder> e = [cbs[i] blitCommandEncoder];

			[e fillBuffer:b range:NSMakeRange(0, 4096) value:(uint8_t)(i + 1)];
			[e endEncoding];
			[cbs[i] commit];
			if (i == 3) check("... and one behind them is committed, and waits", [cbs[3] status] == MTLCommandBufferStatusCommitted);
		}
		[cbs[3] waitUntilCompleted];
		check("... and they run in the order of their places", ((uint8_t *)[b contents])[0] == 4 && [cbs[0] status] == MTLCommandBufferStatusCompleted);
	}
	@autoreleasepool {
		id<MTLCommandBuffer> after = nil;

		@autoreleasepool {
			[[queue commandBuffer] enqueue];        /* let go of, never committed: its place goes with it */
			after = [[queue commandBuffer] retain];
			[after commit];
		}
		[after waitUntilCompleted];
		check("a place whose command buffer is let go of holds nobody up", [after status] == MTLCommandBufferStatusCompleted);
		[after release];
	}

	/* the times, on the clock CACurrentMediaTime reads */
	@autoreleasepool {
		const double before = (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
		id<MTLCommandBuffer> cb = [queue commandBuffer];

		[cb commit];
		[cb waitUntilCompleted];
		const double now = (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
		check("a command buffer's GPU times lie between its commit and its end", [cb GPUStartTime] >= before && [cb GPUEndTime] >= [cb GPUStartTime] &&
		    [cb GPUEndTime] <= now + 0.001);
	}
	[b release];
}

/* how many places of ENCODER hold what it could not take: its draws and dispatches are failed while there is one */
static unsigned
not_taken(id encoder)
{
	Ivar of = class_getInstanceVariable(object_getClass(encoder), "_notTaken");
	unsigned count = ~0u;

	if (of != NULL) {
		memcpy(&count, (const char *)(void *)encoder + ivar_getOffset(of), sizeof(count));
	}
	return count;
}

/* what an encoder cannot take fails its work for as long as it is bound, and not after */
static void
bindings(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
	id<MTLTexture> t = texture(device, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, 16, 1, 1, 1, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
	id<MTLBuffer> b = [device newBufferWithLength:64 options:0];
	id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:[[MTLSamplerDescriptor new] autorelease]];
	id foreign = [[NSObject new] autorelease], none = nil;
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];

	pass.colorAttachments[0].texture = t;
	pass.colorAttachments[0].loadAction = MTLLoadActionClear;
	pass.colorAttachments[0].storeAction = MTLStoreActionStore;
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
	const MTLViewport viewports[2] = {{0, 0, 8, 8, 0, 1}, {8, 8, 8, 8, 0, 1}};
	const MTLScissorRect scissors[2] = {{0, 0, 8, 8}, {8, 8, 8, 8}};

	[e setViewports:viewports count:2];
	[e setScissorRects:scissors count:2];
	check("two viewports and two scissors: taken, the first of each being where a primitive goes that names none", not_taken(e) == 0);
	[e setViewports:viewports count:0];
	[e setScissorRects:scissors count:0];
	check("... and none is not", not_taken(e) == 2);
	[e setViewport:viewports[0]];
	[e setScissorRect:scissors[0]];
	check("... until one is set", not_taken(e) == 0);
	[e setVertexBuffer:foreign offset:0 atIndex:3];
	[e setFragmentBuffer:foreign offset:0 atIndex:3];
	[e setFragmentTexture:foreign atIndex:3];
	[e setVertexTexture:foreign atIndex:3];
	[e setFragmentSamplerState:foreign atIndex:3];
	check("what is not the device's is remembered, each by its place", not_taken(e) == 5);
	[e setFragmentTexture:foreign atIndex:3];
	check("... once", not_taken(e) == 5);
	[e setVertexBuffer:b offset:0 atIndex:2];
	[e setFragmentTexture:t atIndex:4];
	check("... whatever is set beside it", not_taken(e) == 5);
	[e setVertexBuffer:b offset:0 atIndex:3];
	[e setFragmentBytes:viewports length:16 atIndex:3];
	[e setFragmentTexture:t atIndex:3];
	[e setVertexTexture:nil atIndex:3];
	[e setFragmentSamplerState:sampler atIndex:3];
	check("... until something of the device's, or nothing, is set there", not_taken(e) == 0);
	[e setRenderPipelineState:foreign];
	[e setDepthStencilState:foreign];
	[e setVertexAmplificationCount:2 viewMappings:NULL];
	check("a state that is not the device's, and an amplification", not_taken(e) == 3);
	[e setRenderPipelineState:(id _Nonnull)none];
	[e setDepthStencilState:nil];
	[e setVertexAmplificationCount:1 viewMappings:NULL];
	check("... the same", not_taken(e) == 0);
	for (NSUInteger i = 0; i < 9; i++) {
		[e setFragmentTexture:foreign atIndex:i];
	}
	for (NSUInteger i = 0; i < 9; i++) {
		[e setFragmentTexture:nil atIndex:i];
	}
	check("more of them than are kept apart: the rest is not forgotten", not_taken(e) == 1);
	[e endEncoding];

	id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
	[c setComputePipelineState:foreign];
	[c setBuffer:foreign offset:0 atIndex:1];
	[c setTexture:foreign atIndex:1];
	[c setSamplerState:foreign atIndex:1];
	[c setThreadgroupMemoryLength:16 atIndex:9];
	check("a compute encoder's, the same way", not_taken(c) == 5);
	[c setComputePipelineState:(id _Nonnull)none];
	[c setBytes:viewports length:16 atIndex:1];
	[c setTexture:t atIndex:1];
	[c setSamplerState:sampler atIndex:1];
	[c setThreadgroupMemoryLength:0 atIndex:9];
	check("... and gone the same way", not_taken(c) == 0);
	[c endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	check("a pass and an encoder of bindings alone: done", [cb status] == MTLCommandBufferStatusCompleted);
	[sampler release];
	[b release];
	[t release];
}

/* the planes of a depth texture that is only sampled, to it from a buffer and back. The fake device runs no shaders and
 * a build without the compiler has none (MESA=1): what is read there is not looked at */
static void
planes(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
	enum { kSide = 256, kRow = 2 * kSide };
	const BOOL runs = getenv("GPU_PROCESSOR") != NULL && gpu_has_compiler();
	id<MTLBuffer> from = [device newBufferWithLength:kRow * kSide options:0], to = [device newBufferWithLength:kRow * kSide options:0];
	uint16_t *depths = [from contents];
	const MTLSize whole = MTLSizeMake(kSide, kSide, 1);
	const MTLOrigin origin = MTLOriginMake(0, 0, 0);

	for (uint32_t i = 0; i < kSide * kSide; i++) {
		depths[i] = (uint16_t)i;         /* each there is */
	}
	for (int stencil = 0; stencil < 2; stencil++) {
		const MTLPixelFormat format = stencil ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatDepth16Unorm;
		const MTLBlitOption options = stencil ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionNone;
		const NSUInteger row = stencil ? kSide : kRow;
		MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:kSide height:kSide mipmapped:NO];

		d.usage = MTLTextureUsageShaderRead;
		d.storageMode = MTLStorageModePrivate;
		id<MTLTexture> t = [device newTextureWithDescriptor:d];
		check(stencil ? "a depth and stencil texture that is only sampled" : "a Depth16Unorm texture that is only sampled",
		    t != nil && [t usage] == MTLTextureUsageShaderRead);
		memset([to contents], 0, kRow * kSide);
		check(stencil ? "... its stencil from a buffer and back" : "... its depths from a buffer and back",
		    blit(queue, ^(id<MTLBlitCommandEncoder> e) {
			[e copyFromBuffer:from sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:row * kSide sourceSize:whole toTexture:t
			  destinationSlice:0 destinationLevel:0 destinationOrigin:origin options:options];
			[e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:origin sourceSize:whole toBuffer:to destinationOffset:0
			  destinationBytesPerRow:row destinationBytesPerImage:row * kSide options:options];
		}) == MTLCommandBufferStatusCompleted);
		check("... each as it was", !runs || memcmp([from contents], [to contents], row * kSide) == 0);
		if (!stencil && runs) {
			memset([to contents], 0, kRow * kSide);
			[t replaceRegion:MTLRegionMake2D(16, 8, 200, 100) mipmapLevel:0 withBytes:(char *)[from contents] + 2 bytesPerRow:kRow];
			[t getBytes:[to contents] bytesPerRow:kRow fromRegion:MTLRegionMake2D(0, 0, kSide, kSide) mipmapLevel:0];
			uint32_t wrong = 0;
			for (uint32_t i = 0; i < kSide * kSide; i++) {
				const uint32_t x = i % kSide - 16, y = i / kSide - 8;
				wrong += ((uint16_t *)[to contents])[i] != (x < 200 && y < 100 ? depths[y * kSide + x + 1] : depths[i]);
			}
			check("... and by -replaceRegion: and -getBytes:", wrong == 0);
		}
		[t release];
	}
	[from release];
	[to release];
}

/* a pass of 4 samples with a stencil, cleared and resolved: by itself, by its samples' depths, by a parallel pass, and by a store
 * action set late */
static void
stencil_resolves(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
	const BOOL runs = getenv("GPU_PROCESSOR") != NULL && gpu_has_compiler();
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:16 height:16 mipmapped:NO];
	d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
	d.storageMode = MTLStorageModePrivate;
	id<MTLTexture> flat = [device newTextureWithDescriptor:d];
	d.usage = MTLTextureUsageRenderTarget;
	d.textureType = MTLTextureType2DMultisample;
	d.sampleCount = 4;
	id<MTLTexture> samples = [device newTextureWithDescriptor:d];
	id<MTLBuffer> out = [device newBufferWithLength:256 options:0];

	for (uint32_t way = 0; way < 4 && gpu_has_compiler(); way++) {
		static const char *const names[] = { "a stencil is resolved after its pass", "... by its samples' depths", "... after a parallel pass",
			"... by a store action set late" };
		uint32_t wrong = 0;
		const MTLCommandBufferStatus ended = run(queue, ^(id<MTLCommandBuffer> cb) {
			MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];

			pass.depthAttachment.texture = pass.stencilAttachment.texture = samples;
			pass.depthAttachment.loadAction = pass.stencilAttachment.loadAction = MTLLoadActionClear;
			pass.depthAttachment.storeAction = MTLStoreActionDontCare;
			pass.depthAttachment.depthResolveFilter = MTLMultisampleDepthResolveFilterMax;
			pass.stencilAttachment.clearStencil = 0x31 + way;
			pass.stencilAttachment.resolveTexture = flat;
			pass.stencilAttachment.storeAction = way == 3 ? MTLStoreActionUnknown : MTLStoreActionMultisampleResolve;
			pass.stencilAttachment.stencilResolveFilter = way == 1 ? MTLMultisampleStencilResolveFilterDepthResolvedSample :
			    MTLMultisampleStencilResolveFilterSample0;
			if (way == 2) {
				id<MTLParallelRenderCommandEncoder> p = [cb parallelRenderCommandEncoderWithDescriptor:pass];
				[[p renderCommandEncoder] endEncoding];
				[p endEncoding];
			} else {
				id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
				if (way == 3) [e setStencilStoreAction:MTLStoreActionStoreAndMultisampleResolve];
				[e endEncoding];
			}
			id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
			[b copyFromTexture:flat sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(16, 16, 1) toBuffer:out
			      destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:256 options:MTLBlitOptionStencilFromDepthStencil];
			[b endEncoding];
		});
		for (uint32_t i = 0; i < 256 && runs; i++) {
			wrong += ((uint8_t *)[out contents])[i] != 0x31 + way;
		}
		check(names[way], ended == MTLCommandBufferStatusCompleted && wrong == 0);
	}
	[flat release];
	[samples release];
	[out release];
}

int
main(void)
{
	tiles_as_they_should_be();
	@autoreleasepool {
		const Class cls = objc_getClass("GpuDevice");

		check("the plug-in has its GpuDevice, a subclass of _MTLDevice", cls != Nil && class_getSuperclass(cls) == objc_getClass("_MTLDevice"));
		if (cls == Nil) {
			return 1;
		}
		play_layers();
		id<MTLDevice> device = ((id (*)(id, SEL, unsigned int))objc_msgSend)([cls alloc], sel_registerName("initWithAcceleratorPort:"), 0);
		id<MTLCommandQueue> queue = [device newCommandQueue];

		check("-initWithAcceleratorPort: gives a device, and it a queue", device != nil && [(id)queue conformsToProtocol:@protocol(MTLCommandQueue)]);
		if (queue == nil) {
			return 1;
		}
		devices(device);
		buffers(device, queue);
		pictures(device, queue);
		slices(device, queue);
		resolves(device, queue);
		attachments_stay(device, queue);
		resolves_into_parts(device, queue);
		stencil_resolves(device, queue);
		views(device, queue);
		samplers(device);
		argument_buffers(device);
		boot_args();
		folds();
		layouts(device);
		refusals();
		bindings(device, queue);
		planes(device, queue);
		drawables();
		heaps(device);
		order(device, queue);
		[queue release];
		[device release];
		check("the queue and the device let go of: no fault", YES);
	}
	printf("gpu-plugin-test: %s\n", failures != 0 ? "FAILED" : "all passed");
	return failures != 0;
}

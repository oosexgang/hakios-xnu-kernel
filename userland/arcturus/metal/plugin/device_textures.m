/*
 * The device's textures.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/* --- textures --- */

/* The number a texture (gpuResourceID, uniqueIdentifier, gpuHandle) is told apart by for as long as it lives. A counter,
 * never the object's address: the allocator reuses addresses, and UIKit's image caches key on this number, so a texture
 * at a dead one's address would be served the dead one's picture. From 1, so that 0 stays "never set". */
uint64_t
hm_next_resource_id(void)
{
	static uint64_t next;

	return __atomic_add_fetch(&next, 1, __ATOMIC_RELAXED);
}

/* the nil this device returns for a texture it cannot make, with the sentence that says why: Metal validates nothing before
 * this call (the base class has no -newTextureWithDescriptor: at all), so this line is the only account of the refusal */
static id
hm_refuse_texture(NSString *why)
{
	hm_print("refused: a texture: %s\n", [why UTF8String]);
	return nil;
}

/*
 * Whether a texture is made compressed (UBWC, arcturus_engine_texture_new_compressed): one the GPU only samples, which the
 * CPU fills through -replaceRegion: and reads through -getBytes: -- a 2D, one-level, single-sampled RGBA8 or BGRA8
 * texture of shared storage, used for ShaderRead alone, of 256x256 pixels or more. CoreAnimation's large
 * read-only textures are most of what its heavy frames read, and compressed they read in half the time (probe "UBWC").
 * Boot-arg metal_noubwc makes every texture linear as before.
 */
/*
 * The samples a multisample render target and a pipeline drawing into it are given: 2 where 4 are asked, unless boot-arg
 * metal_max_samples=4 -- or while /private/var/tmp/darwin-max-samples holds "4" ("2" the other way), read at each such
 * texture and pipeline, so that an application started again after it changes takes it. Maps alone asks for 4 (its
 * map, 828 x 1792 with a Depth32Float_Stencil8 of as many samples, whatever -supportsSampleCount: answers): its pass
 * was more than half the GPU's time in a frame while it panned (11.3 ms against the window server's 8.2), at 2 it is
 * 6.4 ms, its bins 56 not 112, and the panning 42 -> 60.5 frames a second (65 with gpu_fair_ms); the two screenshots
 * side by side differed in 0.17 % of their pixels, the clock most of them, and neither the user nor this eye told them
 * apart (26.11). The application is told the count it asked for -- the texture's -sampleCount and the pipeline as
 * described -- and the core draws, fetches and resolves with the one given, both sides alike.
 */
NSUInteger
hm_target_samples(NSUInteger asked)
{
	static int boot = -1;

	if (asked <= 2) {
		return asked;
	}
	if (boot < 0) {
		boot = hm_boot_arg_int("metal_max_samples=", 2);
	}
	int most = boot;
	char word[8] = {0};
	const int fd = open("/private/var/tmp/darwin-max-samples", O_RDONLY);
	if (fd >= 0) {
		if (read(fd, word, sizeof(word) - 1) > 0) most = atoi(word);
		close(fd);
	}
	return most == 2 ? 2 : asked;
}

static BOOL
hm_compress_ok(void)
{
	static int off = -1;

	if (off < 0) {
		off = hm_boot_arg_set("metal_noubwc");
	}
	return !off;
}

/*
 * ...and with boot-arg metal_ubwc_rt=1, CoreAnimation's offscreen render targets too: private, drawn into and sampled
 * (RenderTarget | ShaderRead, nothing else: no kernel stores into a compressed texture on this GPU, and a view in
 * another format than its sRGB pair would not read its bytes reinterpreted, the tiles holding every 8-bit format in one
 * order), of 65536 pixels or more -- the 832x1792, 896x1856 and 448x960 textures its
 * backdrop and blur passes draw and then read. An app-open frame is 31 passes, 17.8 ms on the GPU, eight of them over
 * the whole screen at 1-2.6 ms with 1 to 12 draws: some 18 MB a blended full-screen draw at ~14 GB/s, at the memory's
 * ceiling, and the same in GMEM. Compression is what moves fewer bytes. Private storage, because this processor never
 * reads such a texture (Metal forbids -getBytes: and -replaceRegion: on one; the core refuses both on a compressed render
 * target by name). Off: measured on the phone (05.12) it made two of
 * backboardd's render targets compressed in a whole run, a 258x258 and an 828x1792 -- the 832x1792, 832x1856 and 448x960
 * ones stayed linear, why not yet known -- and the passes into that 828x1792 (3 attachments, 13 to 56
 * tiles) took 2.8 ms at the median against 1.7, no frame more. metal_noubwc still turns every compressed texture off.
 */
BOOL
hm_compress_rt_ok(void)
{
	static int on = -1;

	if (on < 0) {
		on = !hm_boot_arg_set("metal_ubwc_rt=0");
	}
	return on;
}

static BOOL
hm_compress(MTLTextureDescriptor *descriptor, MTLTextureUsage usage)
{
	const MTLPixelFormat fmt = [descriptor pixelFormat];
	const BOOL is8bit = fmt == MTLPixelFormatRGBA8Unorm || fmt == MTLPixelFormatRGBA8Unorm_sRGB ||
			    fmt == MTLPixelFormatBGRA8Unorm || fmt == MTLPixelFormatBGRA8Unorm_sRGB;
	const BOOL isRtFmt = is8bit || fmt == MTLPixelFormatRGBA16Float;

	if (!hm_compress_ok() || [descriptor textureType] != MTLTextureType2D || [descriptor mipmapLevelCount] != 1 || [descriptor sampleCount] != 1 ||
	    !isRtFmt || [descriptor width] * [descriptor height] < 65536) {
		return NO;
	}
	if (usage == MTLTextureUsageShaderRead && [descriptor storageMode] == MTLStorageModeShared) {
		return fmt == MTLPixelFormatRGBA8Unorm || fmt == MTLPixelFormatBGRA8Unorm;
	}
	/* Render targets in Private storage (8-bit and HDR RGBA16Float) */
	return hm_compress_rt_ok() && usage == (MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget) &&
	       [descriptor storageMode] == MTLStorageModePrivate;
}

/* whether SURFACE's rows hold a texture of DESCRIPTOR's size: a copy of them is read and written as far as the texture goes */
static BOOL
hm_surface_holds(IOSurfaceRef surface, MTLTextureDescriptor *descriptor)
{
	unsigned bw = 1, bh = 1, bytes = 0;

	return arcturus_engine_format_block((unsigned)[descriptor pixelFormat], &bw, &bh, &bytes) && bw == 1 && bh == 1 &&
	       [descriptor width] <= IOSurfaceGetWidth(surface) && [descriptor height] <= IOSurfaceGetHeight(surface) &&
	       [descriptor width] * bytes <= IOSurfaceGetBytesPerRow(surface);
}

@implementation ArcturusDevice (ArcturusTextures)

/*
 * The one gate a texture descriptor passes here, by hand. Metal's own validator (-[MTLTextureDescriptorInternal
 * validateWithDevice:]) is an assert that ends in abort(), like every tests context of this Metal, so it is never
 * called; and _MTLDevice has no -newTextureWithDescriptor: of its own to fall back on. What is served is what arcturus-engine's
 * texture.hpp serves: 1D, 2D and 3D textures, cubes and arrays, with their levels, and multisample ones, all of it in
 * shared memory. The type, the
 * pixel format and the usage bits go to arcturus_engine_texture_new as Metal's own numbers, so a format outside its table is
 * refused by the core with the format's name, and nothing here translates them a second time.
 */
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	HM_MAIN_TIMED("newTextureWithDescriptor");
	arcturus_engine_texture *texture;
	MTLTextureUsage usage;
	MTLTextureSwizzleChannels swizzle;

	if (descriptor != nil && [descriptor pixelFormat] == MTLPixelFormatDepth16Unorm) {
		/* Depth16Unorm, kept as Depth32Float (hm_depth16): the same tests, depths from 0 to 1 when sampled, finer steps */
		MTLTextureDescriptor *wide = [[descriptor copy] autorelease];
		id made;

		[wide setPixelFormat:MTLPixelFormatDepth32Float];
		HM_ONCE("a Depth16Unorm texture was asked for; it is made Depth32Float, the depth format the hardware path here has, "
			"and answers Depth16Unorm\n");
		made = [self newTextureWithDescriptor:wide];
		if (made != nil) {
			[made darwinAskedFormat:MTLPixelFormatDepth16Unorm];
		}
		return made;
	}
	if (hm_timeline_texture() && descriptor != nil && [descriptor width] * [descriptor height] >= 500000) {
		hm_print("timeline: a texture of %lux%lu, format %lu, storage %lu, usage %#lx (not a surface)\n", (unsigned long)[descriptor width],
			 (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat], (unsigned long)[descriptor storageMode],
			 (unsigned long)[descriptor usage]);
	}
	if (descriptor == nil || ![descriptor isKindOfClass:[MTLTextureDescriptor class]]) {
		return hm_refuse_texture([NSString stringWithFormat:@"the descriptor is %s, not an MTLTextureDescriptor",
							    descriptor != nil ? class_getName(object_getClass(descriptor)) : "nil"]);
	}
	if ([descriptor textureType] > MTLTextureType3D) {
		return hm_refuse_texture([NSString stringWithFormat:@"texture type %lu is past 3D (7): a multisample array or a texture buffer, "
							    "not served", (unsigned long)[descriptor textureType]]);
	}
	if ([descriptor arrayLength] != 1 && [descriptor textureType] != MTLTextureType2DArray && [descriptor textureType] != MTLTextureType1DArray &&
	    [descriptor textureType] != MTLTextureTypeCubeArray) {
		return hm_refuse_texture([NSString stringWithFormat:@"an array of %lu slices; one slice is served",
							    (unsigned long)[descriptor arrayLength]]);
	}
	/* a multisample texture is a render target of 2 or 4 samples a pixel, resolved at the end of its pass (the core's
	 * arcturus_engine_texture_new_multisample refuses another count or use by name) */
	if (([descriptor sampleCount] != 1) != ([descriptor textureType] == MTLTextureType2DMultisample)) {
		return hm_refuse_texture([NSString stringWithFormat:@"%lu samples for texture type %lu; a count past 1 is a 2D multisample "
							    "texture's (4) alone", (unsigned long)[descriptor sampleCount], (unsigned long)[descriptor textureType]]);
	}
	if ([descriptor depth] != 1 && [descriptor textureType] != MTLTextureType3D) {
		return hm_refuse_texture([NSString stringWithFormat:@"depth %lu for a 2D texture (it has depth 1)", (unsigned long)[descriptor depth]]);
	}
	if ([descriptor textureType] == MTLTextureType1D && [descriptor height] != 1) {
		return hm_refuse_texture([NSString stringWithFormat:@"a 1D texture %lu high (it has height 1)", (unsigned long)[descriptor height]]);
	}
	if ([descriptor width] > 0xffffffffUL || [descriptor height] > 0xffffffffUL) {
		return hm_refuse_texture([NSString stringWithFormat:@"%lux%lu does not fit the core's 32-bit sizes",
							    (unsigned long)[descriptor width], (unsigned long)[descriptor height]]);
	}
	usage = [descriptor usage];
	/* the right to make views of it later: the view that changes nothing is made, one that reinterprets the format is
	 * refused by name where it is asked for (-newTextureViewWithPixelFormat:...), so the bit is nothing to refuse here */
	usage &= ~(MTLTextureUsage)MTLTextureUsagePixelFormatView;
	/* 0x10000 and 0x20000: the two private hints a later Metal names after PixelFormatView in its usage strings,
	 * MTLTextureUsageNoConcurrentAccess and MTLTextureUsageBlockWritesOnly (iOS 27.2's shared cache). They promise the
	 * driver how a texture will be used, so that it may compress it or skip synchronisation; a texture here is linear
	 * and uncompressed, and there is nothing either promise changes. iOS 27's window server asks for 0x10005 (2470
	 * refusals in one boot while they were refused, and with them part of every frame). */
	if (usage & 0x30000) {
		HM_ONCE("a texture was asked for with usage %#lx: the private hints 0x10000 and 0x20000 change nothing for a linear "
			"uncompressed texture, and are dropped\n", (unsigned long)usage);
		usage &= ~(MTLTextureUsage)0x30000;
	}
	/* ShaderRead, ShaderWrite and RenderTarget (4) all go to arcturus_engine_texture_new as Metal's bits: the layout is the
	 * same linear one for all three, and the usage decides what a dispatch (write) or a draw (render target) may do to
	 * the texture, each refused by name without its bit */
	if (usage & ~(MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) {
		return hm_refuse_texture([NSString stringWithFormat:@"usage %#lx has bits this plug-in does not know", (unsigned long)usage]);
	}
	if (usage == MTLTextureUsageUnknown) {
		/* Metal's pre-iOS 9 default, which lets a texture be used every way; here that is read and written by a
		 * kernel and drawn into by a render pass */
		HM_ONCE("a texture was asked for with usage Unknown (0); it is given shader read, shader write and render target, the "
			"three uses one has here\n");
		usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
		if ([descriptor pixelFormat] == MTLPixelFormatDepth32Float || [descriptor pixelFormat] == MTLPixelFormatDepth32Float_Stencil8) {
			usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;   /* (no kernel stores into a depth texture) */
		}
		{
			unsigned bw = 1, bh = 1, bytes = 0;

			if (arcturus_engine_format_block((unsigned)[descriptor pixelFormat], &bw, &bh, &bytes) && (bw > 1 || bh > 1)) {
				usage = MTLTextureUsageShaderRead;   /* a compressed format is sampled alone */
			} else if ([descriptor textureType] == MTLTextureTypeCube || [descriptor textureType] == MTLTextureTypeCubeArray ||
				   [descriptor textureType] == MTLTextureType1DArray) {
				/* their faces and layers are drawn into and sampled; a kernel does not store into them here */
				usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
			}
		}
	}
	/* Memoryless is a render target an Apple GPU keeps in tile memory alone, its contents undefined past the pass. This GPU
	 * draws into memory (sysmem), so the texture is given memory like any other: what Metal leaves undefined is kept, which
	 * is one of the things undefined allows. CoreAnimation asks for these for its blur and backdrop passes, and a refusal
	 * here was a pass with no texture and a layer drawn from nothing. */
	if ([descriptor storageMode] == MTLStorageModeMemoryless) {
		HM_ONCE("a texture was asked for with memoryless storage; this GPU has no tile memory to keep it in, so it is given "
			"memory as any other texture is\n");
	}
	if ([descriptor storageMode] == MTLStorageModePrivate) {
		HM_ONCE("a texture was asked for with private storage; every texture here is shared memory, and that is what is "
			"given (the GPU reads the same pages the processor maps)\n");
	}
	if ([descriptor compressionType] != MTLTextureCompressionTypeLossless) {
		return hm_refuse_texture([NSString stringWithFormat:@"compression type %ld; this GPU's linear layout is not compressed "
							    "(lossless, 0, is what every texture here is)", (long)[descriptor compressionType]]);
	}
	/* (a depth texture that is only sampled is filled by a blit, and what fills it draws: the core is told of it, the caller
	 * not) */
	const MTLTextureUsage told = usage;
	if ([descriptor pixelFormat] == MTLPixelFormatDepth32Float || [descriptor pixelFormat] == MTLPixelFormatDepth32Float_Stencil8) {
		usage |= MTLTextureUsageRenderTarget;
	}
	/* (its own channels: the format's order is the core's to know) */
	swizzle = [descriptor swizzle];
	const BOOL swizzled = swizzle.red != MTLTextureSwizzleRed || swizzle.green != MTLTextureSwizzleGreen || swizzle.blue != MTLTextureSwizzleBlue ||
			      swizzle.alpha != MTLTextureSwizzleAlpha;
	/* (a memoryless texture of one 1D or 2D slice: its memory from hm_memoryless_take, and back there at its dealloc) */
	const BOOL memoryless = [descriptor storageMode] == MTLStorageModeMemoryless && !swizzled && !hm_compress(descriptor, usage) &&
				([descriptor textureType] == MTLTextureType2D || [descriptor textureType] == MTLTextureType1D);
	/* (metal_ubwc_rt=1 with metal_fps: a large render target left linear says what of it hm_compress turned down, the first 12) */
	static unsigned linearSaid;
	if (hm_compress_rt_ok() && hm_fps_on() && linearSaid < 12 && ([descriptor usage] & MTLTextureUsageRenderTarget) != 0 &&
	    [descriptor width] * [descriptor height] >= 65536 && !hm_compress(descriptor, usage)) {
		linearSaid++;
		hm_print("a render target left linear: %lux%lu, type %lu, format %lu, levels %lu, samples %lu, storage %lu, usage %#lx (asked %#lx)\n",
			 (unsigned long)[descriptor width], (unsigned long)[descriptor height], (unsigned long)[descriptor textureType],
			 (unsigned long)[descriptor pixelFormat], (unsigned long)[descriptor mipmapLevelCount], (unsigned long)[descriptor sampleCount],
			 (unsigned long)[descriptor storageMode], (unsigned long)usage, (unsigned long)[descriptor usage]);
	}
	const unsigned shape[5] = { (unsigned)[descriptor textureType], (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
				    (unsigned)[descriptor height], (unsigned)[descriptor mipmapLevelCount] };
	/* the mip levels are the core's (texture.hpp: fdl6_layout's rule, which the TP follows): it refuses a count past the
	 * bottom of the chain with the numbers */
	if ([descriptor textureType] == MTLTextureType2DMultisample) {
		/* drawn into and resolved, never read or written by a shader here: the shader bits Metal's Unknown default
		 * gives are dropped rather than refused */
		texture = arcturus_engine_texture_new_multisample(_gpu, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
							       (unsigned)[descriptor height], (unsigned)hm_target_samples([descriptor sampleCount]),
							       (unsigned)(usage & ~(MTLTextureUsage)MTLTextureUsageShaderWrite));
	} else if ([descriptor textureType] == MTLTextureType1DArray || [descriptor textureType] == MTLTextureTypeCubeArray ||
		   [descriptor textureType] == MTLTextureTypeCube || [descriptor textureType] == MTLTextureType2DArray) {
		/* the layered types, with their mip levels (each layer the chain of them). A cube's and a cube array's slices
		 * are its faces, six a cube, as Metal's slice numbering has them; a 1D array is one row high */
		const MTLTextureType type = [descriptor textureType];
		const BOOL faces = type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray;
		const NSUInteger layers = type == MTLTextureTypeCube ? 6 : [descriptor arrayLength] * (faces ? 6 : 1);
		texture = arcturus_engine_texture_new_layered(_gpu, (unsigned)type, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
							   faces ? (unsigned)[descriptor width] : type == MTLTextureType1DArray ? 1 : (unsigned)[descriptor height],
							   (unsigned)layers, (unsigned)[descriptor mipmapLevelCount], (unsigned)usage);
	} else if ([descriptor textureType] == MTLTextureType3D) {
		if ([descriptor mipmapLevelCount] != 1) {
			HM_ONCE("a 3D texture of %lu levels was asked for; it is given its first, the one the core lays out\n",
				(unsigned long)[descriptor mipmapLevelCount]);
		}
		texture = arcturus_engine_texture_new_3d(_gpu, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width], (unsigned)[descriptor height],
						      (unsigned)[descriptor depth], (unsigned)usage);
	} else if (hm_compress(descriptor, usage)) {
		texture = arcturus_engine_texture_new_compressed(_gpu, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
							      (unsigned)[descriptor height], (unsigned)usage);
		if (hm_timeline_texture()) {
			hm_print("timeline: a compressed texture of %lux%lu, format %lu, usage %#lx: %s\n", (unsigned long)[descriptor width],
				 (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat], (unsigned long)usage,
				 texture != NULL ? "made" : arcturus_engine_error());
		}
		/* (a render target made compressed, metal_ubwc_rt=1: the first 6 said, with metal_fps) */
		static unsigned rtSaid;
		if (texture != NULL && (usage & MTLTextureUsageRenderTarget) != 0 && hm_fps_on() && rtSaid < 6) {
			rtSaid++;
			hm_print("a compressed render target of %lux%lu, format %lu\n", (unsigned long)[descriptor width], (unsigned long)[descriptor height],
				 (unsigned long)[descriptor pixelFormat]);
		}
		/* (a layout the core does not give -- a build without Mesa's, a size it has none for -- is a linear texture, as
		 * before compression: the same pixels, more bytes) */
		if (texture == NULL) {
			HM_ONCE("a compressed %lux%lu texture was not made (%s): one that is not is made linear instead\n", (unsigned long)[descriptor width],
				(unsigned long)[descriptor height], arcturus_engine_error());
			texture = arcturus_engine_texture_new_levels(_gpu, (unsigned)[descriptor textureType], (unsigned)[descriptor pixelFormat],
								  (unsigned)[descriptor width], (unsigned)[descriptor height], 1, (unsigned)usage);
		}
	} else {
		texture = NULL;
		if (memoryless) {
			texture = hm_memoryless_take(shape[0], shape[1], shape[2], shape[3], shape[4], usage);
		}
		if (texture == NULL) {
			texture = arcturus_engine_texture_new_levels(_gpu, (unsigned)[descriptor textureType], (unsigned)[descriptor pixelFormat],
								  (unsigned)[descriptor width], (unsigned)[descriptor height],
								  (unsigned)[descriptor mipmapLevelCount], (unsigned)usage);
		}
	}
	if (texture == NULL) {
		/* the core's own sentence: the format by name, a size outside 1..32767, or no memory */
		return hm_refuse_texture([NSString stringWithFormat:@"%lux%lu, pixel format %lu, usage %#lx: %s", (unsigned long)[descriptor width],
							    (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat],
							    (unsigned long)usage, arcturus_engine_error()]);
	}
	if (swizzled) {
		/* the same memory, sampled through the channels asked for; drawn into and copied as it lies */
		arcturus_engine_texture *through = arcturus_engine_texture_new_swizzled(texture, swizzle.red, swizzle.green, swizzle.blue, swizzle.alpha);

		arcturus_engine_texture_free(texture);
		if (through == NULL) {
			return hm_refuse_texture([NSString stringWithFormat:@"a swizzle of (%u %u %u %u): %s", swizzle.red, swizzle.green, swizzle.blue,
							    swizzle.alpha, arcturus_engine_error()]);
		}
		texture = through;
	}
	/* (private and memoryless memory is the GPU's alone: what a pass in tiles leaves undefined there is not loaded again) */
	arcturus_engine_texture_set_gpu_only(texture, [descriptor storageMode] == MTLStorageModePrivate || memoryless);
	ArcturusTexture *made = [[ArcturusTexture alloc] initWithDarwinDevice:self texture:texture descriptor:descriptor usage:told];
	if (memoryless && made != nil) [made darwinKeepMemoryAs:shape];
	if (swizzled) [made darwinSetSwizzle:swizzle];
	if (made != nil && [descriptor textureType] == MTLTextureType2DMultisample && hm_target_samples([descriptor sampleCount]) != [descriptor sampleCount]) {
		[made darwinAskedSamples:[descriptor sampleCount]];
	}
	return made;
}

/* An IOSurface is the window server's memory, and what CAMetalLayer makes its drawables of: the texture is the
 * surface's own pixels (arcturus-engine asks the kernel for the surface's memory as a GPU buffer), so drawing into it is
 * drawing into what the compositor reads. A refusal here is LOUD and named, never a quiet nil: the earlier plug-in's
 * nil became a drawable with a nil texture that CoreAnimation asserted on somewhere else. */
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
	HM_MAIN_TIMED("newTextureWithDescriptor:iosurface:");
	if (hm_timeline_texture() && descriptor != nil && [descriptor width] * [descriptor height] >= 500000) {
		hm_print("timeline: a texture of %lux%lu, format %lu, usage %#lx, over surface %u\n", (unsigned long)[descriptor width],
			 (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat], (unsigned long)[descriptor usage],
			 surface != NULL ? IOSurfaceGetID(surface) : 0);
	}
	/* (and with metal_ubwc_rt=1 and metal_fps: a large render target over a surface, which is never compressed, the first 6) */
	static unsigned surfaceSaid;
	if (hm_compress_rt_ok() && hm_fps_on() && surfaceSaid < 6 && descriptor != nil && ([descriptor usage] & MTLTextureUsageRenderTarget) != 0 &&
	    [descriptor width] * [descriptor height] >= 65536) {
		surfaceSaid++;
		hm_print("a render target over surface %u: %lux%lu, format %lu, usage %#lx\n", surface != NULL ? IOSurfaceGetID(surface) : 0,
			 (unsigned long)[descriptor width], (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat],
			 (unsigned long)[descriptor usage]);
	}
	MTLTextureUsage usage;
	arcturus_engine_texture *texture;
	ArcturusTexture *t;

	/* The kernel hands the surface's memory to the GPU by its ID (arcturus-engine: Texture::wrapSurface), so the texture's
	 * rows are the surface's: what the display or another process reads is what is drawn. Only the descriptor's shape is
	 * checked here; the rows, the FourCC against the format and the size are arcturus-engine's to judge, by name. */
	if (descriptor == nil || ![descriptor isKindOfClass:[MTLTextureDescriptor class]] || surface == NULL) {
		return hm_refuse_texture(@"an IOSurface texture needs an MTLTextureDescriptor and a surface");
	}
	if ([descriptor textureType] != MTLTextureType2D || [descriptor mipmapLevelCount] != 1 || [descriptor sampleCount] != 1 ||
	    [descriptor arrayLength] != 1) {
		return hm_refuse_texture([NSString stringWithFormat:@"an IOSurface texture of type %lu, %lu levels, %lu samples, %lu slices: a "
							    "single-level 2D texture is what a surface takes", (unsigned long)[descriptor textureType],
							    (unsigned long)[descriptor mipmapLevelCount], (unsigned long)[descriptor sampleCount],
							    (unsigned long)[descriptor arrayLength]]);
	}
	usage = [descriptor usage];
	if (usage == MTLTextureUsageUnknown) {
		usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
	}
	usage &= MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
	/*
	 * A framebuffer with a rotation (MTLTextureDescriptor's private -rotation, 1 to 3 quarter turns): backboardd makes
	 * one when an application turns the screen, a 2436 x 1125 texture over the 1125 x 2436 display surface, and draws
	 * it landscape whatever the device answers for render target rotation. The RB writes rows as they lie, so it draws
	 * into a texture of its own of the descriptor's size, kept with the surface's texture so that a pass loading the
	 * last frame finds it there, and the 2D engine lays it into the surface turned (-darwinTurnInto:, at the command
	 * buffer's commit).
	 */
	{
		const NSUInteger rotation = [descriptor respondsToSelector:sel_getUid("rotation")] ?
						    ((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_getUid("rotation")) : 0;

		if (rotation >= 1 && rotation <= 3 && IOSurfaceGetPlaneCount(surface) <= 1 && plane == 0) {
			const BOOL quarter = rotation != 2;
			const size_t sw = IOSurfaceGetWidth(surface), sh = IOSurfaceGetHeight(surface);

			if (quarter ? ([descriptor width] == sh && [descriptor height] == sw) : ([descriptor width] == sw && [descriptor height] == sh)) {
				arcturus_engine_texture *upright = arcturus_engine_texture_new_iosurface(_gpu, IOSurfaceGetID(surface), 0, (unsigned)[descriptor pixelFormat],
												   (unsigned)sw, (unsigned)sh,
												   (unsigned)(MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget));
				arcturus_engine_texture *drawn = upright == NULL ? NULL :
							      arcturus_engine_texture_new_levels(_gpu, 2, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
											      (unsigned)[descriptor height], 1,
											      (unsigned)(MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget));

				if (drawn != NULL) {
					HM_ONCE("a framebuffer turned by rotation %lu over IOSurface %u (%zux%zu) is drawn %lux%lu and turned into the "
						"surface by the 2D engine at each commit\n", (unsigned long)rotation, IOSurfaceGetID(surface), sw, sh,
						(unsigned long)[descriptor width], (unsigned long)[descriptor height]);
					t = [[ArcturusTexture alloc] initWithDarwinDevice:self texture:drawn descriptor:descriptor
										       usage:MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget];
					[t darwinSetIOSurface:surface plane:0];
					/* Metal's rotation n is the 2D engine's a6xx_rotation n (a guess the display settles: see the
					 * screenshots of a turned screen) */
					[t darwinSetTurned:upright rotation:(unsigned)rotation];
					return t;
				}
				if (upright != NULL) {
					arcturus_engine_texture_free(upright);
				}
			}
		}
	}
	/*
	 * One plane of a surface of several as a plain texture: an R8 view of a '420f' surface's luma, an RG8 one of its
	 * chroma -- what a kernel writes a frame through (PosterBoard's, over a 1024x2048 '420f': refused as "2 planes" until
	 * 30.11). The plane where the surface's own description puts it, at the GPU's alignment or refused by name. (The
	 * private two-plane formats, 500 and 540, below: both planes as one texture, sampled.)
	 */
	if (IOSurfaceGetPlaneCount(surface) > 1 && plane < IOSurfaceGetPlaneCount(surface) && [descriptor pixelFormat] != 500 &&
	    [descriptor pixelFormat] != 540) {
		const uint8_t *base = IOSurfaceGetBaseAddress(surface), *at = IOSurfaceGetBaseAddressOfPlane(surface, plane);
		arcturus_engine_texture *one = base != NULL && at != NULL && at >= base ?
			arcturus_engine_texture_new_iosurface_plane(_gpu, IOSurfaceGetID(surface), (unsigned)[descriptor pixelFormat],
								 (unsigned)[descriptor width], (unsigned)[descriptor height], (unsigned)usage,
								 (uint64_t)(at - base), (unsigned)IOSurfaceGetBytesPerRowOfPlane(surface, plane),
								 (unsigned)IOSurfaceGetWidthOfPlane(surface, plane),
								 (unsigned)IOSurfaceGetHeightOfPlane(surface, plane),
								 (unsigned)IOSurfaceGetBytesPerElementOfPlane(surface, plane)) : NULL;

		if (one == NULL) {
			return hm_refuse_texture([NSString stringWithFormat:@"plane %lu of IOSurface %u ('%c%c%c%c', %zu planes) as format %lu: %s",
								    (unsigned long)plane, IOSurfaceGetID(surface),
								    (char)(IOSurfaceGetPixelFormat(surface) >> 24), (char)(IOSurfaceGetPixelFormat(surface) >> 16),
								    (char)(IOSurfaceGetPixelFormat(surface) >> 8), (char)IOSurfaceGetPixelFormat(surface),
								    IOSurfaceGetPlaneCount(surface), (unsigned long)[descriptor pixelFormat],
								    base == NULL || at == NULL ? "the surface has no address for the plane" : arcturus_engine_error()]);
		}
		HM_ONCE("a texture over plane %lu of a surface of %zu planes ('%c%c%c%c'), format %lu: the plane's rows as they lie\n",
			(unsigned long)plane, IOSurfaceGetPlaneCount(surface), (char)(IOSurfaceGetPixelFormat(surface) >> 24),
			(char)(IOSurfaceGetPixelFormat(surface) >> 16), (char)(IOSurfaceGetPixelFormat(surface) >> 8),
			(char)IOSurfaceGetPixelFormat(surface), (unsigned long)[descriptor pixelFormat]);
		t = [[ArcturusTexture alloc] initWithDarwinDevice:self texture:one descriptor:descriptor usage:usage];
		[t darwinSetIOSurface:surface plane:plane];
		return t;
	}
	if (([descriptor pixelFormat] == 500 || [descriptor pixelFormat] == 540) && IOSurfaceGetPlaneCount(surface) == 2 && plane == 0) {
		/* (the copy is converted pixel for pixel out of the luma plane: none past it) */
		if ([descriptor width] > IOSurfaceGetWidthOfPlane(surface, 0) || [descriptor height] > IOSurfaceGetHeightOfPlane(surface, 0)) {
			return hm_refuse_texture([NSString stringWithFormat:@"%lux%lu over IOSurface %u, whose first plane is %zux%zu",
							    (unsigned long)[descriptor width], (unsigned long)[descriptor height], IOSurfaceGetID(surface),
							    IOSurfaceGetWidthOfPlane(surface, 0), IOSurfaceGetHeightOfPlane(surface, 0)]);
		}
		/* the private two-plane formats a decoded picture is sampled through, read and never drawn into: 500,
		 * CoreAnimation's for a photo, sampled as RGB; and 540 (MTLPixelFormatRGB8_420_2P by the descriptor's own
		 * description), VideoToolbox's for the live wallpaper's 512x512 '420f' frames, sampled as the planes'
		 * own values (-darwinConvertYCbCr) */
		/* as an RGBA8 copy converted from the planes (-darwinShadowYCbCr:): the texture unit here does not convert
		 * as Apple's does */
		/* (compressed where it is large enough, as hm_compress decides for a texture of its own: the copy is sampled
		 * and only ever written through replace, and SpringBoard's heavy frames read a 1105x1160 one most after the
		 * wallpaper) */
		arcturus_engine_texture *copy = NULL;
		if (hm_compress_ok() && [descriptor width] * [descriptor height] >= 65536) {
			copy = arcturus_engine_texture_new_compressed(_gpu, 70, (unsigned)[descriptor width], (unsigned)[descriptor height],
								   (unsigned)MTLTextureUsageShaderRead);
		}
		if (copy == NULL) {
			copy = arcturus_engine_texture_new_levels(_gpu, 2, 70, (unsigned)[descriptor width], (unsigned)[descriptor height], 1,
								(unsigned)MTLTextureUsageShaderRead);
		}
		if (copy == NULL) {
			return hm_refuse_texture([NSString stringWithFormat:@"a %lux%lu RGBA8 copy of a two-plane surface: %s",
							    (unsigned long)[descriptor width], (unsigned long)[descriptor height], arcturus_engine_error()]);
		}
		HM_ONCE("a two-plane YCbCr surface sampled as format %lu is read through an RGBA8 copy converted from it, made again "
			"when the surface changes\n", (unsigned long)[descriptor pixelFormat]);
		t = [[ArcturusTexture alloc] initWithDarwinDevice:self texture:copy descriptor:descriptor usage:MTLTextureUsageShaderRead];
		[t darwinShadowYCbCr:surface format:[descriptor pixelFormat]];
		return t;
	} else {
		/* A surface is drawn into whatever usage its texture was asked with: CoreAnimation renders a material's
		 * snapshot (the App Library's blurred wallpaper) into a texture it made with ShaderRead alone, and Apple's
		 * driver does not hold it to the usage. A surface's rows are linear, so a render target costs nothing here;
		 * one is added wherever the core takes it for the format, and the usage asked for is the fallback. */
		texture = NULL;
		if ((usage & MTLTextureUsageRenderTarget) == 0) {
			texture = arcturus_engine_texture_new_iosurface(_gpu, IOSurfaceGetID(surface), (unsigned)plane, (unsigned)[descriptor pixelFormat],
								     (unsigned)[descriptor width], (unsigned)[descriptor height],
								     (unsigned)(usage | MTLTextureUsageRenderTarget));
			if (texture != NULL) {
				usage |= MTLTextureUsageRenderTarget;
			}
		}
		if (texture == NULL) {
			texture = arcturus_engine_texture_new_iosurface(_gpu, IOSurfaceGetID(surface), (unsigned)plane, (unsigned)[descriptor pixelFormat],
								     (unsigned)[descriptor width], (unsigned)[descriptor height], (unsigned)usage);
		}
	}
	if (texture == NULL && hm_surface_holds(surface, descriptor) && IOSurfaceGetPlaneCount(surface) <= 1 && IOSurfaceGetBytesPerRow(surface) % 64 != 0 &&
	    ([descriptor usage] == MTLTextureUsageUnknown ||
	     ([descriptor usage] & ~MTLTextureUsagePixelFormatView & ~MTLTextureUsageShaderRead & ~MTLTextureUsageRenderTarget &
	      ~MTLTextureUsageShaderWrite) == 0) &&
	    plane == 0) {
		/* rows the GPU cannot take where they lie: a copy of them (-darwinShadow:), made again when the surface
		 * changes. Whatever writes the copy -- a kernel, or a pass drawing into it, which backboardd does with the
		 * App Library's snapshot (4512-byte rows) whatever usage it asked for -- goes back into the surface when its
		 * command buffer completes (-darwinWriteBackShadow); a render target is given wherever the format takes one,
		 * as over an aligned surface above */
		const MTLTextureUsage writes = [descriptor usage] & MTLTextureUsageShaderWrite;
		MTLTextureUsage copyUsage = MTLTextureUsageShaderRead | writes | MTLTextureUsageRenderTarget;
		arcturus_engine_texture *copy = arcturus_engine_texture_new_levels(_gpu, 2, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
									     (unsigned)[descriptor height], 1, (unsigned)copyUsage);

		if (copy == NULL) {
			copyUsage = MTLTextureUsageShaderRead | writes;
			copy = arcturus_engine_texture_new_levels(_gpu, 2, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
							       (unsigned)[descriptor height], 1, (unsigned)copyUsage);
		}
		if (copy != NULL) {
			HM_ONCE("a texture over an IOSurface of rows the GPU cannot take (%zu bytes) is a copy of them, made again when the "
				"surface changes\n", IOSurfaceGetBytesPerRow(surface));
			t = [[ArcturusTexture alloc] initWithDarwinDevice:self texture:copy descriptor:descriptor usage:copyUsage];
			[t darwinShadow:surface];
			return t;
		}
	}
	if (texture == NULL) {
		/* what the surface is, beside the core's sentence: a format the core does not take is most often a layout of
		 * the surface's (a FourCC and its planes) that it has not been taught, and these are what teach it */
		OSType fourcc = IOSurfaceGetPixelFormat(surface);
		size_t planes = IOSurfaceGetPlaneCount(surface);
		char shape[160];

		snprintf(shape, sizeof(shape), "'%c%c%c%c', %zux%zu, %zu rows of %zu bytes, %zu plane(s)", (char)(fourcc >> 24), (char)(fourcc >> 16),
			 (char)(fourcc >> 8), (char)fourcc, IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface), IOSurfaceGetHeight(surface),
			 IOSurfaceGetBytesPerRow(surface), planes);
		if (planes > 1) {
			size_t l = strlen(shape);

			snprintf(shape + l, sizeof(shape) - l, "; plane 1 %zux%zu, rows of %zu bytes", IOSurfaceGetWidthOfPlane(surface, 1),
				 IOSurfaceGetHeightOfPlane(surface, 1), IOSurfaceGetBytesPerRowOfPlane(surface, 1));
		}
		/* and the pixel format by Metal's own name for it: the private ones (500 and up) are numbered nowhere public,
		 * and the descriptor's description is the one place the system names them */
		NSString *named = @"";
		for (NSString *line in [[descriptor description] componentsSeparatedByString:@"\n"]) {
			if ([line rangeOfString:@"pixelFormat"].location != NSNotFound) {
				named = [line stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
				break;
			}
		}
		const unsigned long rotation = [descriptor respondsToSelector:sel_getUid("rotation")] ?
						   ((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_getUid("rotation")) : 0;
		return hm_refuse_texture([NSString stringWithFormat:@"over IOSurface %u (%s), plane %lu, usage %#lx, %@, rotation %lu: %s",
								    IOSurfaceGetID(surface), shape, (unsigned long)plane, (unsigned long)[descriptor usage], named,
								    rotation, arcturus_engine_error()]);
	}
	/*
	 * A ten-bit view (RGB10A2Unorm, BGR10A2Unorm) of a surface asked for as 'w30r', which the kernel made BGRA and marked
	 * (MiniIOSurface.cpp, DarwinAskedPixelFormat): the pixels are what the surface's maker wrote, ten bits a colour and
	 * two bits of padding, and VideoToolbox reads them so -- the padding as alpha, zero, and its pictures came out
	 * transparent. On Apple's GPU the surface keeps its FourCC and its driver reads no alpha in it; here the view reads
	 * alpha as one (a swizzle, which reads alone see: what is drawn into the surface is drawn as it is).
	 */
	if (([descriptor pixelFormat] == MTLPixelFormatRGB10A2Unorm || [descriptor pixelFormat] == MTLPixelFormatBGR10A2Unorm) && plane == 0) {
		CFTypeRef asked = IOSurfaceCopyValue(surface, CFSTR("DarwinAskedPixelFormat"));
		uint32_t four = 0;

		if (asked != NULL && CFGetTypeID(asked) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)asked, kCFNumberSInt32Type, &four);
		}
		if (asked != NULL) {
			CFRelease(asked);
		}
		if (four == 'w30r' || four == 'w30R') {
			arcturus_engine_texture *opaque = arcturus_engine_texture_new_swizzled(texture, MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
											  MTLTextureSwizzleBlue, MTLTextureSwizzleOne);

			if (opaque != NULL) {
				HM_ONCE("a ten-bit view of a surface asked for as '%c%c%c%c' reads alpha as one: its two top bits are padding\n",
					(char)(four >> 24), (char)(four >> 16), (char)(four >> 8), (char)four);
				arcturus_engine_texture_free(texture);
				texture = opaque;
			}
		}
	}
	t = [[ArcturusTexture alloc] initWithDarwinDevice:self texture:texture descriptor:descriptor usage:usage];
	[t darwinSetIOSurface:surface plane:plane];
	return t;
}

@end

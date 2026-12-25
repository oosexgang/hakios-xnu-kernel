/*
 * ArcturusEngine: the Metal plug-in of darwin, over the C interface of arcturus-engine.
 *
 * Metal.framework finds a GPU by reading MetalPluginName and MetalPluginClassName off the IOAcceleratorES service
 * (docs: the kernel's IOAcceleratorES::setProperties, behind boot-arg metal=1), opens
 * /System/Library/Extensions/<name>.bundle with NSBundle, takes the class the second property names and sends it
 * -initWithAcceleratorPort:. That object is the device; everything Metal does afterwards it does by sending that object
 * and the objects it hands out the selectors of its protocols. The files of this directory are those objects,
 * a file a part; this header has what they share: the private classes of Metal they stand on, their own classes, and what
 * the parts use of one another. The GPU work itself -- memory,
 * the compiler, command buffers, the ring -- is arcturus-engine's (include/arcturus-engine/arcturus_engine.h), linked in as a
 * static library; nothing here touches a register or a packet.
 *
 * It began as vcvkk's plug-in (github.com/vcvkk/darwin-redwood, branch darwin-workspace, userland/src/ArcturusEngine.m
 * at eb9fdf5), the one that serves CoreAnimation's window server. This tree added CoreAnimation's shaders chosen by pipeline
 * (shaders.m), QuartzCore's pipeline library given a default.metallib, stand-ins for functions the library lacks (library.m),
 * and the device shown to the window server alone (options.m; metal_all=1: all). The library it needs comes from
 * tools/ca-metallib.py.
 *
 * What is written here is written against MEASUREMENTS, taken with an earlier Gallium-based plug-in on the same
 * phone (iOS 16.5, Metal 306.6.4). Each one is a thing that aborted a process before it was known:
 *
 *   - the device class subclasses Metal's private _MTLDevice DIRECTLY. The symbol _OBJC_CLASS_$__MTLDevice links
 *     because IOGPU.framework imports it; IOGPUMetalDevice, the class Apple's own driver subclasses, cannot be used
 *     because its init opens the accelerator with IOServiceOpen type 1, which this kernel refuses.
 *   - the contract MTLAddDevice puts on that object is FOUR methods and one protocol: -initWithAcceleratorPort: not
 *     nil, -featureProfile (0 is the lowest value whose limits table fills; 2, 3 and 10-12 abort inside Apple's
 *     initLimits), -maxBufferLength non-zero, -supportsVertexAmplificationCount:, and conformance to <MTLDeviceSPI>,
 *     which is private, requires 337 methods and is declared here at metal with class_addProtocol. Both
 *     conformsToProtocol: checks in MTLAddDevice are asserts: a class without the protocol does not get a nil, it
 *     gets abort(), and a daemon that aborts is restarted by launchd (88 crashes in 100 s, measured).
 *   - Apple's own ivars are never laid out here: the few that have to be touched are found BY NAME with
 *     class_getInstanceVariable, in the Metal this code is actually running against.
 *   - -[_MTLCommandQueue initWithDevice:descriptor:] and -[_MTLComputePipelineState
 *     initWithDevice:pipelineStateDescriptor:] assert a non-nil descriptor; the first version of each in the earlier
 *     plug-in passed nil and was killed by it.
 *   - -[_MTLCommandBuffer initWithQueue:retainedReferences:synchronousDebugMode:] waits on the queue's 64-slot
 *     semaphore, and nothing in Metal signals it for a driver that does its own completion: the 65th -commandBuffer
 *     blocked for four minutes. The slot is given back here when the command buffer completes.
 *   - -[_MTLCommandEncoder initWithCommandBuffer:] retains the command buffer and -endEncoding is the only thing that
 *     releases it; -[_MTLCommandEncoder dealloc] aborts with "Command encoder released without endEncoding" (43 times
 *     in one boot). Every -endEncoding here calls super.
 *   - -commitWithDeadline: is an abstract method of _MTLCommandBuffer (its body is doesNotRecognizeSelector:), so it
 *     has to be overridden; so is -setThreadgroupPackingDisabled: of _MTLCommandEncoder.
 *   - -[_MTLDevice compiler] is a nil-stub and both pipeline entry points route through it, so a driver that leaves
 *     them alone gets nil and no reason. Metal parses .metallib containers itself (newLibraryWithData: asks the driver
 *     nothing) and the function's AIR is one call away: -[_MTLFunction bitcodeData] (<MTLFunctionSPI>) returns the
 *     function's module in LLVM's 0x0B17C0DE wrapper, the same bytes arcturus-engine's own reader finds (checked by
 *     checksum on every function of a system library). So the pipeline-state entry points are overridden, as Apple's
 *     own AGX driver overrides them, and the bitcode goes to arcturus_engine_kernel_compile_bitcode.
 *   - -targetDeviceInfo is a nil-stub of _MTLDevice that respondsToSelector: says yes to, and its one caller
 *     (QuartzCore asking for its precompiled pipeline library) dereferences the answer: 44 crashes in one boot. It is
 *     answered with a real struct, as Apple's own branch for a device that does not respond would fill one.
 *   - rendering (read off the shared cache of this image, 20F66, with the earlier work's tools): the render pipeline
 *     state's base class is _MTLRenderPipelineState, whose designated initialiser -initWithDevice:pipelineStateDescriptor:
 *     (0x181a294dc) opens the tests context "Render Pipeline Descriptor Validation", asserts "device must not be
 *     nil." / "device is not a MTLDevice." / "desc must not be nil." / "desc is not a MTLRenderPipelineDescriptor." and
 *     one rule about tessellationFactorScaleEnabled with indirect command buffers, then reads label (copied),
 *     supportIndirectCommandBuffers, textureWriteRoundingMode, meshFunction and, with one, the two mesh threadgroup
 *     limits -- and NOT the vertex or fragment function, the colour attachments, the vertex descriptor or the sample
 *     counts. Every one of those is this plug-in's to read, so the pipeline is validated here before super sees the
 *     descriptor (the context's end is the abort of the sampler lesson). There is no _MTLRenderCommandEncoder: Apple's
 *     render encoder descends from _MTLCommandEncoder through IOGPUMetalCommandEncoder, so the plug-in's descends from
 *     _MTLCommandEncoder directly, as the compute one does; -[_MTLCommandBuffer renderCommandEncoderWithDescriptor:]
 *     does not exist (the selector is the public protocol's and the driver's command buffer answers it, as
 *     AGXA11FamilyCommandBuffer does), and -[IOGPUMetalRenderCommandEncoder initWithCommandBuffer:descriptor:] drops
 *     the pass descriptor: the attachments are read here, in full, and nothing of Metal's reads them again.
 *
 * And one rule that is a measurement too: EVERYTHING THE PLUG-IN DOES NOT IMPLEMENT REFUSES OUT LOUD. Of the 563
 * methods the earlier plug-in grew, 181 answered nil, zero or nothing without a line anywhere, and a nil without a
 * line was the failure mode that cost the most boots: a blit encoder answering nil silently hid that the window
 * server asked for a texture copy in every boot anybody had read. So every selector a Metal protocol declares and this
 * plug-in does not answer goes through -forwardInvocation: (hm_forward, refuse.m), which prints the selector, the class and
 * the caller once (then on powers of two, with the count) and returns zeros, which is what Metal's own nil-stubs
 * return; a selector no protocol declares prints the same line and then raises, which is what Metal's own abstract
 * methods do. Nil-stubs INHERITED from Metal's base classes stay silent -- the metal cannot tell them from a real
 * method, and only reading the cache can (the private tree's userland/components/metal/tools/metal/absmeth.py did) -- which is why the ones
 * known to matter are overridden by name here.
 *
 * Every line carries the process it was written by: a driver is a library, several Metal clients may be alive in one
 * boot, and a refusal nobody can attribute is half a refusal. Manual reference counting throughout (no ARC): the plug-in
 * sends objc_msgSend by hand and installs protocols at metal, and the private base classes are declared by name
 * only, nothing of their layout.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#import <Foundation/Foundation.h>
#include <sys/sysctl.h>
#include <sys/stat.h>
#include <fcntl.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <execinfo.h>
#include <ptrauth.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <unistd.h>

#include "arcturus-engine/arcturus_engine.h"
#include "../ca_paths.h"
#include "../ca_quads.h"

#pragma GCC visibility push(hidden)

/* a sentence that is true every time and says nothing new after the first */
#define HM_ONCE(...)							\
	do {								\
		static BOOL hm_said_;					\
									\
		if (!hm_said_) {					\
			hm_said_ = YES;					\
			hm_print(__VA_ARGS__);				\
		}							\
	} while (0)

/* The three methods every class of this file carries. -methodSignatureForSelector: asks super first so that a method
 * that exists is never forwarded; -doesNotRecognizeSelector: prints before super raises, so that the exception's
 * sentence -- which names the RECEIVER and reads exactly like a missing method -- has a line beside it that names the
 * sender. */
#define HM_REFUSES_OUT_LOUD								\
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel			\
{										\
	NSMethodSignature *s = [super methodSignatureForSelector:sel];		\
										\
	return s != nil ? s : hm_signature([self class], sel);			\
}										\
- (void)forwardInvocation:(NSInvocation *)invocation				\
{										\
	hm_forward(self, invocation);						\
}										\
- (void)doesNotRecognizeSelector:(SEL)sel					\
{										\
	hm_refusal(self, sel, "is declared by no protocol in this process and "	\
		   "implemented by nothing in its class chain; it raises");	\
	[super doesNotRecognizeSelector:sel];					\
}

/* what the map of CoreAnimation's path mask did (hm_mask_*, ca_paths.h), for metal_fps's lines: path_blit and path_clear
 * cut (into how many rectangles), left out, drawn as they came; and how often something it cannot follow marked every
 * column, the last by which program */
struct hm_paths_stat {
	unsigned cut, rects, left, asIs, fills;
	char fillBy[96];
};

/*
 * (metal_fps, a process other than the window server) a call into this plug-in on the main thread that took 16 ms or
 * more -- a frame at 60 Hz -- said with its name, how long and when it began, in microseconds of mach_absolute_time as
 * the "tl:" lines are (inject_sb.c: tl: a, SpringBoard's main-loop turns): "main-slow: WHAT took N ms from US". A
 * turn of SpringBoard's over 100 ms with such a line inside it is this plug-in's; one without, somebody else's
 * (waitstack=sbfull and userland/darwin/tools/sbtree.py for what that was). HM_MAIN_TIMED("name") at the top of a method.
 */
struct hm_main_timed {
	const char *what;
	uint64_t began;                 /* us; 0: not timed (not the main thread, or metal_fps off) */
};

#define HM_MAIN_TIMED(name) \
	struct hm_main_timed hm_timed_ __attribute__((cleanup(hm_main_timed_end), unused)) = { (name), hm_main_timed_begin() }

/* --- the private base classes, by name only ---------------------------------------------------------------- */

/* The designated initialisers are the ones Apple's own driver sends to super (IOGPUMetalCommandQueue,
 * IOGPUMetalCommandEncoder, AGXA11FamilyComputePipeline), read out of the cache by the earlier work; nothing of any
 * layout is declared. */
@interface _MTLDevice : NSObject
- (instancetype)init;
@end

@interface _MTLObjectWithLabel : NSObject
- (instancetype)init;
- (NSString *)label;   /* the base's own: ivar _label under _labelLock */
- (void)setLabel:(NSString *)label;
@end

@interface _MTLResource : _MTLObjectWithLabel
@end

@interface _MTLCommandQueue : _MTLObjectWithLabel
- (instancetype)initWithDevice:(id)device descriptor:(id)descriptor;
- (NSUInteger)maxCommandBufferCount;
@end

@interface _MTLCommandBuffer : _MTLObjectWithLabel
- (instancetype)initWithQueue:(id)queue retainedReferences:(BOOL)retained synchronousDebugMode:(BOOL)synchronous;
@end

@interface _MTLCommandEncoder : _MTLObjectWithLabel
- (instancetype)initWithCommandBuffer:(id)commandBuffer;
- (void)endEncoding;
@end

@interface _MTLComputePipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
@end

/* The render pipeline state's base (what AGXA11FamilyRenderPipeline sends to super). It answers <MTLRenderPipelineState>
 * itself: -label and -device are ivars its initialiser fills, -gpuResourceID is -gpuHandle is the resourceIndex ivar,
 * and allocatedSize, imageblockSampleLength, imageblockMemoryLengthForDimensions:, maxTotalThreadsPerThreadgroup and
 * uniqueIdentifier are nil-stubs (userland/components/metal/tools/metal/absmeth.py over the class: 65 selectors, 5 nil-stubs, 21 ivars). The
 * initialiser asserts a non-nil _MTLDevice and a non-nil MTLRenderPipelineDescriptor (see the header) and reads six
 * properties none of which is a function or an attachment, so what is handed to it has been checked here first. */
@interface _MTLRenderPipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
@end

/* The sampler HAS a base class (ivars _device, _label, _pixelFormat, _resourceIndex, _gpuAddress; it answers its whole
 * protocol itself), and its designated initialiser -- what AGXA11FamilySampler sends to super -- VALIDATES: it opens Metal's
 * "New Sampler State Validation" context and records "device must not be nil.", "desc must not be nil.", "desc is not a
 * MTLSamplerDescriptor.", "filter is not a valid MTLSamplerMinMagFilter." (minFilter, magFilter, mipFilter each < 3),
 * "addressMode is not a valid MTLSamplerAddressMode." (s, t, r each < 7), the border colour (< 4) and the compare function;
 * the context's end is _MTLReportFailure, which aborts the process (the frame the earlier plug-in read as
 * _MTLReportFailure.cold.1 above abort). So every one of those is checked HERE before super is given the descriptor. */
@interface _MTLSamplerState : NSObject
- (instancetype)initWithDevice:(id)device samplerDescriptor:(id)descriptor;
@end

/*
 * The one struct Metal reads out of a device by raw pointer. Name and field types are Apple's own, from the type
 * encoding MTLDeviceSPI records for -targetDeviceInfo (r^{MTLTargetDeviceArch=QI*}16@0:8); which field means what was
 * read off its readers: +0x08 pairs with 1 into a pipeline cache version, +0x10 is formatted into
 * "<pipelinelib>/pipelines.%s" and must be a C string, +0x00 is read by nothing on that path.
 */
struct MTLTargetDeviceArch {
	uint64_t target;
	uint32_t version;
	char *name;
};

_Static_assert(sizeof(struct MTLTargetDeviceArch) == 24 && __builtin_offsetof(struct MTLTargetDeviceArch, version) == 8 &&
	       __builtin_offsetof(struct MTLTargetDeviceArch, name) == 16, "Metal reads the name at +0x10 and the version at +0x8");

/* Metal's buffer table has 31 entries per stage (profile 0's maxVertexBuffers); the compute encoder's is the same size */
#define HM_MAX_BUFFERS 31
/* The texture and sampler tables: 128 and 16 are what Apple's AIR modules declare for this phone (air.max_textures 128,
 * air.max_samplers 16 in every .metallib of the image) and what profile 0 gives samplers (16). arcturus-engine serves the
 * first 16 texture indices (kernel.hpp: kMaxTextureSlots) and refuses a kernel declaring one beyond that by name at
 * dispatch; the encoder keeps Metal's full table so that a binding past 16 is stored, not dropped, and the dispatch says why. */
#define HM_MAX_TEXTURES 128
#define HM_MAX_SAMPLERS 16

/* --- the classes ------------------------------------------------------------------------------------------- */

@class ArcturusCommandQueue;
@class ArcturusCommandBuffer;

/* _MTLDevice answers this one itself (it sends the source to MTLCompilerService); the SDK's headers do not say so */
@interface _MTLDevice (ArcturusSource)
- (id)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error;
@end

/* and this one (MTLPipelineLibraryBuilder::newLibraryWithFile), reading the .pipelinelib directory */
@interface _MTLDevice (ArcturusPipelineLibrary)
- (id)newPipelineLibraryWithFilePath:(NSString *)path error:(NSError **)error;
@end

@interface ArcturusDevice : _MTLDevice {
	io_service_t _acceleratorService;        /* the IOAcceleratorES service Metal handed us */
	arcturus_engine_device *_gpu;               /* arcturus-engine's device: the kernel's DarwinGPU client */
	struct MTLTargetDeviceArch _target;      /* answered by pointer: see -targetDeviceInfo */
	char _targetName[96];                    /* the bytes _target.name points at, inside the object */
	id _architecture;                        /* iOS 26 and later: -targetDeviceArchitecture's object, made once */
	NSString *_name;
}
- (arcturus_engine_device *)darwinDevice;
@end

@interface ArcturusDevice (ArcturusTextures)
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor;
@end

/* a resource's part of the heap it was made from: the heap, held for as long as the resource is, and the bytes of its
 * budget that go back to it when the resource goes, or before that when it is made aliasable */
@class ArcturusHeap;
struct hm_heap_part {
	ArcturusHeap *heap;
	NSUInteger offset, size;
	BOOL aliasable;
};
void hm_heap_part_alias(struct hm_heap_part *part);
void hm_heap_part_end(struct hm_heap_part *part);

@interface ArcturusBuffer : _MTLResource {
	struct hm_heap_part _part;
	ArcturusDevice *_device;
	arcturus_engine_buffer *_buffer;
	/* a no-copy buffer's own pages and the block Metal promises to call when the buffer goes (see
	 * -newBufferWithBytesNoCopy:...) */
	void (^_deallocator)(void *, NSUInteger);
	void *_callerBytes;
	NSUInteger _callerLength;
}
- (instancetype)initWithDarwinDevice:(ArcturusDevice *)device length:(NSUInteger)length;
- (instancetype)initWithDarwinDevice:(ArcturusDevice *)device length:(NSUInteger)length zero:(BOOL)zero;
- (void)darwinSetDeallocator:(void (^)(void *, NSUInteger))deallocator bytes:(void *)bytes length:(NSUInteger)length;
- (arcturus_engine_buffer *)darwinBuffer;
- (void)darwinSetHeapPart:(struct hm_heap_part)part;
- (void *)contents;
@end

/*
 * A texture: arcturus-engine's, one 2D level in GPU memory of its own, laid out as the GPU reads it (linear rows of
 * -bufferBytesPerRow bytes). Metal has no _MTLTexture base class to inherit from -- Apple's chain is AGXTexture :
 * IOGPUMetalTexture : IOGPUMetalResource : _MTLResource, and IOGPU never loads here -- so the class subclasses _MTLResource
 * directly and declares <MTLTexture>, <MTLTextureSPI>, <MTLTextureImplementation> and <MTLResourceSPI> at +load, the road
 * the other classes take. Metal reads no ivar of a texture: every fact about one is asked by selector, which is why every
 * member of those protocols that has a value here answers it below and none is left to the catch-all's zeros -- a width of
 * zero, pixel format 0 (Invalid), a swizzle of four zeros (every channel reads 0) and NO to isComplete would each be
 * wrong without a word.
 */
@interface ArcturusTexture : _MTLResource {
	struct hm_heap_part _part;
	ArcturusDevice *_device;
	arcturus_engine_texture *_texture;
	MTLTextureUsage _usage;             /* what arcturus-engine was given: ShaderRead, ShaderWrite, or both */
	MTLResourceOptions _askedOptions;   /* the descriptor's, for -unfilteredResourceOptions; what was GIVEN is shared memory */
	BOOL _memoryless;                   /* asked for with MTLStorageModeMemoryless: nothing of it is kept past a pass */
	BOOL _poolable;                     /* ... and made by arcturus_engine_texture_new_levels: its memory goes to hm_memoryless_give */
	unsigned _shape[5];                 /* ... its type, format, width, height and levels there */
	BOOL _allowGPUOptimizedContents;    /* the descriptor's word; the layout is linear either way */
	uint64_t _uniqueIdentifier;         /* from a counter, never 0 and never the object's address: see hm_next_resource_id */
	IOSurfaceRef _iosurface;            /* the surface whose pixels the texture's rows are (retained), NULL for one of its own */
	NSUInteger _iosurfacePlane;
	BOOL _shadow;                       /* the rows are a copy of _iosurface's, refreshed when its seed moves (see below) */
	uint32_t _shadowSeed;
	uint8_t *_shadowBase;               /* ... and, for a copy something writes, the surface's rows as the copy last took them */
	arcturus_engine_texture *_turnedSurface; /* a framebuffer with a rotation: the surface itself, upright, that _texture is turned into */
	unsigned _turn;                     /* ... by this a6xx_rotation (the 2D engine's, probe "2D rotation") */
	ArcturusTexture *_parent;        /* a view: _texture is the parent's and is freed with it, not with the view... */
	BOOL _ownsView;                     /* ...unless the view names a level or slices of it: then _texture is the core's
	                                     * own view of the parent's memory (Texture::view), and is the view's to free */
	NSUInteger _parentLevel, _parentSlice;
	BOOL _swizzled;                     /* a swizzled view: _texture is the core's, read through _swizzle */
	MTLTextureSwizzleChannels _swizzle;
	void (^_deallocator)(void *, NSUInteger);   /* a no-copy texture's: its caller's bytes are given back at dealloc */
	int _ycbcr;                         /* a two-plane surface read as RGBA8 converted from it: 0 not, 1 BT.601, 2 BT.709 */
	BOOL _ycbcrFull;                    /* ... '420f' (full range) rather than '420v' (video range) */
	MTLPixelFormat _ycbcrFormat;        /* ... and the private format it was asked as (500, 540), which it answers */
	void *_deallocBytes;
	NSUInteger _deallocLength;
	NSUInteger _askedSamples;           /* a multisample texture given fewer samples than asked (hm_target_samples): what it answers */
	MTLPixelFormat _askedFormat;        /* a Depth16Unorm texture, kept as Depth32Float (hm_depth16): the format it answers */
}
- (NSUInteger)width;
- (NSUInteger)height;
- (MTLTextureUsage)usage;
- (instancetype)initWithDarwinDevice:(ArcturusDevice *)device texture:(arcturus_engine_texture *)texture
			  descriptor:(MTLTextureDescriptor *)descriptor usage:(MTLTextureUsage)usage;
- (arcturus_engine_texture *)darwinTexture;
- (void)darwinSetIOSurface:(IOSurfaceRef)surface plane:(NSUInteger)plane;
- (void)darwinShadow:(IOSurfaceRef)surface;
- (NSUInteger)darwinSlices;
- (void)darwinSetHeapPart:(struct hm_heap_part)part;
- (void)darwinSetSwizzle:(MTLTextureSwizzleChannels)swizzle;
- (BOOL)darwinIsShadow;
- (BOOL)darwinIsTurned;
- (void)darwinTurnInto:(arcturus_engine_cb *)cb;
- (void)darwinSetTurned:(arcturus_engine_texture *)surface rotation:(unsigned)rotation;
- (void)darwinWriteBackShadow;
#ifndef HM_CACHE_DIR
#define HM_CACHE_DIR  "/private/var/db/arcturus-engine-cache"     /* compiled stages, kept across boots by var_store */
#endif
/* where the small image is mounted, every path of it below: /darwin as common's mkimage26.py mounts it; a tree that mounts
 * it elsewhere says so when it builds the plug-in (-DHM_IMAGE_ROOT=...) -- with the path written out, the seed of the
 * stage cache, QuartzCore-default.metallib and the Vulkan driver were looked for where that tree had nothing */
#ifndef HM_IMAGE_ROOT
#define HM_IMAGE_ROOT "/darwin"
#endif
#define HM_CACHE_SEED HM_IMAGE_ROOT "/share/arcturus-engine-cache"     /* the same, baked into the image (read-only) */
- (void)darwinShadowYCbCr:(IOSurfaceRef)surface format:(MTLPixelFormat)format;
- (void)darwinRefreshShadow;
- (void)darwinSetDeallocator:(void (^)(void *, NSUInteger))deallocator bytes:(void *)bytes length:(NSUInteger)length;
- (unsigned)darwinStorageKind;   /* metal_fps=timeline: 0 a surface's, else 1 + its storage mode */
- (BOOL)darwinMemoryless;         /* asked for with MTLStorageModeMemoryless */
- (void)darwinKeepMemoryAs:(const unsigned *)shape;   /* its memory to hm_memoryless_give at dealloc, as a texture of SHAPE */
- (void)darwinAskedSamples:(NSUInteger)count;   /* a multisample texture given fewer samples (hm_target_samples): the count it answers */
- (void)darwinAskedFormat:(MTLPixelFormat)format;   /* a Depth16Unorm texture kept as Depth32Float: the format it answers */
@end

/* A sampler state: arcturus-engine's four TEX_SAMP words, computed once from the descriptor, under Metal's own base class
 * (which keeps the device, the label and the pixel format and answers <MTLSamplerState> itself). The ivar names are
 * prefixed so that none can shadow the base's own _device/_label/_pixelFormat/_resourceIndex/_gpuAddress. */
/* A depth/stencil state: the descriptor's depth half as arcturus-engine takes it (the compare function and the write), read
 * by this plug-in's render encoder alone. A plain object adopting <MTLDepthStencilState>: nothing in Metal's own code
 * looks inside one on this road (the encoder that binds it is ours), and _MTLDepthStencilState's initialiser is not one
 * this plug-in knows the contract of. */
/* A fence: a name for an ordering this device already keeps. Every encoder of a command buffer runs in the order it
 * was encoded and every command buffer of the queue in commit order, each dispatch and pass flushing what it wrote
 * before the next begins, so -updateFence: and -waitForFence: have nothing to add and the encoders take them as
 * no-ops. What Metal requires of the object is a device and a label. */
@interface ArcturusFence : NSObject <MTLFence> {
	id<MTLDevice> _device;
	NSString *_label;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device;
@end

/* MTLEvent and MTLSharedEvent: a 64-bit value that command buffers signal when they complete and wait for before they
 * run, and that the processor may read, set and listen to (a shared event). The GPU never touches it: this plug-in's
 * queue runs command buffers one after another, so a signal is applied when its buffer completes and a buffer that
 * waits is committed to the GPU once the value has come (ArcturusCommandBuffer). Values only rise, as Metal's do. One
 * class for both: an MTLEvent is a shared event no one shares. A handle for another process is not served. */
@interface ArcturusEvent : NSObject <MTLSharedEvent> {
	id<MTLDevice> _device;
	NSString *_label;
	uint64_t _value;                     /* under _lock */
	NSCondition *_lock;
	NSMutableArray *_listeners;          /* { value, listener, block }, under _lock */
}
- (instancetype)initWithDevice:(id<MTLDevice>)device;
- (void)darwinSignal:(uint64_t)value;
- (BOOL)darwinReached:(uint64_t)value;
- (void)darwinWaitFor:(uint64_t)value;
@end

/* A texture layout (-newTextureLayoutWithDescriptor:isHeapOrBufferBacked:): how this device wants a texture's bytes in
 * memory a client fills ahead of the texture. ImageIO's ASTCTwiddler asks for one to stage an asset catalogue's ASTC
 * image ("twiddled" into the GPU's order on an Apple GPU), and the bytes reach Metal again through
 * -newTextureWithBytesNoCopy:length:descriptor:deallocator:. Here the order is the plainest: the levels one after
 * another, each in rows of whole blocks (or pixels) packed tight -- and the no-copy texture reads exactly that, so the two
 * agree by construction. -watermark is zero, the name of the plain layout (below). */
@interface ArcturusTextureLayout : NSObject {
	unsigned _blockW, _blockH, _bytes;   /* arcturus_engine_format_block's */
	NSUInteger _width, _height, _levels;
}
- (instancetype)initWithDescriptor:(MTLTextureDescriptor *)descriptor blockW:(unsigned)bw blockH:(unsigned)bh bytes:(unsigned)bytes;
@end

/* A heap (MTLHeapTypeAutomatic): a budget of SIZE bytes that resources are made from. Every buffer and texture here is a
 * kernel allocation of its own, so one made from the heap is the device's own, counted against the budget for as long as
 * it lives. -makeAliasable takes it out of the count at once, so that the next resource has its room as on an Apple GPU;
 * the two share no memory here, which costs more of it and changes no contents anybody may read.
 * A placement heap (MTLHeapTypePlacement) is served the same way: a resource asked for at an offset is an allocation of
 * its own, checked only to fit the heap there, and nothing aliases -- more memory than Apple's, the same contents, since
 * aliasing is for reusing memory whose old contents nobody reads. CMCapture's FigMetalAllocator makes its textures so
 * (cameracaptured's preview and photographs): refused, it had no texture, and the camera's preview stayed black. */
@interface ArcturusHeap : NSObject <MTLHeap> {
	id<MTLDevice> _device;
	NSString *_label;
	MTLHeapDescriptor *_descriptor;
	NSUInteger _used;                   /* under _lock: a resource goes on whatever thread lets go of it last */
	pthread_mutex_t _lock;
}
- (instancetype)initWithDevice:(id)device descriptor:(MTLHeapDescriptor *)descriptor;
- (void)darwinGiveBack:(NSUInteger)size;
@end

/* An argument encoder (MTLArgumentEncoder) over the layout the AIR front end reads back (nir_air.h, air_argbuf): the
 * set as the struct it is in the shader, its members in order of their [[id(n)]] at their natural alignment -- a
 * descriptor eight bytes (a buffer's GPU address plus its offset, a texture's or sampler's gpuResourceID), a number its
 * own size (constantDataAtIndex:, which the shader reads out of the set itself: WeatherUI's VFX scene keeps `dt` and
 * `time` so). A draw or dispatch reads the descriptor words when it is recorded (arcturus-engine's bindArgumentBuffers)
 * and binds what they name, and binds the set itself for the numbers. Nested argument buffers and indirect command
 * buffers are refused by name where they are asked for. */
@interface ArcturusArgumentEncoder : NSObject {
	id<MTLDevice> _device;
	NSString *_label;
	NSUInteger _count;
	NSUInteger *_ids, *_offsets, *_lengths;   /* by position, sorted by id: the member's id, byte offset, array length */
	NSUInteger *_strides;                     /* bytes an element: eight for a descriptor, a number's own size */
	BOOL *_data;                              /* a number (constantDataAtIndex:), not a descriptor */
	NSUInteger _alignment;                    /* the widest member's: the set's own */
	NSUInteger _length;
	id _buffer;
	NSUInteger _base;
	char _source[96];                         /* where the layout came from, for a refusal to say */
}
- (instancetype)initWithDevice:(id)device arguments:(NSArray *)arguments;
- (void)darwinSetSource:(const char *)source;
- (instancetype)initWithDevice:(id)device ids:(const unsigned *)ids offsets:(const unsigned *)offsets count:(NSUInteger)count;
- (instancetype)initWithDevice:(id)device ids:(const NSUInteger *)ids offsets:(const NSUInteger *)offsets strides:(const NSUInteger *)strides
			lengths:(const NSUInteger *)lengths data:(const BOOL *)data count:(NSUInteger)count length:(NSUInteger)length
		      alignment:(NSUInteger)alignment;
@end

@interface DarwinReflBinding : NSObject <MTLBinding> {
@public
	NSString *_name;
	MTLBindingType _type;
	MTLArgumentAccess _access;
	NSUInteger _index;
	BOOL _used;
}
@end

@interface DarwinReflBufferBinding : DarwinReflBinding <MTLBufferBinding> {
@public
	NSUInteger _alignment, _dataSize;
	MTLDataType _dataType;
	MTLStructType *_struct;
	MTLPointerType *_pointer;
	/* a set's layout, for an encoder: by member its [[id]], byte offset, element bytes, elements, and whether a number */
	BOOL _isSet;
	NSUInteger _setCount;
	NSUInteger *_ids, *_offsets, *_strides, *_lengths;
	BOOL *_data;
}
- (void)darwinLayOut:(NSArray *)members;
- (id)darwinEncoderWithDevice:(id)device;
@end

@interface ArcturusDepthStencilState : NSObject <MTLDepthStencilState> {
	id<MTLDevice> _device;
	NSString *_label;
	unsigned _compare;
	BOOL _write;
	BOOL _stencil;
	struct arcturus_engine_stencil_face _front, _back;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLDepthStencilDescriptor *)descriptor;
- (unsigned)darwinDepthCompare;
- (BOOL)darwinDepthWrite;
- (BOOL)darwinStencil;
- (const struct arcturus_engine_stencil_face *)darwinStencilFront;
- (const struct arcturus_engine_stencil_face *)darwinStencilBack;
@end

@interface ArcturusSamplerState : _MTLSamplerState {
	arcturus_engine_sampler *_darwinSampler;
	uint64_t _darwinUniqueIdentifier;   /* -[_MTLSamplerState uniqueIdentifier] is a nil-stub, and gpuResourceID is built on it */
	ArcturusDevice *_darwinDevice;      /* (the base class retains it) */
	MTLSamplerDescriptor *_darwinDescriptor;
	NSMutableDictionary *_clamped;      /* the samplers like this one of other level ranges, by the range (-darwinClampedFrom:to:) */
}
- (instancetype)initWithDarwinDevice:(ArcturusDevice *)device sampler:(arcturus_engine_sampler *)sampler
			  descriptor:(MTLSamplerDescriptor *)descriptor;
- (arcturus_engine_sampler *)darwinSampler;
- (id)darwinClampedFrom:(float)from to:(float)to;
@end

static inline id
hm_clamped(id sampler, float from, float to)
{
	return [sampler isKindOfClass:[ArcturusSamplerState class]] ? [(ArcturusSamplerState *)sampler darwinClampedFrom:from to:to] : sampler;
}

@interface ArcturusComputePipelineState : _MTLComputePipelineState {
	ArcturusDevice *_device;
	arcturus_engine_kernel *_kernel;
	NSString *_label;
}
- (instancetype)initWithDarwinDevice:(ArcturusDevice *)device kernel:(arcturus_engine_kernel *)kernel descriptor:(id)descriptor;
- (arcturus_engine_kernel *)darwinKernel;
@end

/* A render pipeline state: a vertex and a fragment function compiled and linked by arcturus-engine for one colour
 * attachment (arcturus_engine_program), under Metal's own base class. The ivar names are prefixed so that none shadows the
 * base's _device and _label, which its designated initialiser fills from the descriptor. */
@interface ArcturusRenderPipelineState : _MTLRenderPipelineState {
	ArcturusDevice *_darwinDevice;
	arcturus_engine_program *_program;
	uint64_t _darwinUniqueIdentifier;   /* the base's uniqueIdentifier is a nil-stub; see the sampler */
	/* an uber shader's specialisations (darwinProgramFor:): its fragment bitcode and constants, the constant buffer
	 * whose bytes choose its path, and the programs compiled for each content seen (NSNull while one compiles, a
	 * string where the compiler refused it) */
	NSData *_fsAir;
	arcturus_engine_constant _fsConstants[64];
	unsigned _fsConstantCount;
	int _specBinding;
	unsigned _specLength;
	NSMutableDictionary *_specialised;
	struct {
		uint64_t hash;
		arcturus_engine_program *prog;
		uint8_t bytes[64];
		uint8_t len;
	} _specFast[32];
	uint8_t _specFastNext;
	pthread_mutex_t _specLock;
	/* which of those bytes choose the path (arcturus_engine_function_control_bytes, once: 1 each), when known; the rest --
	 * colours, opacities, sizes, which change every frame of an animation -- are read by the specialised program as by
	 * the uber shader, and a specialisation is one for each content of the bytes that choose */
	uint8_t _specFold[256];
	BOOL _specFoldKnown, _specFoldAsked;
	/* the specialisations compiled so far, and the time they took together (darwinProgramFor:: cheap ones are compiled in
	 * the draw that first needs them) */
	unsigned _specCompiled;
	uint64_t _specCompileNs;
	uint32_t _specRecentNs[8];   /* the last 8 compiles' times (cheap: most of them under HM_SPEC_SYNC_US) */
	/* (metal_fps) the draws since the last line: specialised, and drawn by the pipeline's own program -- the buffer missing or
	 * short, the bytes that choose not known yet, the content's program compiling, HM_SPEC_MAX reached, refused */
	unsigned _specDraws[6];
	/* what it is to CoreAnimation's path renderer (ca_paths.h): CA_PATH_NONE for every other pipeline */
	unsigned _pathRole, _pathShift;
	BOOL _pathKeepsOnZero;   /* path_blit: its colour times a coverage of 0 leaves the attachments as they were */
	BOOL _pathZeroes;        /* path_blit, path_clear: it writes the mask, unblended: 0 wherever it draws */
	BOOL _blends;            /* into colour attachment 0 */
	unsigned _colorWrites;   /* the colour attachments it writes (arcturus_engine_program_color_writes) */
}
- (instancetype)initWithDarwinDevice:(ArcturusDevice *)device program:(arcturus_engine_program *)program
			  descriptor:(MTLRenderPipelineDescriptor *)descriptor;
- (arcturus_engine_program *)darwinProgram;
- (unsigned)darwinPathRole;
- (unsigned)darwinPathShift;
- (BOOL)darwinPathKeepsOnZero;
- (BOOL)darwinPathZeroes;
- (unsigned)darwinColorWrites;
- (BOOL)darwinBlends;       /* into colour attachment 0 */
- (void)darwinKeepFragment:(NSData *)air constants:(const arcturus_engine_constant *)constants count:(unsigned)count;
- (arcturus_engine_program *)darwinProgramFor:(arcturus_engine_buffer *const *)buffers offsets:(const uint64_t *)offsets count:(unsigned)count;
- (void)darwinSpecSaid:(unsigned)why;
@end

@interface ArcturusCommandQueue : _MTLCommandQueue {
	ArcturusDevice *_device;
	arcturus_engine_queue *_queue;
	NSUInteger _gpuPriority, _backgroundGPUPriority;
	dispatch_queue_t _completionQueue;       /* only where Apple's own ivar is missing */
	dispatch_queue_t _deferred;              /* commits held for an event, in commit order; made on the first one */
	long _deferring;                         /* commits on _deferred not yet made (atomic) */
	pthread_mutex_t _placesLock;
	CFMutableArrayRef _places;               /* command buffers enqueued and not committed yet, and those committed behind
	                                          * them, in order; not retained: one let go of takes itself out */
	BOOL _placing;                           /* ... a thread is committing the ones at the front */
}
- (id)device;
- (instancetype)initWithDarwinDevice:(ArcturusDevice *)device descriptor:(id)descriptor;
- (arcturus_engine_queue *)darwinQueue;
- (dispatch_queue_t)darwinCompletionQueue;
- (BOOL)darwinDeferring;
- (void)darwinDefer:(dispatch_block_t)commit;
- (void)darwinPlace:(ArcturusCommandBuffer *)commandBuffer;
- (BOOL)darwinPlaces;
- (void)darwinCommitPlaced:(ArcturusCommandBuffer *)commandBuffer;
- (void)darwinForget:(ArcturusCommandBuffer *)commandBuffer;
@end

/* a command buffer up to a wait that comes after a signal: the engine's own, what it waits for, what it signals */
struct hm_cb_part {
	arcturus_engine_cb *cb;
	NSMutableArray *waits, *signals;
};

#define HM_SURFACES 4
@interface ArcturusCommandBuffer : _MTLCommandBuffer {
	ArcturusCommandQueue *_queue;
	arcturus_engine_cb *_cb;
	NSMutableArray *_scheduled, *_completed; /* handler blocks, copied to the heap */
	NSError *_error;
	BOOL _committed;
	BOOL _enqueued;                          /* it has a place in its queue's order (-enqueue), taken before its commit */
	BOOL _placeReady;                        /* (the queue's, under its _placesLock) committed, and waiting for its place's turn */
	BOOL _completedTaken;                    /* (under @synchronized) darwinCompletedNow has taken _completed: a handler now is run at once */
	BOOL _owesSlot;                          /* holds one of the queue's maxCommandBufferCount slots */
	double _committedAt;                     /* host seconds, for the GPU times Metal reports */
	double _createdAt;                       /* ...and when it was made: metal_fps's encoding time */
	NSUInteger _protectionOptions;
	NSMutableArray *_signals, *_waits;       /* { ArcturusEvent, value }: applied at completion / met before the GPU sees it */
	struct hm_cb_part *_parts;               /* ... the parts before _cb's, fixed once it is committed */
	unsigned _partCount;
	dispatch_semaphore_t _sent;              /* a held commit: signalled once it has reached the GPU */
	NSMutableArray *_turned;                 /* ArcturusTexture: turned framebuffers drawn here, copied into their surfaces at commit */
	NSMutableArray *_arenas;                 /* ArcturusBuffer: the arenas its encoders' small bytes are in (hm_arena_*) */
	NSUInteger _arenaUsed;                   /* ...of the last of them */
	struct hm_canary *_canary;               /* metal_canary: the draws' buffer bytes, fingerprinted at commit (hm_canary_*) */
	unsigned _canaryCount;
	uint64_t _commitSeq;                     /* (metal_canary) this process's commits, in order */
	BOOL _wasHeld;                           /* (metal_canary) its commit was held for an event */
	uint32_t _surfaces[HM_SURFACES];         /* the IOSurfaces its passes draw into, by ID (-darwinDrawsInto:) */
	unsigned _surfaceCount;
	BOOL _surfacesUnknown;                   /* ... more of them, or something that is not a pass may write one */
}
- (id)device;
- (id)commandQueue;
- (CFTimeInterval)GPUStartTime;
- (void)addCompletedHandler:(MTLCommandBufferHandler)handler;
- (void)darwinCompletedNow;
- (void)darwinCommitNow;
- (void)darwinPartCompleted:(arcturus_engine_cb *)cb;
- (arcturus_engine_cb *)darwinFailedPart;
- (BOOL *)darwinPlaceReady;
- (instancetype)initWithDarwinQueue:(ArcturusCommandQueue *)queue;
- (void)darwinCanaryNote:(id)buffer offset:(uint64_t)offset stage:(unsigned)stage index:(unsigned)index;
- (ArcturusBuffer *)darwinArenaBytes:(const void *)bytes length:(NSUInteger)length offset:(NSUInteger *)offset;
- (void)darwinTurnAtCommit:(id)texture;
- (void)darwinDrawsInto:(MTLRenderPassDescriptor *)descriptor;
- (arcturus_engine_cb *)darwinCommandBuffer;
- (double)darwinCreatedAt;
@end

/* A parallel render encoder: one pass whose draws come from several sub-encoders, filled on any thread in any order and
 * run in the order they were made. Each records into a core command buffer of its own; -endEncoding appends them to
 * this command buffer in that order (arcturus_engine_cb_append). The first takes the pass's load actions and the rest load
 * what came before; every one stores, and the pass's resolves run once at the end, over the whole of it. */
@interface ArcturusParallelRenderCommandEncoder : _MTLCommandEncoder {
	ArcturusCommandBuffer *_commandBuffer;   /* not retained: the base class retains it until -endEncoding */
	struct arcturus_engine_render_pass _pass;
	ArcturusTexture *_colorTexture;
	MTLRenderPassDescriptor *_descriptor;       /* copied: its resolves are read at -endEncoding */
	NSMutableArray *_subs;                      /* NSValue (pointer) of each sub-encoder's arcturus_engine_cb, in creation order */
	NSLock *_lock;
}
- (instancetype)initWithDarwinCommandBuffer:(ArcturusCommandBuffer *)commandBuffer pass:(const struct arcturus_engine_render_pass *)pass
			       colorTexture:(ArcturusTexture *)texture descriptor:(MTLRenderPassDescriptor *)descriptor;
@end

/* (refuse.m) What an encoder was given and could not take. Its work is failed for as long as one stays: a draw without one of its
 * inputs draws something, and that would look like a result. One goes when the same place is set again with what can be
 * taken, as a binding of Metal's own does; what has no place to be set again (HM_FOR_GOOD) stays until the encoder ends. */
enum hm_place {
	HM_FOR_GOOD, HM_PIPELINE, HM_DEPTH_STATE, HM_VIEWPORT, HM_SCISSOR, HM_AMPLIFICATION, HM_VERTEX_BUFFER, HM_FRAGMENT_BUFFER,
	HM_VERTEX_TEXTURE, HM_FRAGMENT_TEXTURE, HM_VERTEX_SAMPLER, HM_FRAGMENT_SAMPLER, HM_THREADGROUP_MEMORY,
	/* (a kernel has one table of each) */
	HM_BUFFER = HM_VERTEX_BUFFER, HM_TEXTURE = HM_VERTEX_TEXTURE, HM_SAMPLER = HM_VERTEX_SAMPLER,
};
struct hm_not_taken {
	unsigned count;
	struct {
		enum hm_place place;
		NSUInteger index;
		char why[120];
	} of[6];                /* (past these, the last stays for good) */
};
void hm_not_taken(struct hm_not_taken *n, enum hm_place place, NSUInteger index, const char *why, ...) __attribute__((format(printf, 4, 5)));
void hm_forget_not_taken(struct hm_not_taken *n, enum hm_place place, NSUInteger index);
static inline void
hm_taken(struct hm_not_taken *n, enum hm_place place, NSUInteger index)
{
	if (n->count != 0) hm_forget_not_taken(n, place, index);
}

@interface ArcturusBlitCommandEncoder : _MTLCommandEncoder {
	ArcturusCommandBuffer *_commandBuffer;   /* not retained: the base class retains it until -endEncoding */
}
- (instancetype)initWithDarwinCommandBuffer:(ArcturusCommandBuffer *)commandBuffer;
@end

@interface ArcturusComputeCommandEncoder : _MTLCommandEncoder {
	ArcturusCommandBuffer *_commandBuffer;   /* not retained, as above */
	ArcturusComputePipelineState *_pipeline;
	ArcturusBuffer *_buffers[HM_MAX_BUFFERS];
	uint64_t _offsets[HM_MAX_BUFFERS];
	unsigned _highest;                          /* one past the highest index bound */
	ArcturusTexture *_textures[HM_MAX_TEXTURES];         /* by Metal texture index: a sampled texture or an image, the kernel decides */
	unsigned _highestTexture;
	ArcturusSamplerState *_samplers[HM_MAX_SAMPLERS];    /* by Metal sampler index */
	unsigned _highestSampler;
	NSMutableArray *_scratch;                   /* the buffers -setBytes: made, alive until -endEncoding */
	NSUInteger _threadgroupLength;              /* setThreadgroupMemoryLength: at index 0, given to each dispatch */
	NSUInteger _threadgroupLengths[8];          /* ... and at every index (0 the same as above) */
	struct hm_not_taken _notTaken;              /* what it could not take: its dispatches are failed by it */
}
- (instancetype)initWithDarwinCommandBuffer:(ArcturusCommandBuffer *)commandBuffer;
@end

/* a depth or a stencil attachment's resolve, drawn after its pass (arcturus_engine_cb_resolve_depth, _stencil): both textures retained; ON while
 * the store action asks for it */
struct hm_depth_resolve { ArcturusTexture *from, *to; unsigned level, slice, filter; BOOL on; };

/* a colour attachment's, copied after its pass where the pass does not resolve it itself */
struct hm_color_resolve { ArcturusTexture *from, *to; unsigned level, slice; };

/*
 * The render encoder: one colour attachment read off the pass descriptor at creation (Metal reads nothing of it
 * afterwards), the pipeline, viewport, scissor and per-stage buffer tables stored as the compute encoder stores its
 * bindings, and each -drawPrimitives: one whole pass of arcturus-engine's (begin, state, draw, end: arcturus_engine_cb_draw).
 * No _MTLRenderCommandEncoder exists to inherit from; the base is _MTLCommandEncoder, as for the compute encoder.
 */
@interface ArcturusRenderCommandEncoder : _MTLCommandEncoder {
	ArcturusCommandBuffer *_commandBuffer;   /* not retained: the base class retains it until -endEncoding */
	arcturus_engine_cb *_sub;                      /* a parallel encoder's sub-encoder: its own core command buffer, which
	                                             * the parallel encoder appends in creation order; NULL otherwise */
	ArcturusTexture *_colorTexture;          /* colour attachment 0, retained until the encoder goes */
	id _attached[10];                           /* the pass's other attachments -- colours 1 to 7, the depth, the stencil -- and its
	                                             * visibility buffer, retained as long: a program may let go of them at once */
	struct hm_color_resolve _resolve[8];        /* each colour attachment's samples and its resolveTexture, retained */
	BOOL _resolving[8];                         /* the store action resolves (2, 3, or Unknown with a resolveTexture): at -endEncoding */
	struct hm_depth_resolve _depthResolve, _stencilResolve;
	struct arcturus_engine_render_pass _pass;      /* its darwin texture, load and store actions, clear colour */
	unsigned _drawNumber;                          /* (metal_skip_draws) of its draws so far */
	ArcturusRenderPipelineState *_pipeline;
	struct arcturus_engine_viewport _viewport;
	struct arcturus_engine_scissor _scissor;
	BOOL _hasViewport, _hasScissor;             /* unset: arcturus-engine takes the whole attachment (NULL) */
	id _indirectArgs;                           /* the next draw is indirect: its words at _indirectOffset of this buffer */
	NSUInteger _indirectOffset;
	ArcturusBuffer *_vsBuffers[HM_MAX_BUFFERS];
	ArcturusBuffer *_fsBuffers[HM_MAX_BUFFERS];
	arcturus_engine_buffer *_vsBufPtr[HM_MAX_BUFFERS];
	arcturus_engine_buffer *_fsBufPtr[HM_MAX_BUFFERS];
	uint64_t _vsOffsets[HM_MAX_BUFFERS], _fsOffsets[HM_MAX_BUFFERS];
	unsigned _vsHighest, _fsHighest;            /* one past the highest index bound, per stage */
	ArcturusTexture *_fsTextures[HM_MAX_TEXTURES];         /* the fragment stage's [[texture(n)]], retained */
	ArcturusSamplerState *_fsSamplers[HM_MAX_SAMPLERS];    /* ... and [[sampler(n)]] */
	arcturus_engine_texture *_fsTexPtr[HM_MAX_TEXTURES];
	arcturus_engine_sampler *_fsSampPtr[HM_MAX_SAMPLERS];
	unsigned _fsHighestTexture, _fsHighestSampler;
	ArcturusTexture *_vsTextures[HM_MAX_TEXTURES];         /* the vertex stage's, the same way */
	ArcturusSamplerState *_vsSamplers[HM_MAX_SAMPLERS];
	arcturus_engine_texture *_vsTexPtr[HM_MAX_TEXTURES];
	arcturus_engine_sampler *_vsSampPtr[HM_MAX_SAMPLERS];
	unsigned _vsHighestTexture, _vsHighestSampler;
	NSMutableArray *_scratch;                   /* the buffers -setVertexBytes:/-setFragmentBytes: made */
	MTLWinding _frontFacingWinding;             /* -setFrontFacingWinding:'s, also in _pass.winding for the draws */
	struct hm_not_taken _notTaken;              /* what it could not take: its draws are failed by it */
	NSMutableIndexSet *_visibilityCounted;      /* the result words (offset / 8) a draw of this encoder has counted into */
	struct ca_paths_map _mask;                  /* CoreAnimation's path mask: each band's columns where it may not be 0 */
	BOOL _drew;                                 /* a draw of it was recorded: the pass resolves what it resolves itself */
	BOOL _inPathDraw;                           /* -darwinPathDraw: is drawing (its draw is not judged again) */
	BOOL _vsTexDirty;                           /* vertex textures/samplers need syncing to core before draw */
}
- (instancetype)initWithDarwinCommandBuffer:(ArcturusCommandBuffer *)commandBuffer pass:(const struct arcturus_engine_render_pass *)pass
			       colorTexture:(ArcturusTexture *)texture;
- (instancetype)initWithDarwinCommandBuffer:(ArcturusCommandBuffer *)commandBuffer pass:(const struct arcturus_engine_render_pass *)pass
			       colorTexture:(ArcturusTexture *)texture sub:(arcturus_engine_cb *)sub;
- (void)darwinKeepAttachments:(MTLRenderPassDescriptor *)descriptor;
- (void)darwinTakeResolves:(MTLRenderPassDescriptor *)descriptor;
@end
#define CA_PROF_DEPTH   10

/*
 * The processes shown the device besides the window server: those whose Metal was seen to work (a comma-separated
 * list). iconservicesagent draws iOS 26's icons with RenderBox (SwiftUI's renderer) and IconRendering's effects.
 * Without the device it draws them on the processor, and there half of Settings' rows come out EMPTY: the 56x56
 * pictures Preferences is handed (_SwiftUIProxyImage's _image) hold not one pixel with any alpha -- Wi-Fi,
 * Bluetooth, Battery, Camera and Control Center in one boot, the same five on every opening of Settings, with the
 * icon cache moved aside or the agent restarted. With the device (since the visible functions its custom effects
 * call are linked, and RenderBox's coverage draws are kept in raster order) every row has its icon and the home
 * screen's icons are whole, so it is shown the device by default.
 * Weather too: its animated skies are VFX's (Metal), and with no device the app ends at launch in VFX
 * (swift_getObjectType of the nil device); shown it, it opens and draws them.
 * Maps as well: VectorKit draws the whole map with Metal, and with no device the map stays empty.
 * The wallpapers: Astronomy (AegirPoster) and iOS 27's (MercuryPosterExtension, its Celosia scene) draw with Metal
 * and nothing else -- Astronomy ended at launch without it, iOS 27 stayed black but for the clock -- and PosterBoard
 * itself makes the home screen's preview with a CARenderer on the system device: with none it put a nil command
 * queue into the renderer's options and ended ("attempt to insert nil object", -[PBFHomeScreenPreviewImageBuilder
 * _imageForView:]), the gallery closing under the finger and Settings' current wallpapers grey. So every program with
 * "Poster" in its name is shown the device (hm_shown), and none has to be listed: KaleidoscopePoster was not, ended by
 * signal 11 as soon as it drew, and was started again at once -- 235 times in one run, the phone hot and its cores held back.
 *
 * And WidgetRenderer (WidgetRenderer_Default), which draws the home screen's widgets: while an application is open its
 * widgets' pictures are let go of, and as the application closes they are drawn again -- on the processor that took
 * the whole of the close animation, the widgets' text missing until the home screen stood still (30.11, every close).
 * With the device the text is there from the first frames (with the static groups off: -[ArcturusCommandBuffer initWithDarwinQueue:]).
 */
#ifndef HM_SHOWN     /* (a test of this plug-in on a Mac names itself, and a cache of its own above) */
#define HM_SHOWN        "iconservicesagent,Weather,Maps,WidgetRenderer_Default,SpringBoard,Spotlight,Preferences,faceunlockd,com.apple.WebKit.GPU,MediaRemoteUI,Games,Health,FitnessWidget,MobileCal,MobileSMS,MobileSafari,MobileMail,MobileNotes,MobileTimer,MobilePhone,Music,AppStore,Photos,Files,Calculator"
#endif
struct hm_memoryless_stat {
	unsigned made, again;           /* for metal_fps: memoryless textures given new memory, and given kept memory */
	unsigned kept, freed;           /* ... and of those given up, the memory kept and the memory freed for want of room */
};

/* ============================================================================================================
 * The command buffer: arcturus-engine's, with Metal's handlers and slot bookkeeping around it
 * ============================================================================================================ */

/*
 * Small bytes for a stage -- -setVertexBytes:, -setFragmentBytes:, -setBytes:, the path renderer's cut rectangles -- in
 * arenas of HM_ARENA_BYTES that a command buffer takes from a pool and gives back when it is freed, its GPU work done.
 * Each had a buffer of its own before, made through the kernel at about a millisecond: once path_blit's rectangles came
 * this way that was 25 buffers a frame, and every draw of the home screen paid 70 us for them on average
 * (520 to 546 buffers made in 2 s, 45 before).
 */
#define HM_ARENA_BYTES (64 * 1024)
struct hm_canary {
	id buffer;                      /* retained */
	uint64_t offset, hash;
	uint32_t length;
	uint8_t stage, index;
};
/*
 * ... and the exact question: when a command buffer is committed, for each range its draws bind, the last command
 * buffer that bound the same range -- has the GPU passed its submission? If not, the bytes the client has just
 * written for this one are bytes that one is still going to read: a reuse before the GPU is done, with no doubt about
 * late completion handlers (the fingerprint above can be fooled by those).
 */
#define HM_REUSE_SLOTS 8192
struct hm_reuse { const void *buffer; uint64_t offset, hash; uint32_t fence; arcturus_engine_queue *queue; double at; };

/*
 * The work goes to the GPU here. arcturus_engine_cb_commit submits synchronously (the status is 'scheduled' when it
 * returns) and runs the one callback on the queue's thread after completion or error -- or on THIS thread, inside
 * the call, for a buffer whose recording already failed, which is why nothing after the call assumes the callback has
 * not run yet. The object is retained across its own flight and released by the callback, so a buffer an application
 * released right after -commit lives until its handlers have run, as Metal's do.
 */
/*
 * boot-arg metal_fps (a diagnostic): every two seconds of a process's command buffers, how many frames it presented, how
 * many buffers it committed, how long the GPU was busy with them, how long -commit kept the caller's thread and how
 * long a buffer took from commit to completion. Which of the three is near the two seconds says where a low frame
 * rate comes from: the GPU, the driver's own work on the caller's thread, or the waiting between them.
 */
struct hm_fps {
	pthread_mutex_t lock;
	double since;
	unsigned presents, buffers;
	double gpu, commit, latency, latencyMax;
	unsigned passes, draws, dispatches, copies, gmemPasses, tiles;
	double shadowIn, shadowOut;   /* seconds in surface copies: taken from the surface, written back into it */
	unsigned shadowIns, shadowOuts;
	struct { unsigned kind, width, height, draws, tiles; double us; char why[96]; } slowest[4];   /* the slowest passes of the period (WHY: a sysmem pass's reason) */
	double passUs;                /* all passes timed, together */
	char gmemWhy[160];            /* the last reason a pass stayed in sysmem */
	struct { char name[96]; unsigned count; double us; } programs[48];   /* metal_fps=draws: GPU time by program */
	BOOL heavyShown;              /* metal_fps=draws: a heavy pass's draws printed this period */
	/* the gaps between one commit and the next, where something moves (under 0.25 s): on time for 60 Hz (20 ms at
	 * most), a frame missed (to 50), a stall (past 50) -- what a user sees as smooth or not, which the GPU's busy
	 * time alone does not say */
	double lastCommit;
	unsigned gapsOnTime, gapsLate, gapsStall;
	double encode, encodeMax;
	unsigned held;
	double waited;
	unsigned waits;
	double drawCpu, coreCpu;
	unsigned drawCalls;
	unsigned drawsOn[8];   /* the draw calls on each processor (TPIDR_EL0's number), and their time there */
	double drawUsOn[8];
	uint64_t lastTpidr;
	double sampledBytes[6];   /* metal_fps=timeline: the bound fragment textures' sizes, by darwinStorageKind */
	struct { unsigned w, h, origin; double bytes; } bySize[16];
	unsigned binnedPasses;   /* of the GMEM passes, those binned (arcturus_engine_cb_binned_passes) */
};

/*
 * boot-arg metal_handlers=1 (a diagnostic): each different handler a process puts on its command buffers, said once --
 * the block's function and the three calls that added it, as unslid addresses of the shared cache (ipsw dyld a2s names
 * them) or IMAGE+OFFSET -- so that what the window server does when a frame's GPU work is scheduled or done can be read.
 * (iOS 27.2's window server: MetalContext::prepare_new_command_buffer's block counts completed buffers,
 * MetalContext::flush's reads GPUStartTime and GPUEndTime, MetalContext::delete_image's is a scheduled one.)
 */
extern const void *_dyld_get_shared_cache_range(size_t *length);

/* --- what the parts use of one another --------------------------------------------------------------------- */

/* log.m */
void hm_print(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void hm_caller(char *out, size_t size);
void hm_print_callers(const char *what);

/* refuse.m */
void hm_refusal(id self, SEL sel, const char *how);
NSMethodSignature *hm_protocol_signature(Class cls, SEL sel);
NSMethodSignature *hm_signature(Class cls, SEL sel);
void hm_forward(id self, NSInvocation *invocation);
void hm_adopt(Class cls, Protocol *protocol, const char *name);
Ivar hm_ivar(const char *className, const char *ivarName);

/* timing.m */
double hm_now(void);
void hm_main_timed_end(struct hm_main_timed *timed);
uint64_t hm_main_timed_begin(void);
void ca_prof_start(void);

/* options.m */
BOOL hm_strict(void);
bool hm_window_server(void);
bool hm_shown(const char *name);
const char *hm_boot_args(void);
const char *hm_boot_arg_in(const char *args, const char *what);
const char *hm_boot_arg(const char *what);
bool hm_boot_arg_value(const char *what, char *out, size_t outCap);
int hm_boot_arg_int(const char *what, int elsewise);
bool hm_listed(const char *list, const char *name);
bool hm_boot_arg_set(const char *what);
bool hm_own_cache_dir(const char *dir);
bool hm_shared_cache_parent(const char *dir);

/* texture_layout.m */
void hm_tight_level(NSUInteger width, NSUInteger height, NSUInteger levels, unsigned bw, unsigned bh, unsigned bytes, NSUInteger level,
	       NSUInteger *offset, NSUInteger *rowBytes, NSUInteger *rows);

/* reflection.m */
NSArray *hm_refl_parse(const char *text);
MTLRenderPipelineReflection *hm_refl_render(MTLRenderPipelineDescriptor *descriptor);
MTLComputePipelineReflection *hm_refl_compute(id function);
BOOL hm_layered(unsigned type);

/* shaders.m */
NSData *hm_bitcode_for(id function, NSString *pipeline, BOOL vertex);
void hm_dump_function(const char *label, id function, const char *key, const arcturus_engine_constant *constants, unsigned count);
void hm_air_dump_bytes(const uint8_t *bytes, size_t length);
void hm_dump_refused(const char *label, id function);

/* library.m */
void hm_functions_encode_from_metadata(void);
extern id (*hm_orig_fn_name)(id, SEL, NSString *);
extern id (*hm_orig_fn_constants)(id, SEL, NSString *, MTLFunctionConstantValues *, NSError **);
void hm_library_stand_ins(void);

/* drawable.m */
void hmd_install(void);

/* device.m */
void hm_print_power(void);

/* constants.m */
unsigned hm_function_constants(id function, arcturus_engine_constant *out, unsigned max);

/* memoryless.m */
extern struct hm_memoryless_stat hm_memoryless_stat;
arcturus_engine_texture *hm_memoryless_take(unsigned type, unsigned format, unsigned width, unsigned height, unsigned levels, MTLTextureUsage usage);
void hm_memoryless_give(arcturus_engine_texture *t, unsigned type, unsigned format, unsigned width, unsigned height, unsigned levels,
		   MTLTextureUsage usage);

/* device_textures.m */
uint64_t hm_next_resource_id(void);
NSUInteger hm_target_samples(NSUInteger asked); /* metal_max_samples: the samples a multisample target is given */
BOOL hm_compress_rt_ok(void);

/* queue.m */
dispatch_semaphore_t hm_queue_semaphore(id queue);
unsigned hm_depth_limit(void);
extern pthread_mutex_t hm_depth_lock;
extern id hm_depth_ring[9];
extern unsigned hm_depth_at;
extern unsigned hm_depth_waits;
extern double hm_depth_waited;

/* arena.m */
ArcturusBuffer *hm_arena_take(id<MTLDevice> device);
void hm_arenas_give(NSArray *arenas);

/* canary.m */
unsigned hm_statics_exclude(void);
BOOL hm_statics_on(void);
BOOL hm_canary_on(void);
uint64_t hm_canary_hash(const uint8_t *p, uint32_t n);
extern unsigned hm_canary_checked, hm_canary_changed;
extern struct hm_reuse hm_reuse[HM_REUSE_SLOTS];
extern pthread_mutex_t hm_reuse_lock;
extern unsigned hm_reuse_checked, hm_reuse_racing;

/* render_pass.m */
BOOL hm_read_render_pass(MTLRenderPassDescriptor *d, struct arcturus_engine_render_pass *pass, ArcturusTexture **texture, char *why, size_t size);
void hm_depth_resolve_take(struct hm_depth_resolve *r, MTLRenderPassDescriptor *d);
void hm_depth_resolve_do(const struct hm_depth_resolve *r, const struct arcturus_engine_render_pass *pass, BOOL whole, arcturus_engine_cb *cb);
void hm_stencil_resolve_take(struct hm_depth_resolve *r, MTLRenderPassDescriptor *d);
void hm_stencil_resolve_do(const struct hm_depth_resolve *r, const struct arcturus_engine_render_pass *pass, BOOL whole, arcturus_engine_cb *cb);
BOOL hm_color_resolve_take(struct hm_color_resolve *r, MTLRenderPassColorAttachmentDescriptor *c);
void hm_color_resolve_do(const struct hm_color_resolve *r, NSUInteger i, const struct arcturus_engine_render_pass *pass, BOOL whole, arcturus_engine_cb *cb);
void hm_color_resolve_drop(struct hm_color_resolve *r);
void hm_depth_resolve_drop(struct hm_depth_resolve *r);
BOOL hm_depth_resolves(MTLStoreAction action, id<MTLTexture> into);
unsigned hm_depth_store(MTLStoreAction action, BOOL resolved);
BOOL hm_owes_clear(const struct arcturus_engine_render_pass *pass);
void hm_spend_clears(struct arcturus_engine_render_pass *pass);
void hm_shadow_target(id texture, id<MTLCommandBuffer> cb);     /* CB writes the texture: a surface behind a copy gets it */
void hm_shadow_bound(id texture, id<MTLCommandBuffer> cb);      /* CB's encoder binds it: read, and written if it may be */
void hm_shadow_targets(MTLRenderPassDescriptor *d, id<MTLCommandBuffer> cb);
BOOL hm_gmem_on(void); /* metal_gmem=1: tiled rendering where a pass allows it */
BOOL hm_binning_on(void); /* metal_gmem_binning=1: the hardware's binning in GMEM passes */
unsigned hm_gmem_off(void); /* metal_gmem_off=N: GMEM's refinements off, by bit */
unsigned hm_gmem_max_tiles(void); /* metal_gmem_max_tiles=N: tile cap for single-sample GMEM */

/* fps.m */
BOOL hm_touch_lat_on(void);
extern struct hm_fps hm_fps;
BOOL hm_fps_draws(void);
unsigned hm_gmem_draws(void);
BOOL hm_fps_on(void);
void hm_fps_note(BOOL present, double gpu, double latency, arcturus_engine_cb *cb);
void hm_fps_shadow(BOOL in, double seconds); /* metal_fps's count of the copies below */
void hm_fps_drew(double seconds, unsigned cpu); /* metal_fps: our time in a draw call */
void hm_fps_core(double seconds); /* metal_fps: the core's time in a draw call */
void hm_fps_waited(double seconds); /* metal_fps: time in -waitUntilCompleted */
void hm_fps_encoded(double seconds, BOOL held); /* metal_fps: a buffer's making to its commit */
void hm_fps_commit(double seconds);

/* sampling.m */
extern volatile mach_port_t hm_sample_thread;
extern uint64_t hm_draw_faults, hm_draw_faulted_calls;
BOOL hm_sampling(void);
void *hm_sampler(void *unused);
void hm_sample_report(void);

/* timeline.m */
BOOL hm_timeline_on(void); /* metal_fps=timeline */
BOOL hm_timeline_texture(void);
void hm_timeline(double created, double committed, double completed, double gpu);

/* path_mask.m */
extern struct hm_paths_stat hm_paths_stat;
void hm_path_judge(MTLRenderPipelineDescriptor *d, unsigned writes, unsigned *role, unsigned *shift, BOOL *keeps, BOOL *zeroes);
void hm_mask_begin(const struct arcturus_engine_render_pass *pass, struct ca_paths_map *map);

/* folds.m */
BOOL hm_spec_off(void);
bool hm_spec_process_excluded(void);
unsigned hm_spec_words(void);
uint64_t hm_fold_key(NSData *air, const arcturus_engine_constant *constants, unsigned count, int binding, unsigned length);
BOOL hm_fold_known(uint64_t key, uint8_t *fold, unsigned length);
void hm_fold_keep(uint64_t key, const uint8_t *fold, unsigned length);
BOOL hm_fold_load(const char *path, uint64_t key);
void hm_prewarm_start(void);

/* render_pipeline.m */
const void *hm_vs_bytes(arcturus_engine_buffer *const *vs, const uint64_t *offsets, unsigned count, unsigned i, uint64_t need);

/* trace.m */
void hm_note_constants(const void *program, NSString *constants);
BOOL hm_tracing(void);
void hm_dump_config(const char *program, arcturus_engine_buffer *const *buffers, const uint64_t *offsets, unsigned count);
BOOL hm_luma_boost_left_out(const char *program);
BOOL hm_skip_draw(unsigned number, const struct arcturus_engine_render_pass *pass);
void hm_geom(const char *program, arcturus_engine_buffer *const *vs, const uint64_t *offsets, unsigned count, unsigned vertices, unsigned instances,
	unsigned baseInstance, const struct arcturus_engine_render_pass *pass);
BOOL hm_trace_draw(const void *which, const char *program, const struct arcturus_engine_render_pass *pass, arcturus_engine_texture *const *textures, unsigned count,
	      unsigned primitive, unsigned blend);

#pragma GCC visibility pop

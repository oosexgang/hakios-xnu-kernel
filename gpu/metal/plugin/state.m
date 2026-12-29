/*
 * The depth state, and the sampler state: four TEX_SAMP words of gpu's, under Metal's own base class.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

@implementation GpuDepthStencilState

- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLDepthStencilDescriptor *)descriptor
{
	self = [super init];
	if (self == nil) {
		return nil;
	}
	_device = [device retain];
	_label = [[descriptor label] copy];
	_compare = (unsigned)[descriptor depthCompareFunction];
	_write = [descriptor isDepthWriteEnabled];
	/* a face Metal leaves nil is its default, Always / Keep / Keep / Keep with all-ones masks; the test is on only when
	 * some face can change a pixel's fate or the stencil, so that a state with the default faces costs no stencil
	 * registers and binds on a pass with no stencil attachment as Metal lets it */
	{
		MTLStencilDescriptor *faces[2] = { [descriptor frontFaceStencil], [descriptor backFaceStencil] };
		struct gpu_stencil_face *out[2] = { &_front, &_back };

		for (int i = 0; i < 2; i++) {
			MTLStencilDescriptor *f = faces[i];
			struct gpu_stencil_face *o = out[i];

			o->compare = f != nil ? (unsigned)[f stencilCompareFunction] : (unsigned)MTLCompareFunctionAlways;
			o->stencil_fail = f != nil ? (unsigned)[f stencilFailureOperation] : (unsigned)MTLStencilOperationKeep;
			o->depth_fail = f != nil ? (unsigned)[f depthFailureOperation] : (unsigned)MTLStencilOperationKeep;
			o->pass = f != nil ? (unsigned)[f depthStencilPassOperation] : (unsigned)MTLStencilOperationKeep;
			o->read_mask = f != nil ? (unsigned)[f readMask] & 0xff : 0xff;
			o->write_mask = f != nil ? (unsigned)[f writeMask] & 0xff : 0xff;
			if (o->compare != (unsigned)MTLCompareFunctionAlways || o->stencil_fail != (unsigned)MTLStencilOperationKeep ||
			    o->depth_fail != (unsigned)MTLStencilOperationKeep || o->pass != (unsigned)MTLStencilOperationKeep) {
				_stencil = YES;
			}
		}
	}
	return self;
}

- (void)dealloc
{
	[_device release];
	[_label release];
	[super dealloc];
}

- (NSString *)label { return _label; }
- (id<MTLDevice>)device { return _device; }
- (MTLResourceID)gpuResourceID { MTLResourceID r = { 0 }; return r; }   /* argument buffers are not served */
- (unsigned)darwinDepthCompare { return _compare; }
- (BOOL)darwinDepthWrite { return _write; }
- (BOOL)darwinStencil { return _stencil; }
- (const struct gpu_stencil_face *)darwinStencilFront { return &_front; }
- (const struct gpu_stencil_face *)darwinStencilBack { return &_back; }

@end

@implementation GpuSamplerState

/* the base declares <MTLSamplerStateSPI>, which adopts the public protocol; declared again here so that a
 * conformsToProtocol: on the public name is a static yes whatever the SPI's adoption list says in this Metal */
+ (void)load
{
	hm_adopt(self, @protocol(MTLSamplerState), "MTLSamplerState");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithDarwinDevice:(GpuDevice *)device sampler:(gpu_sampler *)sampler descriptor:(MTLSamplerDescriptor *)descriptor
{
	/* the designated initialiser, given only what -newSamplerStateWithDescriptor: has already checked it accepts: it
	 * keeps the device (retained), the label (copied) and the pixel format, and answers <MTLSamplerState> from them */
	self = [super initWithDevice:device samplerDescriptor:descriptor];
	if (self == nil) {
		gpu_sampler_free(sampler);
		return nil;
	}
	_darwinSampler = sampler;
	_darwinDevice = device;
	_darwinDescriptor = [descriptor copy];
	_darwinUniqueIdentifier = hm_next_resource_id();
	return self;
}

- (void)dealloc
{
	if (_darwinSampler != NULL) {
		gpu_sampler_free(_darwinSampler);   /* a dispatch copied its four words; nothing in flight points at it */
	}
	[_darwinDescriptor release];
	[_clamped release];
	[super dealloc];
}

- (gpu_sampler *)darwinSampler { return _darwinSampler; }

/* This sampler with the levels FROM to TO in place of its own (-setSamplerState:lodMinClamp:lodMaxClamp:atIndex: and the
 * render stages'). A range is a word of the hardware's sampler, so it is another sampler, made the first time the range
 * is asked for and kept: an encoder binds with the same few every frame. One that streams its textures in and binds a
 * range that follows does not fill the memory with them. Not one Metal's own would take: this one, as it is. */
- (id)darwinClampedFrom:(float)from to:(float)to
{
	if (from == [_darwinDescriptor lodMinClamp] && to == [_darwinDescriptor lodMaxClamp]) {
		return self;
	}
	@synchronized (self) {
		NSArray *range = @[ @(from), @(to) ];
		id made = [_clamped objectForKey:range];

		if (made == nil) {
			MTLSamplerDescriptor *d = [[_darwinDescriptor copy] autorelease];

			[d setLodMinClamp:from];
			[d setLodMaxClamp:to];
			made = [[(id<MTLDevice>)_darwinDevice newSamplerStateWithDescriptor:d] autorelease];
			if (made == nil) return self;           /* (said by the device, with the reason) */
			if (_clamped == nil) _clamped = [[NSMutableDictionary alloc] init];
			if ([_clamped count] >= 32) [_clamped removeAllObjects];
			[_clamped setObject:made forKey:range];
		}
		return [[made retain] autorelease];
	}
}

/* The base's -gpuResourceID is -gpuHandle is -uniqueIdentifier, and the last is a nil-stub: a sampler would have
 * gpuResourceID 0, which an argument-buffer encoder would write as a handle. uniqueIdentifier is answered from the
 * textures' counter (never 0, never an address); gpuResourceID is the core's id, what an argument buffer holds for the
 * sampler and a draw or dispatch reading it finds the sampler by. */
- (uint64_t)uniqueIdentifier { return _darwinUniqueIdentifier; }
- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { gpu_sampler_resource_id(_darwinSampler) };

	return rid;
}

@end

/*
 * Heaps: a budget that buffers and textures are made from.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

void
hm_heap_part_alias(struct hm_heap_part *part)
{
	if (part->heap != nil && !part->aliasable) {
		[part->heap darwinGiveBack:part->size];
		part->aliasable = YES;
	}
}

void
hm_heap_part_end(struct hm_heap_part *part)
{
	hm_heap_part_alias(part);
	[part->heap release];
	part->heap = nil;
}

@implementation ArcturusHeap
/* MPS asks a heap Apple's SPI (-protectionOptions first, which raised and took mediaserverd down once heaps were sized
 * and made): what MTLHeapSPI declares is answered or named by the forwarding below, never an unrecognized selector */
HM_REFUSES_OUT_LOUD

- (instancetype)initWithDevice:(id)device descriptor:(MTLHeapDescriptor *)descriptor
{
	if (objc_getProtocol("MTLHeapSPI") != NULL) {
		hm_adopt([self class], objc_getProtocol("MTLHeapSPI"), "MTLHeapSPI");
	}
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_descriptor = [descriptor copy];
		pthread_mutex_init(&_lock, NULL);
	}
	return self;
}
- (void)dealloc
{
	pthread_mutex_destroy(&_lock);
	[_descriptor release];
	[_label release];
	[_device release];
	[super dealloc];
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { [label retain]; [_label release]; _label = label; }
- (MTLStorageMode)storageMode { return [_descriptor storageMode]; }
- (MTLCPUCacheMode)cpuCacheMode { return [_descriptor cpuCacheMode]; }
- (MTLHazardTrackingMode)hazardTrackingMode { return [_descriptor hazardTrackingMode]; }
- (MTLResourceOptions)resourceOptions { return [_descriptor resourceOptions]; }
- (MTLHeapType)type { return [_descriptor type]; }
- (NSUInteger)protectionOptions { return 0; }   /* no protected memory on this port, as a texture answers */
- (NSUInteger)size { return [_descriptor size]; }
- (NSUInteger)usedSize
{
	pthread_mutex_lock(&_lock);
	const NSUInteger used = _used;
	pthread_mutex_unlock(&_lock);
	return used;
}
- (NSUInteger)currentAllocatedSize { return [_descriptor size]; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment
{
	const NSUInteger left = [_descriptor size] - [self usedSize];   /* (never more used than there is) */

	/* (what is left as a multiple of the alignment asked for, a power of two) */
	return alignment > 1 ? left & ~(alignment - 1) : left;
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }

/* a resource from the budget: the device's own allocation, refused (nil) when it would overrun the heap, as Metal's is */
- (id)darwinCounted:(id)resource
{
	NSUInteger size = resource != nil ? [(id<MTLResource>)resource allocatedSize] : 0;

	if (resource == nil) return nil;
	pthread_mutex_lock(&_lock);
	const BOOL fits = size <= [_descriptor size] - _used;
	if (fits) _used += size;
	pthread_mutex_unlock(&_lock);
	if (!fits) {
		[resource release];
		return nil;
	}
	[resource darwinSetHeapPart:(struct hm_heap_part){ .heap = [self retain], .size = size }];
	return resource;
}
- (void)darwinGiveBack:(NSUInteger)size
{
	pthread_mutex_lock(&_lock);
	_used -= size;
	pthread_mutex_unlock(&_lock);
}
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
	HM_MAIN_TIMED("newBufferWithLength");
	return [self darwinCounted:[_device newBufferWithLength:length options:options]];
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	return [self darwinCounted:[_device newTextureWithDescriptor:descriptor]];
}
/* a resource at an offset of a placement heap: its own allocation, refused (nil) only where it would not fit the heap there */
- (id)darwinPlaced:(id)resource offset:(NSUInteger)offset
{
	NSUInteger size = resource != nil ? [(id<MTLResource>)resource allocatedSize] : 0;

	if (resource == nil) return nil;
	if ([_descriptor type] != MTLHeapTypePlacement || offset > [_descriptor size] || size > [_descriptor size] - offset) {
		hm_print("refused: a resource of %lu bytes at offset %lu of a %s heap of %lu bytes; it returns nil\n", (unsigned long)size,
			 (unsigned long)offset, [_descriptor type] == MTLHeapTypePlacement ? "placement" : "non-placement",
			 (unsigned long)[_descriptor size]);
		[resource release];
		return nil;
	}
	HM_ONCE("a placement heap's resource: an allocation of its own, at no offset of a shared one (nothing aliases)\n");
	/* (no bytes of the budget: where its resources lie, over one another or not, is the program's to know) */
	[resource darwinSetHeapPart:(struct hm_heap_part){ .heap = [self retain], .offset = offset }];
	return resource;
}
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset
{
	HM_MAIN_TIMED("newBufferWithLength");
	return [self darwinPlaced:[_device newBufferWithLength:length options:options] offset:offset];
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset
{
	return [self darwinPlaced:[_device newTextureWithDescriptor:descriptor] offset:offset];
}
/* acceleration structures belong to ray tracing, which this GPU's path does not have (the device has none either) */
- (id)newAccelerationStructureWithSize:(NSUInteger)size { (void)size; return [self darwinNoRayTracing]; }
- (id)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)d { (void)d; return [self darwinNoRayTracing]; }
- (id)newAccelerationStructureWithSize:(NSUInteger)size offset:(NSUInteger)offset { (void)size; (void)offset; return [self darwinNoRayTracing]; }
- (id)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)d offset:(NSUInteger)offset
{
	(void)d; (void)offset;
	return [self darwinNoRayTracing];
}
- (id)darwinNoRayTracing
{
	hm_print("refused: an acceleration structure from a heap: no ray tracing on this GPU's path; it returns nil\n");
	return nil;
}
@end

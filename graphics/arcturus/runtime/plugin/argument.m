/*
 * The argument encoder: a set of buffers, textures and samplers written into a buffer.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/* The size and alignment of a member of DATATYPE as the shader's struct has it (Metal's scalar and vector types: a
 * three-component vector takes a four's room), 8 and 8 for a descriptor; NO for a type no table here has. */
static BOOL
hm_argument_size(MTLDataType type, NSUInteger *size, NSUInteger *align, BOOL *data)
{
	/* base scalar bytes and component count by MTLDataType, the scalar and vector runs of the enum */
	static const struct { MTLDataType first; unsigned bytes; } runs[] = {
		{ MTLDataTypeFloat, 4 }, { MTLDataTypeHalf, 2 }, { MTLDataTypeInt, 4 }, { MTLDataTypeUInt, 4 },
		{ MTLDataTypeShort, 2 }, { MTLDataTypeUShort, 2 }, { MTLDataTypeChar, 1 }, { MTLDataTypeUChar, 1 },
		{ MTLDataTypeBool, 1 }, { MTLDataTypeLong, 8 }, { MTLDataTypeULong, 8 },
	};

	*data = YES;
	switch (type) {
	case MTLDataTypePointer: case MTLDataTypeTexture: case MTLDataTypeSampler: case MTLDataTypeIndirectCommandBuffer:
	case MTLDataTypeRenderPipeline: case MTLDataTypeComputePipeline: case MTLDataTypeVisibleFunctionTable:
	case MTLDataTypeIntersectionFunctionTable: case MTLDataTypePrimitiveAccelerationStructure:
	case MTLDataTypeInstanceAccelerationStructure:
		*size = 8;
		*align = 8;
		*data = NO;
		return YES;
	default:
		break;
	}
	for (size_t r = 0; r < sizeof(runs) / sizeof(runs[0]); r++) {
		if (type >= runs[r].first && type < runs[r].first + 4) {
			const unsigned comps = (unsigned)(type - runs[r].first) + 1, room = comps == 3 ? 4 : comps;

			*size = *align = runs[r].bytes * room;
			return YES;
		}
	}
	/* matrices: columns of a float or half vector of ROWS, a three-row column having four's room */
	if ((type >= MTLDataTypeFloat2x2 && type <= MTLDataTypeFloat4x4) || (type >= MTLDataTypeHalf2x2 && type <= MTLDataTypeHalf4x4)) {
		const BOOL half = type >= MTLDataTypeHalf2x2;
		const unsigned k = (unsigned)(type - (half ? MTLDataTypeHalf2x2 : MTLDataTypeFloat2x2)), cols = 2 + k / 3, rows = 2 + k % 3;

		*align = (half ? 2 : 4) * (rows == 3 ? 4 : rows);
		*size = *align * cols;
		return YES;
	}
	return NO;
}

@implementation ArcturusArgumentEncoder

HM_REFUSES_OUT_LOUD

+ (void)load
{
	hm_adopt(self, @protocol(MTLArgumentEncoder), "MTLArgumentEncoder");
}

- (instancetype)initWithDevice:(id)device arguments:(NSArray *)arguments
{
	self = [super init];
	if (self == nil) return nil;
	NSArray *sorted = [arguments sortedArrayUsingComparator:^NSComparisonResult(MTLArgumentDescriptor *a, MTLArgumentDescriptor *b) {
		return [a index] < [b index] ? NSOrderedAscending : [a index] > [b index] ? NSOrderedDescending : NSOrderedSame;
	}];
	NSUInteger widest = 8;

	_device = [device retain];
	_count = [sorted count];
	_ids = calloc(_count + 1, sizeof(NSUInteger));
	_offsets = calloc(_count + 1, sizeof(NSUInteger));
	_lengths = calloc(_count + 1, sizeof(NSUInteger));
	_strides = calloc(_count + 1, sizeof(NSUInteger));
	_data = calloc(_count + 1, sizeof(BOOL));
	for (NSUInteger i = 0; i < _count; i++) {
		MTLArgumentDescriptor *d = sorted[i];
		NSUInteger size = 8, align = 8;
		BOOL data = NO;

		if (!hm_argument_size([d dataType], &size, &align, &data)) {
			hm_print("refused: an argument encoder's member %lu of data type %lu, which no size here is known for; it is laid "
				 "out as a descriptor, eight bytes\n", (unsigned long)[d index], (unsigned long)[d dataType]);
		}
		if ([d dataType] == MTLDataTypeStruct || [d dataType] == MTLDataTypeArray) {
			/* (a struct of numbers: its size is the shader's to know; the block alignment the application gives) */
			align = MAX((NSUInteger)[d constantBlockAlignment], (NSUInteger)1);
		}
		_ids[i] = [d index];
		_offsets[i] = (_length + align - 1) / align * align;
		_lengths[i] = [d arrayLength] != 0 ? [d arrayLength] : 1;
		_strides[i] = (size + align - 1) / align * align;
		_data[i] = data;
		_length = _offsets[i] + _strides[i] * _lengths[i];
		widest = MAX(widest, align);
	}
	_length = (_length + widest - 1) / widest * widest;
	_alignment = widest;
	return self;
}

/* a function's set as its metadata lays it out (arcturus_engine_argument_buffer_layout): each member at its own offset,
 * one element each -- the front end reads an array member as members of their own -- and the set eight bytes a member */
- (instancetype)initWithDevice:(id)device ids:(const unsigned *)ids offsets:(const unsigned *)offsets count:(NSUInteger)count
{
	self = [super init];
	if (self == nil) return nil;
	_device = [device retain];
	_count = count;
	_ids = calloc(_count + 1, sizeof(NSUInteger));
	_offsets = calloc(_count + 1, sizeof(NSUInteger));
	_lengths = calloc(_count + 1, sizeof(NSUInteger));
	_strides = calloc(_count + 1, sizeof(NSUInteger));
	_data = calloc(_count + 1, sizeof(BOOL));
	for (NSUInteger i = 0; i < _count; i++) {
		_ids[i] = ids[i];
		_offsets[i] = offsets[i];
		_lengths[i] = 1;
		_strides[i] = 8;
		_length = MAX(_length, (NSUInteger)offsets[i] + 8);
	}
	return self;
}

/* a set as a pipeline's reflection lays it out (DarwinReflBufferBinding): every member's own offset, element size,
 * array length and whether it is a number, and the set's size and alignment as the shader has them */
- (instancetype)initWithDevice:(id)device ids:(const NSUInteger *)ids offsets:(const NSUInteger *)offsets strides:(const NSUInteger *)strides
			lengths:(const NSUInteger *)lengths data:(const BOOL *)data count:(NSUInteger)count length:(NSUInteger)length
		      alignment:(NSUInteger)alignment
{
	self = [super init];
	if (self == nil) return nil;
	_device = [device retain];
	_count = count;
	_ids = calloc(_count + 1, sizeof(NSUInteger));
	_offsets = calloc(_count + 1, sizeof(NSUInteger));
	_lengths = calloc(_count + 1, sizeof(NSUInteger));
	_strides = calloc(_count + 1, sizeof(NSUInteger));
	_data = calloc(_count + 1, sizeof(BOOL));
	for (NSUInteger i = 0; i < _count; i++) {
		_ids[i] = ids[i];
		_offsets[i] = offsets[i];
		_strides[i] = strides[i] != 0 ? strides[i] : 8;
		_lengths[i] = lengths[i] != 0 ? lengths[i] : 1;
		_data[i] = data[i];
		_length = MAX(_length, _offsets[i] + _strides[i] * _lengths[i]);
	}
	_alignment = MAX(alignment, (NSUInteger)8);
	_length = MAX(_length, length);
	_length = (_length + _alignment - 1) / _alignment * _alignment;
	snprintf(_source, sizeof(_source), "a pipeline's reflection");
	return self;
}

- (void)dealloc
{
	free(_ids);
	free(_offsets);
	free(_lengths);
	free(_strides);
	free(_data);
	[_buffer release];
	[_label release];
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { [label retain]; [_label release]; _label = label; }
- (void)darwinSetSource:(const char *)source { snprintf(_source, sizeof(_source), "%s", source); }
- (NSUInteger)encodedLength { return _length; }
- (NSUInteger)alignment { return _alignment != 0 ? _alignment : 8; }

- (void)setArgumentBuffer:(id)buffer offset:(NSUInteger)offset
{
	[buffer retain];
	[_buffer release];
	_buffer = buffer;
	_base = offset;
}

- (void)setArgumentBuffer:(id)buffer startOffset:(NSUInteger)startOffset arrayElement:(NSUInteger)arrayElement
{
	[self setArgumentBuffer:buffer offset:startOffset + arrayElement * _length];
}

/* the eight bytes of member ID's element ELEMENT in the buffer set above, or NULL (said once) */
- (uint64_t *)darwinSlot:(NSUInteger)index element:(NSUInteger)element
{
	if (_buffer == nil) {
		HM_ONCE("an argument encoder was given a member before an argument buffer; nothing is written\n");
		return NULL;
	}
	for (NSUInteger i = 0; i < _count; i++) {
		if (index >= _ids[i] && index < _ids[i] + _lengths[i]) {
			const NSUInteger at = _base + _offsets[i] + _strides[i] * (index - _ids[i] + element);
			if (at + MIN(_strides[i], (NSUInteger)8) > [(id<MTLBuffer>)_buffer length]) return NULL;
			return (uint64_t *)((uint8_t *)[(id<MTLBuffer>)_buffer contents] + at);
		}
	}
	{
		/* which encoder: where its layout came from and the ids it has, so that a member missing from it is told from a
		 * member missing from the function's own set */
		char ids[160] = "";
		size_t n = 0;

		for (NSUInteger i = 0; i < _count && n < sizeof(ids); i++) {
			n += (size_t)snprintf(ids + n, sizeof(ids) - n, "%s%lu", i ? "," : "", (unsigned long)_ids[i]);
		}
		hm_print("refused: an argument encoder's member %lu, which its layout has not got (ids %s, from %s); nothing is written\n",
			 (unsigned long)index, ids, _source[0] ? _source : "a descriptor array");
	}
	return NULL;
}

- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	uint64_t *w = [self darwinSlot:index element:0];
	if (w != NULL) *w = buffer != nil ? [(id<MTLBuffer>)buffer gpuAddress] + offset : 0;
}

- (void)setBuffers:(const id *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}

- (void)setTexture:(id)texture atIndex:(NSUInteger)index
{
	uint64_t *w = [self darwinSlot:index element:0];
	if (w != NULL) *w = texture != nil ? [(id<MTLTexture>)texture gpuResourceID]._impl : 0;
}

- (void)setTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) [self setTexture:textures[i] atIndex:range.location + i];
}

- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	uint64_t *w = [self darwinSlot:index element:0];
	if (w != NULL) *w = sampler != nil ? [(id<MTLSamplerState>)sampler gpuResourceID]._impl : 0;
}

- (void)setSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) [self setSamplerState:samplers[i] atIndex:range.location + i];
}

/* where the number with [[id(INDEX)]] lies in the set: the shader reads it there (the set is bound whole for it) */
- (void *)constantDataAtIndex:(NSUInteger)index
{
	for (NSUInteger i = 0; i < _count; i++) {
		if (index >= _ids[i] && index < _ids[i] + _lengths[i] && !_data[i]) {
			hm_print("refused: -[MTLArgumentEncoder constantDataAtIndex:%lu]: the member is a descriptor, not a number; it "
				 "returns NULL\n", (unsigned long)index);
			return NULL;
		}
	}
	return [self darwinSlot:index element:0];
}

- (id)newArgumentEncoderForBufferAtIndex:(NSUInteger)index
{
	hm_print("refused: a nested argument encoder (member %lu): argument buffers inside argument buffers are not served; it returns nil\n",
		 (unsigned long)index);
	return nil;
}

@end

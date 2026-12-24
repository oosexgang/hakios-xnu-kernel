/*
 * Reflection: what a pipeline's functions take, in Metal's own classes, from what their AIR says.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/*
 * Pipeline reflection (MTLRenderPipelineReflection, MTLComputePipelineReflection) out of each function's own metadata
 * (arcturus_engine_function_reflection, the AIR front end's air_module_reflection). Apple's compiler writes reflection
 * beside a function and this device has none; VFX -- WeatherUI's skies and clouds -- builds every material's bindings
 * from it, and with nil says "Missing reflection in RenderPipelineDescriptor(...)" and skips the draw. The bindings
 * (MTLBinding and its buffer, texture and threadgroup forms) and the types under them (MTLStructType, MTLStructMember,
 * MTLArrayType, MTLPointerType, MTLTextureReferenceType) are Metal's public classes subclassed, read-only, filled from
 * the text's lines. An argument buffer's binding carries the set's layout as well, so that the device's
 * -newArgumentEncoderWithBufferBinding: makes an encoder of it.
 */
@interface DarwinReflTexture : MTLTextureReferenceType {
@public
	MTLDataType _textureDataType;
	MTLTextureType _textureType;
	MTLArgumentAccess _access;
	BOOL _depth;
}
@end

@implementation DarwinReflTexture
- (MTLDataType)dataType { return MTLDataTypeTexture; }
- (MTLDataType)textureDataType { return _textureDataType; }
- (MTLTextureType)textureType { return _textureType; }
- (MTLArgumentAccess)access { return _access; }
- (BOOL)isDepthTexture { return _depth; }
@end

@interface DarwinReflStruct : MTLStructType {
@public
	NSArray *_members;
}
@end

@implementation DarwinReflStruct
- (void)dealloc { [_members release]; [super dealloc]; }
- (MTLDataType)dataType { return MTLDataTypeStruct; }
- (NSArray *)members { return _members; }
- (MTLStructMember *)memberByName:(NSString *)name
{
	for (MTLStructMember *m in _members) {
		if ([[m name] isEqualToString:name]) return m;
	}
	return nil;
}
@end

@interface DarwinReflPointer : MTLPointerType {
@public
	MTLDataType _elementType;
	MTLArgumentAccess _access;
	NSUInteger _alignment, _dataSize;
	BOOL _argumentBuffer;
	MTLStructType *_struct;
}
@end

@implementation DarwinReflPointer
- (void)dealloc { [_struct release]; [super dealloc]; }
- (MTLDataType)dataType { return MTLDataTypePointer; }
- (MTLDataType)elementType { return _elementType; }
- (MTLArgumentAccess)access { return _access; }
- (NSUInteger)alignment { return _alignment; }
- (NSUInteger)dataSize { return _dataSize; }
- (BOOL)elementIsArgumentBuffer { return _argumentBuffer; }
- (MTLStructType *)elementStructType { return _struct; }
- (MTLArrayType *)elementArrayType { return nil; }
@end

@interface DarwinReflArray : MTLArrayType {
@public
	MTLDataType _elementType;
	NSUInteger _length, _stride, _indexStride;
	MTLStructType *_struct;
	MTLTextureReferenceType *_texture;
	MTLPointerType *_pointer;
}
@end

@implementation DarwinReflArray
- (void)dealloc { [_struct release]; [_texture release]; [_pointer release]; [super dealloc]; }
- (MTLDataType)dataType { return MTLDataTypeArray; }
- (MTLDataType)elementType { return _elementType; }
- (NSUInteger)arrayLength { return _length; }
- (NSUInteger)stride { return _stride; }
- (NSUInteger)argumentIndexStride { return _indexStride; }
- (MTLStructType *)elementStructType { return _struct; }
- (MTLArrayType *)elementArrayType { return nil; }
- (MTLTextureReferenceType *)elementTextureReferenceType { return _texture; }
- (MTLPointerType *)elementPointerType { return _pointer; }
@end

@interface DarwinReflMember : MTLStructMember {
@public
	NSString *_name;
	NSUInteger _offset, _argumentIndex, _size;   /* _size: an element's bytes (the reflection's own, not Metal's) */
	MTLDataType _dataType;
	MTLStructType *_struct;
	MTLArrayType *_array;
	MTLTextureReferenceType *_texture;
	MTLPointerType *_pointer;
}
@end

@implementation DarwinReflMember
- (void)dealloc { [_name release]; [_struct release]; [_array release]; [_texture release]; [_pointer release]; [super dealloc]; }
- (NSString *)name { return _name; }
- (NSUInteger)offset { return _offset; }
- (MTLDataType)dataType { return _dataType; }
- (MTLStructType *)structType { return _struct; }
- (MTLArrayType *)arrayType { return _array; }
- (MTLTextureReferenceType *)textureReferenceType { return _texture; }
- (MTLPointerType *)pointerType { return _pointer; }
- (NSUInteger)argumentIndex { return _argumentIndex; }
- (NSString *)description
{
	return [NSString stringWithFormat:@"<%@ %@ at %lu, type %lu, id %lu>", [self class], _name, (unsigned long)_offset,
					  (unsigned long)_dataType, (unsigned long)_argumentIndex];
}
@end

@implementation DarwinReflBinding
- (void)dealloc { [_name release]; [super dealloc]; }
- (NSString *)name { return _name; }
- (MTLBindingType)type { return _type; }
- (MTLArgumentAccess)access { return _access; }
- (NSUInteger)index { return _index; }
- (BOOL)isUsed { return _used; }
- (BOOL)isArgument { return NO; }
- (NSString *)description
{
	return [NSString stringWithFormat:@"<%@ %@ type %ld at %lu%s>", [self class], _name, (long)_type, (unsigned long)_index,
					  _used ? "" : ", unused"];
}
@end

#define HM_REFL_ROWS 4096       /* a set's rows, at most: an array of structs is one for every member of every element */

static BOOL
hm_refl_descriptor(MTLDataType type)
{
	return type == MTLDataTypeTexture || type == MTLDataTypeSampler || type == MTLDataTypePointer;
}

@implementation DarwinReflBufferBinding

- (void)dealloc
{
	free(_ids);
	free(_offsets);
	free(_strides);
	free(_lengths);
	free(_data);
	[_struct release];
	[_pointer release];
	[super dealloc];
}
- (NSUInteger)bufferAlignment { return _alignment; }
- (NSUInteger)bufferDataSize { return _dataSize; }
- (MTLDataType)bufferDataType { return _dataType; }
- (MTLStructType *)bufferStructType { return _struct; }
- (MTLPointerType *)bufferPointerType { return _pointer; }

/* the [[id]]s one element of a struct with these members takes: from the struct's own, BASE, to past its last member's */
static NSUInteger
hm_refl_ids(NSArray *members, NSUInteger base)
{
	NSUInteger end = base;

	for (DarwinReflMember *i in members) {
		const NSUInteger length = i->_array != nil ? MAX([i->_array arrayLength], (NSUInteger)1) : 1;
		const NSUInteger each = i->_struct != nil ? hm_refl_ids([i->_struct members], i->_argumentIndex) : 1;

		end = MAX(end, i->_argumentIndex + length * each);
	}
	return end - base;
}

/* whether a member is a descriptor, or a struct that holds one */
static BOOL
hm_refl_holds(DarwinReflMember *m)
{
	if (m->_struct == nil) return hm_refl_descriptor(m->_array != nil ? [m->_array elementType] : m->_dataType);
	for (DarwinReflMember *i in [m->_struct members]) {
		if (hm_refl_holds(i)) return YES;
	}
	return NO;
}

/* the set's members as an encoder lays them out: a member a row; a struct member that holds descriptors -- VFX's
 * texture2d_wrapper -- its members, each a row at the struct's offset plus its own (their ids are already absolute),
 * as the front end flattens it (argbuf_members); and an array of such structs, every element's members, the next
 * element's ids after the last's. MOVED and SHIFTED are what the elements before add to the ids and the offsets. */
- (void)darwinLayOut:(NSArray *)members ids:(NSUInteger)moved offset:(NSUInteger)shifted
{
	for (DarwinReflMember *m in members) {
		const MTLDataType element = m->_array != nil ? [m->_array elementType] : m->_dataType;
		const NSUInteger length = m->_array != nil ? [m->_array arrayLength] : 1;
		NSUInteger room = _setCount;

		if (m->_struct != nil && hm_refl_holds(m)) {
			NSArray *inner = [m->_struct members];
			const NSUInteger ids = hm_refl_ids(inner, m->_argumentIndex);

			for (NSUInteger e = 0; e < length && _setCount < HM_REFL_ROWS; e++) {
				[self darwinLayOut:inner ids:moved + e * ids offset:shifted + m->_offset + e * m->_size];
			}
			continue;
		}
		if (room == HM_REFL_ROWS) return;
		if ((room & 15) == 0) {
			/* (sixteen rows at a time) */
			_ids = reallocf(_ids, (room + 16) * sizeof(NSUInteger));
			_offsets = reallocf(_offsets, (room + 16) * sizeof(NSUInteger));
			_strides = reallocf(_strides, (room + 16) * sizeof(NSUInteger));
			_lengths = reallocf(_lengths, (room + 16) * sizeof(NSUInteger));
			_data = reallocf(_data, (room + 16) * sizeof(BOOL));
		}
		_ids[room] = moved + m->_argumentIndex;
		_offsets[room] = shifted + m->_offset;
		_strides[room] = hm_refl_descriptor(element) ? 8 : m->_size;
		_lengths[room] = length;
		_data[room] = !hm_refl_descriptor(element);
		_setCount++;
	}
}

- (void)darwinLayOut:(NSArray *)members
{
	_isSet = YES;
	[self darwinLayOut:members ids:0 offset:0];
}

- (id)darwinEncoderWithDevice:(id)device
{
	return [[ArcturusArgumentEncoder alloc] initWithDevice:device ids:_ids offsets:_offsets strides:_strides lengths:_lengths
							       data:_data count:_setCount length:_dataSize alignment:_alignment];
}

@end

@interface DarwinReflTextureBinding : DarwinReflBinding <MTLTextureBinding> {
@public
	MTLTextureType _textureType;
	MTLDataType _textureDataType;
	BOOL _depth;
	NSUInteger _arrayLength;
}
@end

@implementation DarwinReflTextureBinding
- (MTLTextureType)textureType { return _textureType; }
- (MTLDataType)textureDataType { return _textureDataType; }
- (BOOL)isDepthTexture { return _depth; }
- (NSUInteger)arrayLength { return _arrayLength; }
@end

@interface DarwinReflThreadgroupBinding : DarwinReflBinding <MTLThreadgroupBinding> {
@public
	NSUInteger _alignment, _dataSize;
}
@end

@implementation DarwinReflThreadgroupBinding
- (NSUInteger)threadgroupMemoryAlignment { return _alignment; }
- (NSUInteger)threadgroupMemoryDataSize { return _dataSize; }
@end

@interface DarwinReflRender : MTLRenderPipelineReflection {
@public
	NSArray *_vertex, *_fragment;
}
@end

@implementation DarwinReflRender
- (void)dealloc { [_vertex release]; [_fragment release]; [super dealloc]; }
- (NSArray *)vertexBindings { return _vertex; }
- (NSArray *)fragmentBindings { return _fragment; }
- (NSArray *)tileBindings { return @[]; }
- (NSArray *)objectBindings { return @[]; }
- (NSArray *)meshBindings { return @[]; }
- (NSArray *)vertexArguments { return @[]; }
- (NSArray *)fragmentArguments { return @[]; }
- (NSArray *)tileArguments { return @[]; }
@end

@interface DarwinReflCompute : MTLComputePipelineReflection {
@public
	NSArray *_bindings;
}
@end

@implementation DarwinReflCompute
- (void)dealloc { [_bindings release]; [super dealloc]; }
- (NSArray *)bindings { return _bindings; }
- (NSArray *)arguments { return @[]; }
@end

/* a number's MTLDataType from its MSL name ("float4x4", "packed_half3", "uchar"); None for anything else */
static MTLDataType
hm_refl_number(const char *name)
{
	static const struct { const char *name; MTLDataType type; } scalars[] = {
		{ "float", MTLDataTypeFloat }, { "half", MTLDataTypeHalf }, { "int", MTLDataTypeInt }, { "uint", MTLDataTypeUInt },
		{ "short", MTLDataTypeShort }, { "ushort", MTLDataTypeUShort }, { "char", MTLDataTypeChar }, { "uchar", MTLDataTypeUChar },
		{ "bool", MTLDataTypeBool }, { "long", MTLDataTypeLong }, { "ulong", MTLDataTypeULong },
	};
	size_t alpha = 0;

	if (name == NULL) return MTLDataTypeNone;
	if (strncmp(name, "packed_", 7) == 0) name += 7;
	if (strncmp(name, "metal::", 7) == 0) name += 7;
	while ((name[alpha] >= 'a' && name[alpha] <= 'z') || name[alpha] == '_') alpha++;
	for (size_t i = 0; i < sizeof(scalars) / sizeof(scalars[0]); i++) {
		const char *rest = name + alpha;

		if (strlen(scalars[i].name) != alpha || strncmp(scalars[i].name, name, alpha) != 0) continue;
		if (rest[0] == 0) return scalars[i].type;
		if (rest[0] >= '2' && rest[0] <= '4' && rest[1] == 0) return scalars[i].type + (MTLDataType)(rest[0] - '1');
		if (rest[0] >= '2' && rest[0] <= '4' && rest[1] == 'x' && rest[2] >= '2' && rest[2] <= '4' && rest[3] == 0) {
			const unsigned k = (unsigned)(rest[0] - '2') * 3 + (unsigned)(rest[2] - '2');

			if (scalars[i].type == MTLDataTypeFloat) return MTLDataTypeFloat2x2 + k;
			if (scalars[i].type == MTLDataTypeHalf) return MTLDataTypeHalf2x2 + k;
		}
		return MTLDataTypeNone;
	}
	return MTLDataTypeNone;
}

/* a texture's type, its elements' type, access and depth from its MSL name ("texture2d_array<half, sample>") */
static DarwinReflTexture *
hm_refl_texture(const char *name)
{
	static const struct { const char *name; MTLTextureType type; BOOL depth; } kinds[] = {
		{ "texture1d", MTLTextureType1D, NO }, { "texture1d_array", MTLTextureType1DArray, NO },
		{ "texture2d", MTLTextureType2D, NO }, { "texture2d_array", MTLTextureType2DArray, NO },
		{ "texture2d_ms", MTLTextureType2DMultisample, NO }, { "texture2d_ms_array", MTLTextureType2DMultisampleArray, NO },
		{ "texture3d", MTLTextureType3D, NO }, { "texturecube", MTLTextureTypeCube, NO },
		{ "texturecube_array", MTLTextureTypeCubeArray, NO }, { "texture_buffer", MTLTextureTypeTextureBuffer, NO },
		{ "depth2d", MTLTextureType2D, YES }, { "depth2d_array", MTLTextureType2DArray, YES },
		{ "depth2d_ms", MTLTextureType2DMultisample, YES }, { "depth2d_ms_array", MTLTextureType2DMultisampleArray, YES },
		{ "depthcube", MTLTextureTypeCube, YES }, { "depthcube_array", MTLTextureTypeCubeArray, YES },
	};
	DarwinReflTexture *t = [[[DarwinReflTexture alloc] init] autorelease];
	if (name != NULL && strncmp(name, "metal::", 7) == 0) name += 7;
	const char *lt = name != NULL ? strchr(name, '<') : NULL;
	const size_t head = lt != NULL ? (size_t)(lt - name) : (name != NULL ? strlen(name) : 0);

	t->_textureType = MTLTextureType2D;
	t->_textureDataType = MTLDataTypeFloat;
	t->_access = MTLArgumentAccessReadOnly;
	if (name == NULL) return t;
	for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
		if (strlen(kinds[i].name) == head && strncmp(kinds[i].name, name, head) == 0) {
			t->_textureType = kinds[i].type;
			t->_depth = kinds[i].depth;
		}
	}
	if (lt != NULL) {
		char element[32] = "";
		const char *comma = strchr(lt, ',');
		size_t n = comma != NULL ? (size_t)(comma - lt - 1) : strcspn(lt + 1, ">");
		MTLDataType dt;

		snprintf(element, sizeof(element), "%.*s", (int)MIN(n, sizeof(element) - 1), lt + 1);
		if ((dt = hm_refl_number(element)) != MTLDataTypeNone) t->_textureDataType = dt;
		if (comma != NULL) {
			while (*++comma == ' ') {}
			t->_access = strncmp(comma, "read_write", 10) == 0 ? MTLArgumentAccessReadWrite :
				     strncmp(comma, "write", 5) == 0 ? MTLArgumentAccessWriteOnly : MTLArgumentAccessReadOnly;
		}
	}
	return t;
}

static DarwinReflStruct *
hm_refl_struct(NSArray *members)
{
	DarwinReflStruct *st = [[[DarwinReflStruct alloc] init] autorelease];

	st->_members = [members copy];
	return st;
}

static NSUInteger
hm_refl_uint(NSArray *f, NSUInteger i)
{
	return i < [f count] ? (NSUInteger)strtoull([f[i] UTF8String], NULL, 10) : 0;
}

/* the M lines at DEPTH from *AT on, as members; *AT is left at the first line that is not one of them */
static NSArray *
hm_refl_members(NSArray *lines, NSUInteger *at, NSUInteger depth)
{
	NSMutableArray *members = [NSMutableArray array];

	while (*at < [lines count]) {
		NSArray *f = lines[*at];
		NSUInteger d;

		if ([f count] < 12 || ![f[0] isEqualToString:@"M"]) break;
		if ((d = hm_refl_uint(f, 1)) < depth) break;
		(*at)++;
		if (d > depth) continue;   /* (deeper lines under a member that takes none) */
		{
			const NSUInteger offset = hm_refl_uint(f, 2), size = hm_refl_uint(f, 3), count = hm_refl_uint(f, 4);
			const long long ident = strtoll([f[5] UTF8String], NULL, 10);
			const char kind = [f[6] length] ? [f[6] characterAtIndex:0] : 'o', *type = [f[8] UTF8String];
			NSArray *inner = kind == 'x' || kind == 'b' ? hm_refl_members(lines, at, depth + 1) : nil;
			DarwinReflMember *m = [[DarwinReflMember alloc] init];
			MTLDataType element;
			id st = nil, tex = nil, ptr = nil;

			m->_name = [f[7] copy];
			m->_offset = offset;
			m->_size = size;
			m->_argumentIndex = ident >= 0 ? (NSUInteger)ident : 0;
			switch (kind) {
			case 'x':
				element = MTLDataTypeStruct;
				st = hm_refl_struct(inner);
				break;
			case 't':
				element = MTLDataTypeTexture;
				tex = hm_refl_texture(type);
				break;
			case 's':
				element = MTLDataTypeSampler;
				break;
			case 'b': {
				DarwinReflPointer *p = [[[DarwinReflPointer alloc] init] autorelease];

				element = MTLDataTypePointer;
				p->_struct = [inner count] ? [hm_refl_struct(inner) retain] : nil;
				p->_elementType = p->_struct != nil ? MTLDataTypeStruct : hm_refl_number(type);
				p->_access = MTLArgumentAccessReadOnly;
				p->_dataSize = hm_refl_uint(f, 9);
				p->_alignment = hm_refl_uint(f, 10);
				p->_argumentBuffer = hm_refl_uint(f, 11) != 0;
				ptr = p;
				break;
			}
			default:
				element = hm_refl_number(type);
				break;
			}
			if (count > 0) {
				DarwinReflArray *a = [[DarwinReflArray alloc] init];

				a->_elementType = element;
				a->_length = count;
				a->_stride = size;
				a->_indexStride = st != nil ? MAX(hm_refl_ids(inner, m->_argumentIndex), (NSUInteger)1) : 1;
				a->_struct = [st retain];
				a->_texture = [tex retain];
				a->_pointer = [ptr retain];
				m->_dataType = MTLDataTypeArray;
				m->_array = a;
				m->_struct = [st retain];   /* (kept for the encoder's layout; Metal's own answers nil here) */
			} else {
				m->_dataType = element;
				m->_struct = [st retain];
				m->_texture = [tex retain];
				m->_pointer = [ptr retain];
			}
			[members addObject:m];
			[m release];
		}
	}
	return members;
}

/* the bindings TEXT lists (arcturus_engine_function_reflection's lines: tools/mesa/air/air_to_nir.c, "reflection") */
NSArray *
hm_refl_parse(const char *text)
{
	NSMutableArray *lines = [NSMutableArray array], *bindings = [NSMutableArray array];
	NSUInteger at = 0;

	for (NSString *l in [[NSString stringWithUTF8String:text] componentsSeparatedByString:@"\n"]) {
		if ([l length] != 0) [lines addObject:[l componentsSeparatedByString:@"\t"]];
	}
	while (at < [lines count]) {
		NSArray *f = lines[at++];
		const unichar tag = [f[0] length] ? [f[0] characterAtIndex:0] : 0;

		if ((tag == 'A' || tag == 'B') && [f count] >= 10) {
			NSArray *members = hm_refl_members(lines, &at, 0);
			DarwinReflBufferBinding *b = [[DarwinReflBufferBinding alloc] init];
			DarwinReflPointer *p = [[DarwinReflPointer alloc] init];

			b->_name = [f[8] copy];
			b->_type = MTLBindingTypeBuffer;
			b->_index = hm_refl_uint(f, 1);
			b->_access = (MTLArgumentAccess)hm_refl_uint(f, 3);
			b->_used = hm_refl_uint(f, 4) != 0;
			b->_dataSize = hm_refl_uint(f, 5);
			b->_alignment = hm_refl_uint(f, 6);
			b->_struct = [members count] ? [hm_refl_struct(members) retain] : nil;
			b->_dataType = b->_struct != nil ? MTLDataTypeStruct : hm_refl_number([f[9] UTF8String]);
			p->_elementType = b->_dataType;
			p->_access = b->_access;
			p->_alignment = b->_alignment;
			p->_dataSize = b->_dataSize;
			p->_argumentBuffer = tag == 'A';
			p->_struct = [b->_struct retain];
			b->_pointer = p;
			if (tag == 'A') [b darwinLayOut:members];
			[bindings addObject:b];
			[b release];
		} else if (tag == 'T' && [f count] >= 7) {
			DarwinReflTextureBinding *t = [[DarwinReflTextureBinding alloc] init];
			DarwinReflTexture *tt = hm_refl_texture([f[6] UTF8String]);

			t->_name = [f[5] copy];
			t->_type = MTLBindingTypeTexture;
			t->_index = hm_refl_uint(f, 1);
			t->_arrayLength = MAX(hm_refl_uint(f, 2), (NSUInteger)1);
			t->_access = (MTLArgumentAccess)hm_refl_uint(f, 3);
			t->_used = hm_refl_uint(f, 4) != 0;
			t->_textureType = tt->_textureType;
			t->_textureDataType = tt->_textureDataType;
			t->_depth = tt->_depth;
			[bindings addObject:t];
			[t release];
		} else if (tag == 'S' && [f count] >= 5) {
			DarwinReflBinding *b = [[DarwinReflBinding alloc] init];

			b->_name = [f[4] copy];
			b->_type = MTLBindingTypeSampler;
			b->_index = hm_refl_uint(f, 1);
			b->_used = hm_refl_uint(f, 3) != 0;
			[bindings addObject:b];
			[b release];
		} else if (tag == 'G' && [f count] >= 5) {
			DarwinReflThreadgroupBinding *g = [[DarwinReflThreadgroupBinding alloc] init];

			g->_name = [f[4] copy];
			g->_type = MTLBindingTypeThreadgroupMemory;
			g->_index = hm_refl_uint(f, 1);
			g->_dataSize = hm_refl_uint(f, 2);
			g->_alignment = hm_refl_uint(f, 3);
			g->_used = YES;
			[bindings addObject:g];
			[g release];
		}
	}
	return bindings;
}

/* a function's bindings, as its reflection lists them; nil (said) when its metadata cannot be read */
static NSArray *
hm_refl_bindings(NSData *air, NSString *function)
{
	NSArray *bindings;
	char *text;
	int n;

	if (air == nil || [air length] == 0) return nil;
	if ((n = arcturus_engine_function_reflection([air bytes], [air length], NULL, 0)) < 0) {
		hm_print("refused: the reflection of %s: %s; it is nil\n", [function UTF8String], arcturus_engine_error());
		return nil;
	}
	text = malloc((size_t)n + 1);
	arcturus_engine_function_reflection([air bytes], [air length], text, (size_t)n + 1);
	bindings = hm_refl_parse(text);
	free(text);
	return bindings;
}

/* a function's bindings, read once and kept on the function */
static NSArray *
hm_refl_function(id function)
{
	static char key;
	SEL bitcode = sel_getUid("bitcodeData");
	NSArray *kept;

	if (function == nil) return @[];
	if ((kept = objc_getAssociatedObject(function, &key)) != nil) return kept;
	if (![function respondsToSelector:bitcode]) return nil;
	kept = hm_refl_bindings(((NSData *(*)(id, SEL))objc_msgSend)(function, bitcode), [function name]);
	if (kept != nil) objc_setAssociatedObject(function, &key, kept, OBJC_ASSOCIATION_RETAIN);
	return kept;
}

MTLRenderPipelineReflection *
hm_refl_render(MTLRenderPipelineDescriptor *descriptor)
{
	NSArray *vertex = hm_refl_function([descriptor vertexFunction]), *fragment = hm_refl_function([descriptor fragmentFunction]);
	DarwinReflRender *r;

	if (vertex == nil || fragment == nil) return nil;
	r = [[[DarwinReflRender alloc] init] autorelease];
	r->_vertex = [vertex retain];
	r->_fragment = [fragment retain];
	return r;
}

MTLComputePipelineReflection *
hm_refl_compute(id function)
{
	NSArray *bindings = hm_refl_function(function);
	DarwinReflCompute *r;

	if (bindings == nil) return nil;
	r = [[[DarwinReflCompute alloc] init] autorelease];
	r->_bindings = [bindings retain];
	return r;
}

/* the types whose slices Metal numbers as layers (a 2D or 1D array's, a cube's or cube array's faces): copied a layer
 * at a time by the core's slice copy, Z the slice */
BOOL
hm_layered(unsigned type)
{
	return type == MTLTextureType2DArray || type == MTLTextureTypeCube || type == MTLTextureType1DArray || type == MTLTextureTypeCubeArray;
}

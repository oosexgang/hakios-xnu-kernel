/*
 * The device's pipelines: where the engine's compiler is asked to work.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/* --- render pipeline states: a vertex and a fragment function linked for one colour attachment --- */

/* Metal's buffer tables have 31 entries (profile 0's maxVertexBuffers) and a vertex descriptor as many attribute and
 * layout slots; the SDK's MTLVertexDescriptor arrays are indexed up to that. */
#define HM_MAX_VERTEX_ATTRIBUTES 31

/* A vertex descriptor that fetches nothing: nil, or one whose attributes are all MTLVertexFormatInvalid and whose layouts
 * all have stride 0 (what -[MTLVertexDescriptor init] gives). Metal hands the pipeline a copy of whatever the application
 * set, so "no vertex descriptor" arrives in either shape. Anything else names a vertex fetch ([[stage_in]] attributes
 * through VFD_DECODE/VFD_FETCH); the first such attribute is named, for the log line that says a pipeline fetches. */
static NSString *
hm_vertex_descriptor_fetch(MTLVertexDescriptor *vd)
{
	if (vd == nil) {
		return nil;
	}
	for (NSUInteger i = 0; i < HM_MAX_VERTEX_ATTRIBUTES; i++) {
		MTLVertexAttributeDescriptor *a = [[vd attributes] objectAtIndexedSubscript:i];
		MTLVertexBufferLayoutDescriptor *l = [[vd layouts] objectAtIndexedSubscript:i];

		if (a != nil && [a format] != MTLVertexFormatInvalid) {
			return [NSString stringWithFormat:@"a vertex descriptor with attribute %lu (format %lu, offset %lu, buffer %lu)",
							  (unsigned long)i, (unsigned long)[a format], (unsigned long)[a offset], (unsigned long)[a bufferIndex]];
		}
		if (l != nil && [l stride] != 0) {
			return [NSString stringWithFormat:@"a vertex descriptor with layout %lu (stride %lu)", (unsigned long)i, (unsigned long)[l stride]];
		}
	}
	return nil;
}

/* The descriptor's attributes and layouts, Metal's numbers straight through (arcturus_engine.h): every slot, described or
 * not, so that a pipeline state made from a reused descriptor carries no stale attribute. NO with the core's sentence. */
static BOOL
hm_set_vertex_descriptor(arcturus_engine_program *program, MTLVertexDescriptor *vd)
{
	for (unsigned i = 0; i < HM_MAX_VERTEX_ATTRIBUTES; i++) {
		MTLVertexAttributeDescriptor *a = vd != nil ? [[vd attributes] objectAtIndexedSubscript:i] : nil;
		MTLVertexBufferLayoutDescriptor *l = vd != nil ? [[vd layouts] objectAtIndexedSubscript:i] : nil;

		if (arcturus_engine_program_set_vertex_attribute(program, i, a != nil ? (unsigned)[a format] : 0, a != nil ? (unsigned)[a offset] : 0,
							      a != nil ? (unsigned)[a bufferIndex] : 0) != 0 ||
		    arcturus_engine_program_set_vertex_layout(program, i, l != nil ? (unsigned)[l stride] : 0,
							   l != nil ? (unsigned)[l stepFunction] : 1, l != nil ? (unsigned)[l stepRate] : 1) != 0) {
			return NO;
		}
	}
	return YES;
}

/* What a function a pipeline is handed is made of, once per class: its class chain with each class's ivars, and the
 * public functionConstantsDictionary. Which of them carries the values a pipeline specialised the function with
 * (-[MTLLibrary newFunctionWithName:constantValues:error:]) is not known from the SDK, and the compiler here takes
 * every constant as unsupplied until it is: this is the reading that says where they are. */
static void
hm_describe_function(id f)
{
	if (!hm_fps_on() && !hm_tracing()) {
		return;
	}
	static Class said[8];
	Class c = f != nil ? object_getClass(f) : Nil;

	if (c == Nil) {
		return;
	}
	for (int i = 0; i < 8; i++) {
		if (said[i] == c) {
			return;
		}
		if (said[i] == Nil) {
			said[i] = c;
			break;
		}
	}
	for (Class k = c; k != Nil && k != [NSObject class]; k = class_getSuperclass(k)) {
		unsigned n = 0;
		Ivar *ivars = class_copyIvarList(k, &n);
		char names[768] = "";

		for (unsigned i = 0; i < n; i++) {
			strlcat(names, i ? ", " : "", sizeof(names));
			strlcat(names, ivar_getName(ivars[i]), sizeof(names));
		}
		free(ivars);
		hm_print("a pipeline's function %s: class %s, ivars: %s\n", [[f name] UTF8String], class_getName(k), names);
	}
	if ([f respondsToSelector:@selector(functionConstantsDictionary)]) {
		NSDictionary *fc = [f functionConstantsDictionary];

		hm_print("  ... functionConstantsDictionary: %lu entries%s%s\n", (unsigned long)[fc count], [fc count] ? ", e.g. " : "",
			 [fc count] ? [[[[fc allKeys] firstObject] description] UTF8String] : "");
	}
}

/*
 * The one entry point every form below ends in. The order is: the descriptor's own rules (above), then the compiler
 * (arcturus_engine_program_new_bitcode: AIR to NIR to ir3 for both stages, the link, the format against the fragment
 * output's class -- its refusals name the construct), then Metal's base initialiser with a descriptor already known to
 * pass its asserts. Nothing is asked of Metal's -compiler, which this device has not got.
 */
/*
 * The visible functions a render pipeline links -- its stages' MTLLinkedFunctions, functions and privateFunctions --
 * as names and AIR, into OUT (at most MOST); how many. A stage calls one by name through a function it only declares
 * (RenderBox's custom effects: custom_fn, custom_blend, the stitched wrappers of IconRendering's glass), and the
 * compiler links it in (arcturus_engine_program_new_bitcode_linked). Their AIR is kept alive by KEEP.
 */
static unsigned
hm_linked_of(MTLRenderPipelineDescriptor *d, NSString *label, arcturus_engine_linked *out, unsigned most, NSMutableArray *keep)
{
	unsigned n = 0;
	SEL bitcode = sel_getUid("bitcodeData");

	for (id lf in @[ [d vertexLinkedFunctions] ?: [NSNull null], [d fragmentLinkedFunctions] ?: [NSNull null] ]) {
		if (lf == [NSNull null]) {
			continue;
		}
		NSMutableArray *all = [NSMutableArray arrayWithArray:[lf functions] ?: @[]];
		if ([lf respondsToSelector:@selector(privateFunctions)]) {
			[all addObjectsFromArray:[lf privateFunctions] ?: @[]];
		}
		for (id f in all) {
			NSData *air = [f respondsToSelector:bitcode] ? hm_bitcode_for(f, label, NO) : nil;
			const char *name = [[f name] UTF8String];

			if (n == most || air == nil || [air length] == 0 || name == NULL) {
				HM_ONCE("a linked function %s was not taken (%s)\n", name ? name : "?",
				    n == most ? "too many" : "no AIR to read");
				continue;
			}
			[keep addObject:air];
			[keep addObject:[f name]];
			out[n].name = name;
			out[n].bitcode = [air bytes];
			out[n].size = [air length];
			n++;
		}
	}
	return n;
}

@implementation ArcturusDevice (ArcturusPipelines)

- (id)darwinRefuse:(NSError **)error what:(const char *)what why:(NSString *)why
{
	hm_print("refused: %s: %s\n", what, [why UTF8String]);
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"ArcturusEngine" code:1 userInfo:@{ NSLocalizedDescriptionKey: why }];
	}
	return nil;
}

- (id)darwinPipelineForFunction:(id)function descriptor:(id)descriptor error:(NSError **)error
{
	HM_MAIN_TIMED("newComputePipelineState");
	SEL bitcode = sel_getUid("bitcodeData");
	NSData *air;
	arcturus_engine_kernel *kernel;

	if (function == nil) {
		return [self darwinRefuse:error what:"a compute pipeline" why:@"the descriptor names no compute function"];
	}
	if (!arcturus_engine_has_compiler()) {
		return [self darwinRefuse:error what:"a compute pipeline"
				      why:@"libarcturus-engine was built without the compiler (make ios MESA=1)"];
	}
	if (![function respondsToSelector:bitcode]) {
		return [self darwinRefuse:error what:"a compute pipeline"
				      why:@"the function does not answer bitcodeData, so its AIR cannot be read"];
	}
	air = hm_bitcode_for(function, nil, NO);
	if (air == nil || [air length] == 0) {
		return [self darwinRefuse:error what:"a compute pipeline" why:@"the function has no bitcode"];
	}
	{
		arcturus_engine_constant constants[64];
		unsigned count = hm_function_constants(function, constants, 64);
		/* the descriptor's stageInputDescriptor, for a kernel with [[stage_in]] (its attributes are fetched from the
		 * buffers it names): every attribute and layout described, Metal's numbers as they are */
		arcturus_engine_stage_in stageIn;
		BOOL haveStageIn = NO;

		memset(&stageIn, 0, sizeof(stageIn));
		if (descriptor != nil && [descriptor respondsToSelector:@selector(stageInputDescriptor)]) {
			MTLStageInputOutputDescriptor *sd = [(MTLComputePipelineDescriptor *)descriptor stageInputDescriptor];

			for (NSUInteger i = 0; sd != nil && i < 31; i++) {
				MTLAttributeDescriptor *a = [[sd attributes] objectAtIndexedSubscript:i];
				MTLBufferLayoutDescriptor *l = [[sd layouts] objectAtIndexedSubscript:i];

				if (a != nil && [a format] != MTLAttributeFormatInvalid) {
					stageIn.attributes[stageIn.num_attributes].location = (unsigned)i;
					stageIn.attributes[stageIn.num_attributes].format = (unsigned)[a format];
					stageIn.attributes[stageIn.num_attributes].offset = (unsigned)[a offset];
					stageIn.attributes[stageIn.num_attributes].buffer_index = (unsigned)[a bufferIndex];
					stageIn.num_attributes++;
				}
				if (l != nil && [l stride] != 0) {
					stageIn.layouts[stageIn.num_layouts].buffer_index = (unsigned)i;
					stageIn.layouts[stageIn.num_layouts].stride = (unsigned)[l stride];
					stageIn.layouts[stageIn.num_layouts].step_function = (unsigned)[l stepFunction];
					stageIn.layouts[stageIn.num_layouts].step_rate = (unsigned)[l stepRate];
					stageIn.num_layouts++;
				}
			}
			if (sd != nil) {
				stageIn.index_type = (unsigned)[sd indexType];
				stageIn.index_buffer_index = (unsigned)[sd indexBufferIndex];
				haveStageIn = stageIn.num_attributes != 0;
			}
		}
		kernel = arcturus_engine_kernel_compile_bitcode_stage_in([air bytes], [air length], constants, count,
								      haveStageIn ? &stageIn : NULL);
		if (kernel != NULL) {
			hm_dump_function("cs", function, "metal_dump=fn", constants, count);
		}
	}
	if (kernel == NULL) {
		/* the compiler's own sentence, passed through: it names the construct it refused */
		hm_dump_refused("cs", function);
		return [self darwinRefuse:error what:"a compute pipeline"
				      why:[NSString stringWithFormat:@"%@: %s", [function name], arcturus_engine_error()]];
	}
	if (hm_fps_on() || hm_tracing() || hm_boot_arg_set("metal_skip=")) {
		hm_print("compiled %s: %u resources, %u threads a threadgroup at most, execution width %u, %u bytes of threadgroup memory\n",
			 arcturus_engine_kernel_name(kernel), arcturus_engine_kernel_resource_count(kernel), arcturus_engine_kernel_max_threads(kernel),
			 arcturus_engine_kernel_execution_width(kernel), arcturus_engine_kernel_threadgroup_memory(kernel));
	}
	return [[ArcturusComputePipelineState alloc] initWithDarwinDevice:self kernel:kernel descriptor:descriptor];
}

/* The base class demands a descriptor; Apple's own -newComputePipelineStateWithFunction: builds a
 * MTLComputePipelineDescriptorInternal, so that class is used when it is there and the public one otherwise. */
- (id)newComputePipelineStateWithFunction:(id)function error:(NSError **)error
{
	Class internal = objc_getClass("MTLComputePipelineDescriptorInternal");
	id descriptor = internal != Nil ? [[internal alloc] init] : (id)[[MTLComputePipelineDescriptor alloc] init];
	id state;

	if (descriptor == nil) {
		return [self darwinRefuse:error what:"a compute pipeline" why:@"no pipeline descriptor class to build one from"];
	}
	[descriptor setComputeFunction:function];
	state = [self darwinPipelineForFunction:function descriptor:descriptor error:error];
	[descriptor release];
	return state;
}

- (id)newComputePipelineStateWithFunction:(id)function options:(MTLPipelineOption)options
			       reflection:(MTLComputePipelineReflection **)reflection error:(NSError **)error
{
	id state = [self newComputePipelineStateWithFunction:function error:error];

	(void)options;
	if (reflection != NULL) {
		*reflection = state != nil ? hm_refl_compute(function) : nil;   /* read off the function's metadata */
	}
	return state;
}

- (void)newComputePipelineStateWithFunction:(id)function completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newComputePipelineStateWithFunction:function error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
	[state release];
}

- (void)newComputePipelineStateWithFunction:(id)function options:(MTLPipelineOption)options
			  completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler
{
	NSError *error = nil;
	MTLComputePipelineReflection *reflection = nil;
	id state = [self newComputePipelineStateWithFunction:function options:options reflection:&reflection error:&error];

	if (handler != NULL) {
		handler(state, reflection, error);
	}
	[state release];
}

- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor options:(MTLPipelineOption)options
				 reflection:(MTLComputePipelineReflection **)reflection error:(NSError **)error
{
	id state = [self darwinPipelineForFunction:[descriptor computeFunction] descriptor:descriptor error:error];

	(void)options;
	if (reflection != NULL) {
		*reflection = state != nil ? hm_refl_compute([descriptor computeFunction]) : nil;
	}
	return state;
}

- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor error:(NSError **)error
{
	return [self darwinPipelineForFunction:[descriptor computeFunction] descriptor:descriptor error:error];
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor options:(MTLPipelineOption)options
			    completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler
{
	NSError *error = nil;
	MTLComputePipelineReflection *reflection = nil;
	id state = [self newComputePipelineStateWithDescriptor:descriptor options:options reflection:&reflection error:&error];

	if (handler != NULL) {
		handler(state, reflection, error);
	}
	[state release];
}

/*
 * Why a render pipeline descriptor cannot be served, or nil. Everything the base initialiser does not read is read here,
 * by name, BEFORE any compilation and before super is given the descriptor: the step-one contract (arcturus_engine.h) is one
 * colour attachment of a served format, no depth, no stencil, one sample, no dual-source blend, and a vertex
 * plus a fragment function; a descriptor asking for more gets nil with the sentence that names the first thing it asked
 * for, rather than a pipeline that silently draws without it. Each check is one a client can trip on purpose (the test
 * program's blendingEnabled line is one of them).
 */
- (NSString *)darwinRenderPipelineWhy:(MTLRenderPipelineDescriptor *)d
{

	if (d == nil || ![d isKindOfClass:[MTLRenderPipelineDescriptor class]]) {
		return [NSString stringWithFormat:@"the descriptor is %s, not an MTLRenderPipelineDescriptor (Metal's own init would abort on it)",
						  d != nil ? class_getName(object_getClass(d)) : "nil"];
	}
	if ([d vertexFunction] == nil) {
		return @"the descriptor names no vertex function";
	}
	if ([[d vertexFunction] functionType] != MTLFunctionTypeVertex) {
		return [NSString stringWithFormat:@"the vertex function %@ is of type %lu, not a vertex function (1)", [[d vertexFunction] name],
						  (unsigned long)[[d vertexFunction] functionType]];
	}
	/* no fragment function is a depth-only pipeline: arcturus-engine draws a built-in one that writes nothing */
	if ([d fragmentFunction] != nil && [[d fragmentFunction] functionType] != MTLFunctionTypeFragment) {
		return [NSString stringWithFormat:@"the fragment function %@ is of type %lu, not a fragment function (2)", [[d fragmentFunction] name],
						  (unsigned long)[[d fragmentFunction] functionType]];
	}
	/* colour attachment 0 may be Invalid: a pipeline drawing depth alone (a shadow map's), or one whose first target is a
	 * later index -- its [[color(0)]], if the function writes one, goes nowhere, as Metal discards it */
	/* Attachments past 0 are arcturus-engine's to judge at the draw: one the fragment function writes ([[color(n)]]) is
	 * drawn into, its output's class against the attachment's format; one it does not write -- QuartzCore's
	 * downsample_4_frag_lph pass names a second target and writes colour 0 alone -- is left unwritten, as Metal leaves
	 * an output the function does not write. Their blends are handed over after the compile. */
	/* blending and the write mask are arcturus-engine's (arcturus_engine_program_set_blend after the compile), dual-source
	 * factors included: the draw takes a stage's [[color(0), index(1)]] as the second source */
	/* (Depth16Unorm as well: its textures are Depth32Float here, hm_depth16 at -newTextureWithDescriptor:) */
	if ([d depthAttachmentPixelFormat] != MTLPixelFormatInvalid && [d depthAttachmentPixelFormat] != MTLPixelFormatDepth32Float &&
	    [d depthAttachmentPixelFormat] != MTLPixelFormatDepth32Float_Stencil8 && [d depthAttachmentPixelFormat] != MTLPixelFormatDepth16Unorm) {
		return [NSString stringWithFormat:@"a depth attachment pixel format of %lu; Depth32Float (252), Depth32Float_Stencil8 "
						  "(260) and Depth16Unorm (250, kept as Depth32Float) are the depth formats served",
				 (unsigned long)[d depthAttachmentPixelFormat]];
	}
	/* the stencil is the S8 plane of a Depth32Float_Stencil8 texture, so a stencil format is that one, alone or with the
	 * same depth format beside it */
	if ([d stencilAttachmentPixelFormat] != MTLPixelFormatInvalid && [d stencilAttachmentPixelFormat] != MTLPixelFormatDepth32Float_Stencil8) {
		return [NSString stringWithFormat:@"a stencil attachment pixel format of %lu; Depth32Float_Stencil8 (260) is the stencil "
						  "format served", (unsigned long)[d stencilAttachmentPixelFormat]];
	}
	if ([d rasterSampleCount] != 1 && [d rasterSampleCount] != 2 && [d rasterSampleCount] != 4) {
		return [NSString stringWithFormat:@"rasterSampleCount %lu; 1, 2 and 4 samples are served", (unsigned long)[d rasterSampleCount]];
	}
	/* the vertex descriptor is not judged here: it is handed to arcturus-engine after the compile (hm_set_vertex_descriptor),
	 * which knows which attributes the vertex function reads and refuses an unserved one at the draw, by name */
	if ([d isAlphaToCoverageEnabled] || [d isAlphaToOneEnabled]) {
		return @"alphaToCoverage or alphaToOne is enabled; neither is served (no MSAA, no blend state)";
	}
	if (![d isRasterizationEnabled]) {
		return @"rasterizationEnabled is NO; a pipeline that rasterizes nothing has nothing to draw here (no stream-out)";
	}
	if ([d inputPrimitiveTopology] != MTLPrimitiveTopologyClassUnspecified && [d inputPrimitiveTopology] != MTLPrimitiveTopologyClassTriangle) {
		return [NSString stringWithFormat:@"input primitive topology class %lu; triangles (3, or unspecified 0) are what step one draws",
						  (unsigned long)[d inputPrimitiveTopology]];
	}
	if ([d maxVertexAmplificationCount] > 1) {
		return [NSString stringWithFormat:@"maxVertexAmplificationCount %lu; profile 0 amplifies nothing (1)", (unsigned long)[d maxVertexAmplificationCount]];
	}
	/* linked functions are compiled into the stage that calls them (hm_linked_of); binary ones are a GPU's own code */
	if ([[[d vertexLinkedFunctions] binaryFunctions] count] != 0 || [[[d fragmentLinkedFunctions] binaryFunctions] count] != 0) {
		return @"linked binary functions are not served (another GPU's code); visible functions given as AIR are";
	}
	if ([[d vertexPreloadedLibraries] count] != 0 || [[d fragmentPreloadedLibraries] count] != 0) {
		return @"preloaded dynamic libraries are not served";
	}
	if ([d supportIndirectCommandBuffers]) {
		HM_ONCE("a render pipeline was asked to support indirect command buffers; the flag is kept by the base class, and the "
			"encoder refuses -executeCommandsInBuffer: by name\n");
	}
	if ([[d binaryArchives] count] != 0) {
		HM_ONCE("a render pipeline descriptor carries %lu binary archives; none is consulted, the AIR is compiled here\n",
			(unsigned long)[[d binaryArchives] count]);
	}
	return nil;
}

- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
	HM_MAIN_TIMED("newRenderPipelineState");
	const double linkBegan = hm_now();   /* (the "linked" line says how long making the pipeline took: a frame waits for it) */
	SEL bitcode = sel_getUid("bitcodeData");
	NSString *why = [self darwinRenderPipelineWhy:descriptor];
	id vs, fs;
	NSData *vsAir, *fsAir;
	arcturus_engine_program *program;
	unsigned format;

	hm_describe_function([descriptor fragmentFunction]);
	if (why != nil) {
		return [self darwinRefuse:error what:"a render pipeline" why:why];
	}
	if (!arcturus_engine_has_compiler()) {
		return [self darwinRefuse:error what:"a render pipeline" why:@"libarcturus-engine was built without the compiler (make ios MESA=1)"];
	}
	vs = [descriptor vertexFunction];
	fs = [descriptor fragmentFunction];
	if (![vs respondsToSelector:bitcode] || (fs != nil && ![fs respondsToSelector:bitcode])) {
		return [self darwinRefuse:error what:"a render pipeline"
				      why:@"a function does not answer bitcodeData, so its AIR cannot be read (not an _MTLFunction of this Metal?)"];
	}
	vsAir = hm_bitcode_for(vs, [descriptor label], YES);
	fsAir = fs != nil ? hm_bitcode_for(fs, [descriptor label], NO) : nil;   /* nil: the built-in fragment function */
	if (vsAir == nil || [vsAir length] == 0 || (fs != nil && (fsAir == nil || [fsAir length] == 0))) {
		return [self darwinRefuse:error what:"a render pipeline"
				      why:[NSString stringWithFormat:@"%@ or %@ has no bitcode", [vs name], [fs name]]];
	}
	format = (unsigned)[[[descriptor colorAttachments] objectAtIndexedSubscript:0] pixelFormat];
	{
		arcturus_engine_constant vsConstants[64], fsConstants[64];
		unsigned vsCount = hm_function_constants(vs, vsConstants, 64), fsCount = hm_function_constants(fs, fsConstants, 64);

		arcturus_engine_linked linked[16];
		NSMutableArray *keep = [NSMutableArray array];
		const unsigned linkedCount = hm_linked_of(descriptor, [descriptor label], linked, 16, keep);

		if (linkedCount != 0 && (hm_fps_on() || hm_tracing())) {
			static unsigned told;

			if (told++ < 8) {
				NSMutableString *names = [NSMutableString string];

				for (unsigned i = 0; i < linkedCount; i++) {
					[names appendFormat:@" %s (%zu bytes of AIR)", linked[i].name, linked[i].size];
				}
				hm_print("a render pipeline, %s + %s, links%s\n", [[vs name] UTF8String], [[fs name] UTF8String], [names UTF8String]);
			}
		}
		/* for the pipeline's sample count: a fragment function that reads a multisample target (VectorKit's roads,
		 * shores and hillshade blend with what is under them by fetching it) reads its own sample of it */
		program = arcturus_engine_program_new_bitcode_samples([vsAir bytes], [vsAir length], vsConstants, vsCount,
								   fsAir != nil ? [fsAir bytes] : NULL, fsAir != nil ? [fsAir length] : 0, fsConstants,
								   fsCount, linked, linkedCount, format, (unsigned)hm_target_samples([descriptor rasterSampleCount]));
		if (program != NULL) {
			hm_dump_function("vs", vs, "metal_dump=fn", vsConstants, vsCount);
			if (fs != nil) hm_dump_function("fs", fs, "metal_dump=fn", fsConstants, fsCount);
		}
		if (program == NULL) {
			/* the core's sentence, passed through: the stage and the construct it refused, or the format by name -- and the
			 * fragment function's constants, which decide what it is */
			NSMutableString *fc = [NSMutableString string];

			for (unsigned i = 0; i < fsCount; i++) {
				if (fsConstants[i].bits != 0) [fc appendFormat:@" %u=%llu", fsConstants[i].index, (unsigned long long)fsConstants[i].bits];
			}
			/* ...and the vertex function's, which decide what IT is (VFX's custom_mesh_vert writes its position or
			 * not by them) */
			[fc appendString:@"; vertex constants not 0:"];
			for (unsigned i = 0; i < vsCount; i++) {
				if (vsConstants[i].bits != 0) [fc appendFormat:@" %u=%llu", vsConstants[i].index, (unsigned long long)vsConstants[i].bits];
			}
			hm_dump_refused("vs", vs);
			hm_dump_refused("fs", fs);
			for (unsigned i = 0; i < linkedCount; i++) {
				hm_print("airdump of the linked %s follows\n", linked[i].name);
				hm_air_dump_bytes(linked[i].bitcode, linked[i].size);
			}
			if (linkedCount != 0 && fsAir != nil) {
				hm_print("airdump of the fragment function %s follows\n", [[fs name] UTF8String]);
				hm_air_dump_bytes([fsAir bytes], [fsAir length]);
			}
			return [self darwinRefuse:error what:"a render pipeline"
					      why:[NSString stringWithFormat:@"%@ + %@ for pixel format %u (fragment constants not 0:%@): %s", [vs name], [fs name],
							       format, fc, arcturus_engine_error()]];
		}
	}
	arcturus_engine_program_set_samples(program, (unsigned)hm_target_samples([descriptor rasterSampleCount]));   /* 1, 2 or 4: judged above */
	if (!hm_set_vertex_descriptor(program, [descriptor vertexDescriptor])) {
		NSString *why2 = [NSString stringWithFormat:@"the vertex descriptor: %s", arcturus_engine_error()];
		arcturus_engine_program_free(program);
		return [self darwinRefuse:error what:"a render pipeline" why:why2];
	}
	{
		MTLRenderPipelineColorAttachmentDescriptor *c0 = [[descriptor colorAttachments] objectAtIndexedSubscript:0];

		arcturus_engine_program_set_blend(program, [c0 isBlendingEnabled] ? 1 : 0, (unsigned)[c0 rgbBlendOperation], (unsigned)[c0 alphaBlendOperation],
					       (unsigned)[c0 sourceRGBBlendFactor], (unsigned)[c0 destinationRGBBlendFactor],
					       (unsigned)[c0 sourceAlphaBlendFactor], (unsigned)[c0 destinationAlphaBlendFactor], (unsigned)[c0 writeMask]);
		for (unsigned i = 1; i < 8; i++) {
			MTLRenderPipelineColorAttachmentDescriptor *c = [[descriptor colorAttachments] objectAtIndexedSubscript:i];

			if (c == nil || [c pixelFormat] == MTLPixelFormatInvalid) {
				continue;
			}
			arcturus_engine_program_set_blend_at(program, i, [c isBlendingEnabled] ? 1 : 0, (unsigned)[c rgbBlendOperation],
							  (unsigned)[c alphaBlendOperation], (unsigned)[c sourceRGBBlendFactor],
							  (unsigned)[c destinationRGBBlendFactor], (unsigned)[c sourceAlphaBlendFactor],
							  (unsigned)[c destinationAlphaBlendFactor], (unsigned)[c writeMask]);
		}
	}
	if (hm_fps_on() || hm_tracing()) {
		NSString *fetches = hm_vertex_descriptor_fetch([descriptor vertexDescriptor]);

		if (fetches != nil) {
			hm_print("%s fetches through %s\n", arcturus_engine_program_name(program), [fetches UTF8String]);
		}
	}
	if (hm_fps_on() || hm_tracing() || hm_boot_arg_set("metal_skip=")) {
		/* the fragment function's constants beside the line: one function (fixed_frag_lph_cph) is most of what
		 * CoreAnimation draws, and its constants are what tell one of its pipelines from another in a log */
		arcturus_engine_constant fc[64];
		unsigned count = hm_function_constants([descriptor fragmentFunction], fc, 64);
		NSMutableString *set = [NSMutableString string];
		NSMutableString *zero = [NSMutableString string];

		for (unsigned i = 0; i < count; i++) {
			if (fc[i].bits != 0) [set appendFormat:@" %u=%llu", fc[i].index, (unsigned long long)fc[i].bits];
			else [zero appendFormat:@",%u", fc[i].index];
		}
		hm_note_constants(program, set);
		if (hm_tracing()) {
			/* the module this Metal hands over is the function already specialised (a few KB, not the library's
			 * 100), so its size and hash, not the library's, say which code a pipeline runs */
			NSData *air = hm_bitcode_for([descriptor fragmentFunction], [descriptor label], NO);
			uint32_t h = 2166136261u;
			const uint8_t *b = (const uint8_t *)[air bytes];

			for (NSUInteger i = 0; i < [air length]; i++) h = (h ^ b[i]) * 16777619u;
			hm_print("trace: %s (%p) defines %u constants; the zero ones%s; fragment bitcode %lu bytes, fnv %08x\n", arcturus_engine_program_name(program),
				 (void *)program, count, [zero UTF8String], (unsigned long)[air length], h);
			/* boot-arg metal_dump=FNV (a diagnostic): that module's bytes into the log in hex, for the host's own
			 * front end and compiler to take apart. What it prints is the system's code: it stays in the log. */
			{
				char args[1024] = {0}, *at;
				size_t size = sizeof(args) - 1;

				if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_dump=")) != NULL &&
				    (uint32_t)strtoul(at + 11, NULL, 16) == h) {
					for (NSUInteger o = 0; o < [air length]; o += 64) {
						char line[160];
						size_t n = 0;

						for (NSUInteger i = o; i < o + 64 && i < [air length]; i++) n += (size_t)snprintf(line + n, sizeof(line) - n, "%02x", b[i]);
						hm_print("dump %08x %06lx %s\n", h, (unsigned long)o, line);
					}
				}
			}
		}
		if (hm_fps_on() || hm_tracing()) {
			hm_print("linked %s (%p) in %.1f ms for pixel format %u: the vertex stage binds %u resources, the fragment stage %u; fragment "
				 "constants not 0:%s\n", arcturus_engine_program_name(program), (void *)program, (hm_now() - linkBegan) * 1e3, format,
				 arcturus_engine_program_resource_count(program, 0), arcturus_engine_program_resource_count(program, 1), [set UTF8String]);
		}
	}
	{
		ArcturusRenderPipelineState *state = [[ArcturusRenderPipelineState alloc] initWithDarwinDevice:self program:program descriptor:descriptor];
		arcturus_engine_constant fc[64];
		unsigned count = fs != nil ? hm_function_constants(fs, fc, 64) : 0;

		if (state != nil && fsAir != nil) [state darwinKeepFragment:fsAir constants:fc count:count];
		return state;
	}
}

/* reflection read off the functions' own metadata (hm_refl_render): VFX skips every draw of a pipeline without it */
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
				reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error
{
	id state = [self newRenderPipelineStateWithDescriptor:descriptor error:error];

	(void)options;
	if (reflection != NULL) {
		*reflection = state != nil ? hm_refl_render(descriptor) : nil;
	}
	return state;
}

/* The handler forms are answered synchronously, inside the call: Metal promises only that the handler runs, not when,
 * and the earlier plug-in measured the alternative -- a form left to the base class sends to a nil compiler, returns,
 * and the handler never runs; a client building its pipelines asynchronously then waits for ever, the one failure no
 * log shows. The state is released after the handler, which has retained it if it wants it. */
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
			   completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithDescriptor:descriptor error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
	[state release];
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
			   completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler
{
	NSError *error = nil;
	MTLRenderPipelineReflection *reflection = nil;
	id state = [self newRenderPipelineStateWithDescriptor:descriptor options:options reflection:&reflection error:&error];

	if (handler != NULL) {
		handler(state, reflection, error);
	}
	[state release];
}

/* The mesh and tile forms are _MTLDevice's own, and the mesh ones RE-ENTER the plain forms above on self with a render
 * descriptor derived from the mesh descriptor (the earlier plug-in read those four entry points): inherited, they would
 * hand a mesh pipeline to the vertex-plus-fragment builder and get something compiled rather than a refusal. Overridden
 * to refuse by name, every form, handlers called at once with the error. */
- (id)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
				    reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error
{
	(void)descriptor; (void)options;
	if (reflection != NULL) {
		*reflection = nil;
	}
	return [self darwinRefuse:error what:"a mesh render pipeline" why:@"mesh and object stages are not served; vertex + fragment pipelines are"];
}

- (id)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
	return [self newRenderPipelineStateWithMeshDescriptor:descriptor options:0 reflection:NULL error:error];
}

- (void)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
			       completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithMeshDescriptor:descriptor options:options reflection:NULL error:&error];

	if (handler != NULL) {
		handler(state, nil, error);
	}
}

- (void)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor
			       completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithMeshDescriptor:descriptor options:0 reflection:NULL error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
}

- (id)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
				    reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error
{
	(void)descriptor; (void)options;
	if (reflection != NULL) {
		*reflection = nil;
	}
	return [self darwinRefuse:error what:"a tile render pipeline"
			      why:@"tile shaders and imageblocks are Apple-GPU tile memory; this GPU draws straight to memory (sysmem) and has none"];
}

- (id)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
	return [self newRenderPipelineStateWithTileDescriptor:descriptor options:0 reflection:NULL error:error];
}

- (void)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
			       completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithTileDescriptor:descriptor options:options reflection:NULL error:&error];

	if (handler != NULL) {
		handler(state, nil, error);
	}
}

- (void)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor
			       completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithTileDescriptor:descriptor options:0 reflection:NULL error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
}

/* Metal source needs Metal's own compiler service, which this device has not got; what it compiles is AIR out of a
 * .metallib, and that road (newLibraryWithData:, newLibraryWithFile:) is the base class's and works */
/* Metal Shading Language source is Metal's own to compile into AIR: _MTLDevice sends it to MTLCompilerService, which
 * runs under launchd, and the library that comes back holds AIR like any .metallib, which this plug-in's compiler then
 * takes function by function (bitcodeData). Without the service -- a program run before launchd -- there is no library,
 * and the base's NSError says so. */
- (id)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error
{
	HM_MAIN_TIMED("newLibraryWithSource");
	NSError *mine = nil;
	id library = [super newLibraryWithSource:source options:options error:&mine];

	if (library == nil) {
		hm_print("refused: a library from source: the compiler service gave none: %s\n",
			 mine != nil ? [[mine localizedDescription] UTF8String] : "no error said");
	}
	if (error != NULL) {
		*error = mine;
	}
	return library;
}

/* A stitched library -- a graph of visible functions made into one, as RenderBox wraps IconRendering's glass effects
 * into custom_fn -- is the base class's to make (Metal's compiler service makes AIR of the graph); said here, what came
 * of it, since a pipeline then links its functions (hm_linked_of) */
- (id)newLibraryWithStitchedDescriptor:(id)descriptor error:(NSError **)error
{
	HM_MAIN_TIMED("newLibraryWithStitchedDescriptor");
	struct objc_super up = { self, [self superclass] };
	NSError *mine = nil;
	id library = nil;

	if ([[self superclass] instancesRespondToSelector:_cmd]) {
		library = ((id (*)(struct objc_super *, SEL, id, NSError **))objc_msgSendSuper)(&up, _cmd, descriptor, &mine);
	}
	{
		static unsigned told;

		if (told++ < 6) {
			hm_print("a stitched library (%lu functions, %lu graphs): %s%s\n",
			    (unsigned long)[[descriptor functions] count], (unsigned long)[[descriptor functionGraphs] count],
			    library != nil ? "made; its functions: " : "NONE: ",
			    library != nil ? [[[library functionNames] componentsJoinedByString:@", "] UTF8String]
					   : mine != nil ? [[mine localizedDescription] UTF8String]
							 : "the base class does not make them");
		}
	}
	if (error != NULL) {
		*error = mine;
	}
	return library;
}

- (void)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options
	   completionHandler:(MTLNewLibraryCompletionHandler)handler
{
	NSError *error = nil;
	id library = [self newLibraryWithSource:source options:options error:&error];

	if (handler != NULL) {
		handler(library, error);
	}
}

@end

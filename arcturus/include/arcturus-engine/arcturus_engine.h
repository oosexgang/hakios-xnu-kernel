/*
 * The Arcturus Engine C ABI, for darwin's metal plug-in (arcturus/metal/plugin/), which is C and
 * Objective-C and does not take C++ classes. Every object is an opaque pointer, every call says by its result whether
 * it worked, and a failure leaves its reason for arcturus_engine_error().
 *
 *   device          the GPU, or NULL when the kernel has none to give (no gpu=1, no firmware, QEMU)
 *   buffer          GPU memory with its CPU mapping (write-combined) and its GPU address
 *   library         a .metallib taken apart: its functions by name, each one's AIR
 *   kernel          a compute function compiled for this GPU, in this process (the compiler is built in with MESA=1)
 *   queue           command buffers complete in commit order; their callbacks run on the queue's own thread
 *   command buffer  copy and fill, done by the GPU's command processor; a kernel dispatched over a grid; commit; wait
 */
#ifndef ARCTURUS_ENGINE_H
#define ARCTURUS_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct arcturus_engine_device arcturus_engine_device;
typedef struct arcturus_engine_buffer arcturus_engine_buffer;
typedef struct arcturus_engine_library arcturus_engine_library;
typedef struct arcturus_engine_kernel arcturus_engine_kernel;
typedef struct arcturus_engine_queue arcturus_engine_queue;
typedef struct arcturus_engine_cb arcturus_engine_cb;

enum arcturus_engine_status {
	ARCTURUS_ENGINE_NOT_ENQUEUED = 0,  /* as MTLCommandBufferStatus numbers them */
	ARCTURUS_ENGINE_ENQUEUED = 1,
	ARCTURUS_ENGINE_COMMITTED = 2,
	ARCTURUS_ENGINE_SCHEDULED = 3,
	ARCTURUS_ENGINE_COMPLETED = 4,
	ARCTURUS_ENGINE_ERROR = 5,
};

/* a function's type in a .metallib, as the container's TYPE tag numbers them (MTLFunctionType is these plus one) */
enum arcturus_engine_function_type {
	ARCTURUS_ENGINE_FUNCTION_VERTEX = 0,
	ARCTURUS_ENGINE_FUNCTION_FRAGMENT = 1,
	ARCTURUS_ENGINE_FUNCTION_KERNEL = 2,
};

/* what a compiled kernel binds (the plug-in's reflection, and what the encoder must be given) */
enum arcturus_engine_resource_kind {
	ARCTURUS_ENGINE_RESOURCE_CONSTANT_BUFFER = 0,   /* [[buffer(n)]] of constant address space */
	ARCTURUS_ENGINE_RESOURCE_DEVICE_BUFFER = 1,     /* [[buffer(n)]] of device address space */
	ARCTURUS_ENGINE_RESOURCE_THREADGROUP_BUFFER = 2,
	ARCTURUS_ENGINE_RESOURCE_TEXTURE = 3,           /* [[texture(n)]] declared read or sample: sampled through the texture table */
	ARCTURUS_ENGINE_RESOURCE_IMAGE = 4,             /* [[texture(n)]] declared write or read_write: stored through an IBO slot */
	ARCTURUS_ENGINE_RESOURCE_SAMPLER = 5,           /* [[sampler(m)]] */
};

/* Textures: MTLTextureType, MTLPixelFormat, MTLTextureUsage and MTLSamplerDescriptor's fields are passed as Metal's own
 * numbers (MTLTexture.h, MTLPixelFormat.h, MTLSampler.h, MTLDepthStencil.h), so the plug-in hands them through. What
 * is served: type 2 (2D), one level, one slice, formats 10 (R8Unorm), 30 (RG8Unorm), 53 (R32Uint), 55 (R32Float),
 * 70 (RGBA8Unorm), 71 (RGBA8Unorm_sRGB), 80 (BGRA8Unorm), 81 (BGRA8Unorm_sRGB), 115 (RGBA16Float), 123 (RGBA32Uint),
 * 125 (RGBA32Float); usage bits 1 (shader read) and 2 (shader write). Anything else: NULL with the reason. */
typedef struct arcturus_engine_texture arcturus_engine_texture;
typedef struct arcturus_engine_sampler arcturus_engine_sampler;

/* the last failure on this thread, in words */
const char *arcturus_engine_error(void);
/* (a diagnostic) what the draws of tiled passes have cost in words since the last call, and the counts cleared: draws,
 * their words, register packets and those kept (not all already held), draw-state groups put together that came out as
 * they were, those set, words of them to the GPU, draws joined to the last's static state */
void arcturus_engine_draw_stats(uint64_t out[8]);
/* (and by draw-state group: the groups built, the words of their contents, the draw's own words among them) */
void arcturus_engine_draw_group_stats(uint64_t built[8], uint64_t words[8], uint64_t own[8]);
/* (the N registers most often written with a new value, most first, and the counts cleared: how many found) */
int arcturus_engine_draw_changed(uint32_t *regs, uint32_t *counts, int n);
/* (the loads of tiled draws by kind: index (opcode & 3) << 6 | STATE_BLOCK << 2 | STATE_TYPE of CP_LOAD_STATE6's word 0,
 * the counts cleared) */
void arcturus_engine_draw_loads(uint32_t out[256]);
/* (registers a tiled draw wrote outside its static state's own group that the group holds: 0 unless something is wrong;
 * the count cleared) */
uint64_t arcturus_engine_draw_static_overlap(void);
/* kGmemVerifyStatics (metal_gmem_off 1 << 27): draws whose static group, found by its key, held other words than the
 * draw's own -- since the last call; *checked the draws compared, first the first difference's description */
uint64_t arcturus_engine_draw_static_mismatch(uint64_t *checked, char *first, size_t size);
/* the static groups' blocks (render.hpp's kStatics*) written with each draw's own words instead: the bisect's, 01.12 */
void arcturus_engine_cb_set_statics_exclude(arcturus_engine_cb *cb, uint32_t blocks);

arcturus_engine_device *arcturus_engine_open(void);
/* whether this driver's tables are for a GPU of that chip ID (arcturus_engine_open() refuses any other, with arcturus_engine_error()) */
bool arcturus_engine_chip_known(uint32_t chip);
/* (for the tests: a device on the fake GPU, which runs the packets in this process) */
/* (with one IOSurface of 16x16 BGRA the display has shown, by this ID) */
#define ARCTURUS_ENGINE_FAKE_SURFACE 1
arcturus_engine_device *arcturus_engine_open_fake(void);
/* a device with no GPU behind it: shaders, draws and copies run by this device's processor (cpu.hpp), on any machine.
 * arcturus_engine_open() gives this one when the environment has ARCTURUS_ENGINE_PROCESSOR=1. Functions are compiled for
 * the device opened last: open it before any kernel or program is made, and no other after it */
arcturus_engine_device *arcturus_engine_open_processor(void);
/* who draws, as the kernel's boot arguments BOOTARGS ask: 1 the processor whatever the GPU is (metal_cpu=1), 0 the GPU or
 * nobody (metal_cpu=0), -1 the GPU where this engine drives it and the processor everywhere else (nothing said) */
int arcturus_engine_processor_choice(const char *bootargs);
/* the most threads that may draw, as the boot arguments ask: metal_threads=1 to 16, taken from then on and returned; 0 when
 * they do not say: half of a phone's cores */
unsigned arcturus_engine_processor_threads(const char *bootargs);
/* for a program that draws the screen, before arcturus_engine_open_processor(): false when it has started so several times
 * within minutes and died each time (cpu.hpp, startAllowed()); DIR is where that is kept, BOOT this boot's name, NOW seconds */
bool arcturus_engine_processor_start_allowed(const char *dir, const char *name, const char *boot, uint64_t now);
bool arcturus_engine_on_processor(arcturus_engine_device *device);
/* the GPU as the phone's own Vulkan driver names it, where that is what draws (vulkan/); NULL on any other device */
const char *arcturus_engine_driver_name(arcturus_engine_device *device);
/* how many threads draw now (fewer while the phone is hot), and the work done since the last call: jobs, their microseconds */
unsigned arcturus_engine_processor_load(unsigned *jobs, unsigned long long *us);
/* the programs that took the processor longest since the last call, as text (all threads' time together). The first call
 * begins the counting and finds nothing */
void arcturus_engine_processor_programs(char *text, size_t size);
void arcturus_engine_close(arcturus_engine_device *device);
/* the chip id (0x06030500 on the phone: the kernel's GPU_ID is 0, the chip id is what names the GPU) */
uint64_t arcturus_engine_gpu_id(arcturus_engine_device *device);
/* whether kernels can be compiled in this build (MESA=1); without it arcturus_engine_kernel_compile* refuse by name */
int arcturus_engine_has_compiler(void);

arcturus_engine_buffer *arcturus_engine_buffer_new(arcturus_engine_device *device, uint64_t length);
arcturus_engine_buffer *arcturus_engine_buffer_new_unzeroed(arcturus_engine_device *device, uint64_t length);
void arcturus_engine_buffer_free(arcturus_engine_buffer *buffer);
void *arcturus_engine_buffer_contents(arcturus_engine_buffer *buffer);
uint64_t arcturus_engine_buffer_length(arcturus_engine_buffer *buffer);
uint64_t arcturus_engine_buffer_gpu_address(arcturus_engine_buffer *buffer);

/* a .metallib's bytes (thin or universal), copied; NULL when the file does not hold together, with the reason */
arcturus_engine_library *arcturus_engine_library_open(const void *data, size_t size);
void arcturus_engine_library_free(arcturus_engine_library *library);
unsigned arcturus_engine_library_count(arcturus_engine_library *library);
const char *arcturus_engine_library_name(arcturus_engine_library *library, unsigned i);
int arcturus_engine_library_type(arcturus_engine_library *library, unsigned i);   /* enum arcturus_engine_function_type */

/* FUNCTION of LIBRARY compiled for this GPU (AIR to NIR to ir3, here); NULL with the reason: no such function, not a
 * compute kernel, the front end's or ir3's refusal by name, or no compiler in this build */
arcturus_engine_kernel *arcturus_engine_kernel_compile(arcturus_engine_library *library, const char *function);
/* the same from a module's bitcode (a .bc, or a function's AIR as Metal hands it out: -[_MTLFunction bitcodeData]) */
arcturus_engine_kernel *arcturus_engine_kernel_compile_bitcode(const void *bitcode, size_t size);
/* A function constant the pipeline supplies (MTLFunctionConstantValues): INDEX the [[function_constant(n)]], BITS the
 * value as the bits of its type -- a bool 0 or 1, an integer or float its own bits in the low end, a vector's
 * component i at bit i * its width. A constant the module declares and the array does not name is not defined to it
 * (is_function_constant_defined) and reads as zero; an index it does not declare is ignored. */
typedef struct arcturus_engine_constant {
    unsigned index;
    uint64_t bits;
    uint64_t more[3];   /* bits 64 to 255 of a vector wider than 64 bits (a float3 or float4, a long2), else 0 */
} arcturus_engine_constant;
arcturus_engine_kernel *arcturus_engine_kernel_compile_bitcode_constants(const void *bitcode, size_t size,
    const arcturus_engine_constant *constants, unsigned count);
/* A compute pipeline's MTLStageInputOutputDescriptor, Metal's numbers: where a kernel's [[stage_in]] attributes are
 * fetched from (MTLAttributeFormat, MTLStepFunction, MTLIndexType). */
typedef struct arcturus_engine_stage_in {
    unsigned num_attributes;
    struct { unsigned location, format, offset, buffer_index; } attributes[31];
    unsigned num_layouts;
    struct { unsigned buffer_index, stride, step_function, step_rate; } layouts[31];
    unsigned index_type, index_buffer_index;
} arcturus_engine_stage_in;
/* as arcturus_engine_kernel_compile_bitcode_constants, a kernel with [[stage_in]] fetching as STAGE_IN says (may be NULL) */
arcturus_engine_kernel *arcturus_engine_kernel_compile_bitcode_stage_in(const void *bitcode, size_t size,
    const arcturus_engine_constant *constants, unsigned count, const arcturus_engine_stage_in *stage_in);
void arcturus_engine_kernel_free(arcturus_engine_kernel *kernel);
const char *arcturus_engine_kernel_name(arcturus_engine_kernel *kernel);
/* the argument buffer at [[buffer(SET)]] of the function in BITCODE, as MTLFunction's -newArgumentEncoderWithBufferIndex:
 * lays it out: every member the set declares, in id order, its [[id(n)]] into IDS and its byte offset into OFFSETS (at
 * most MAX of them). Returns how many members the set has -- more than MAX means the arrays were too short -- or -1 with
 * arcturus_engine_error(): the front end refused the function, or there is no set at that index. Only the front end runs. */
int arcturus_engine_argument_buffer_layout(const void *bitcode, size_t size, unsigned set, unsigned *ids, unsigned *offsets, unsigned max);
/* A function's arguments as Metal's pipeline reflection lists them, one tab-separated line each (the AIR front end's
 * air_module_reflection): into OUT, NUL-terminated, at most OUTSIZE bytes. Returns the text's whole length (call with
 * OUT NULL to size it), -1 with arcturus_engine_error() when the bitcode cannot be read. */
int arcturus_engine_function_reflection(const void *bitcode, size_t size, char *out, size_t outSize);
/* the bytes of GPU memory DEVICE has allocated and not given back: buffers, textures and the driver's own (command
 * streams, tables); not an IOSurface's, which is its owner's. MTLDevice's currentAllocatedSize. */
uint64_t arcturus_engine_device_allocated_bytes(arcturus_engine_device *device);
unsigned arcturus_engine_kernel_resource_count(arcturus_engine_kernel *kernel);
/* resource I: its kind, Metal index and declared size in bytes (0 when the metadata gives none); -1 past the count */
int arcturus_engine_kernel_resource(arcturus_engine_kernel *kernel, unsigned i, unsigned *kind, unsigned *index, unsigned *size_bytes);
/* the threadgroup size the kernel fixed, or 0 0 0 when it is the dispatch's to choose (every Metal kernel so far) */
void arcturus_engine_kernel_threadgroup_size(arcturus_engine_kernel *kernel, unsigned size[3]);
/* MTLComputePipelineState's numbers: the most threads a threadgroup may have, and a SIMD group's width */
unsigned arcturus_engine_kernel_max_threads(arcturus_engine_kernel *kernel);
unsigned arcturus_engine_kernel_execution_width(arcturus_engine_kernel *kernel);
unsigned arcturus_engine_kernel_threadgroup_memory(arcturus_engine_kernel *kernel);   /* bytes it declares statically */

/* a texture of the GPU's own layout (linear rows of arcturus_engine_texture_bytes_per_row bytes, the memory behind them a
 * buffer the command buffers keep alive while they use it) */
arcturus_engine_texture *arcturus_engine_texture_new(arcturus_engine_device *device, unsigned type, unsigned pixel_format,
    unsigned width, unsigned height, unsigned usage);
/* a 2D, one-level RGBA8Unorm (70) or BGRA8Unorm (80) texture the GPU reads compressed (UBWC). With ShaderRead usage
 * alone, what replace and read see are its rows, copied in by the GPU before a draw or a dispatch samples it after they
 * changed. With RenderTarget usage too, it is a render target the GPU alone draws, clears, copies, samples and fetches,
 * and it has no rows: replace and read refuse it, as Metal refuses them on a private texture. Never with ShaderWrite (no
 * kernel stores into UBWC on this GPU). NULL with the reason. */
arcturus_engine_texture *arcturus_engine_texture_new_compressed(arcturus_engine_device *device, unsigned pixel_format, unsigned width, unsigned height,
    unsigned usage);
/* where a texture's pixels live: 0 its own memory, 1 an IOSurface, 2 a buffer's rows, 3 compressed (with rows of its own) */
unsigned arcturus_engine_texture_origin(arcturus_engine_texture *texture);
/* ...of LEVELS mip levels (MTLTextureDescriptor.mipmapLevelCount: 1 to floor(log2(max(width, height))) + 1) */
arcturus_engine_texture *arcturus_engine_texture_new_levels(arcturus_engine_device *device, unsigned type, unsigned pixel_format,
    unsigned width, unsigned height, unsigned levels, unsigned usage);
unsigned arcturus_engine_texture_levels(arcturus_engine_texture *texture);
/* a 2D multisample texture (MTLTextureType2DMultisample) of SAMPLES (2 or 4) samples a pixel, a render target; it is
 * drawn into by a program of the same count (arcturus_engine_program_set_samples) and resolved by arcturus_engine_cb_blit
 * into a texture of one sample, pixel for pixel */
arcturus_engine_texture *arcturus_engine_texture_new_multisample(arcturus_engine_device *device, unsigned pixel_format, unsigned width,
    unsigned height, unsigned samples, unsigned usage);
unsigned arcturus_engine_texture_samples(arcturus_engine_texture *texture);   /* 1, or a multisample texture's count */
/* -newTextureWithDescriptor:iosurface:plane: -- the texture's rows are IOSurface SURFACE_ID's pixels (the kernel's
 * surface buffer: drawing into it draws into what the display or another program reads), PIXEL_FORMAT, WIDTH, HEIGHT
 * and USAGE as for arcturus_engine_texture_new. NULL with the reason: no such surface, a plane other than 0, a size past
 * the surface's, rows the GPU cannot take (pitch or start not a multiple of 64 bytes), a FourCC that is not the format's,
 * a depth format. */
arcturus_engine_texture *arcturus_engine_texture_new_iosurface(arcturus_engine_device *device, unsigned surface_id, unsigned plane,
    unsigned pixel_format, unsigned width, unsigned height, unsigned usage);
/* the same for a two-plane format (YCbCr8_420_2P, 500) over a '420f' or '420v' surface: CHROMA_OFFSET where the surface's
 * second plane starts in its memory (IOSurfaceGetBaseAddressOfPlane(s, 1) less IOSurfaceGetBaseAddress(s)) and
 * CHROMA_ROW_BYTES its rows; both planes are sampled as one texture. */
arcturus_engine_texture *arcturus_engine_texture_new_iosurface2(arcturus_engine_device *device, unsigned surface_id, unsigned plane,
    unsigned pixel_format, unsigned width, unsigned height, unsigned usage, uint64_t chroma_offset, unsigned chroma_row_bytes);
/* one plane of a surface of several ('420f' and the like) as a plain colour texture: PLANE_OFFSET where the plane starts
 * in the surface's memory (IOSurfaceGetBaseAddressOfPlane less IOSurfaceGetBaseAddress), PLANE_ROW_BYTES its rows,
 * PLANE_WIDTH x PLANE_HEIGHT elements of ELEMENT_BYTES; a format of the element's bytes (R8 over a luma plane). */
arcturus_engine_texture *arcturus_engine_texture_new_iosurface_plane(arcturus_engine_device *device, unsigned surface_id, unsigned pixel_format,
    unsigned width, unsigned height, unsigned usage, uint64_t plane_offset, unsigned plane_row_bytes, unsigned plane_width,
    unsigned plane_height, unsigned element_bytes);
/* -[MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:]: a texture over BUFFER's bytes from OFFSET, BYTES_PER_ROW apart
 * (the same memory). NULL with the reason: a pitch or start that is not a multiple of 64 bytes, a pitch past the
 * descriptor's field (4 MiB less 64 bytes), rows past the buffer, a format, type or level count a buffer does not take. */
arcturus_engine_texture *arcturus_engine_texture_new_buffer(arcturus_engine_buffer *buffer, unsigned type, unsigned pixel_format,
    unsigned width, unsigned height, unsigned usage, uint64_t offset, uint64_t bytes_per_row);
/* -newTextureViewWithPixelFormat:textureType:levels:slices:: a texture over TEXTURE's memory, of PIXEL_FORMAT and TYPE,
 * TEXTURE's levels BASE_LEVEL .. + LEVELS - 1 and slices BASE_SLICE .. + SLICES - 1 (texture.hpp: Texture::view says
 * which are served). Freed on its own; the memory lives while either does. NULL with the reason. */
/* TEXTURE sampled through a swizzle: RED..ALPHA are MTLTextureSwizzle numbers (0 zero, 1 one, 2 red, 3 green, 4 blue,
 * 5 alpha), over what TEXTURE already reads. NULL with the reason for a number past 5 */
arcturus_engine_texture *arcturus_engine_texture_new_swizzled(arcturus_engine_texture *texture, unsigned red, unsigned green, unsigned blue, unsigned alpha);
arcturus_engine_texture *arcturus_engine_texture_new_view(arcturus_engine_texture *texture, unsigned pixel_format, unsigned type, unsigned base_level,
    unsigned levels, unsigned base_slice, unsigned slices);
/* -heapTextureSizeAndAlignWithDescriptor:: the bytes a texture of these fields would take (TYPE and PIXEL_FORMAT
 * Metal's numbers, DEPTH a 3D texture's slices or an array's layers, 1 otherwise), allocating nothing -- the same
 * plan the texture's creation follows, so a heap sized by it holds the texture. -1 with the reason creation gives. */
int arcturus_engine_texture_plan_bytes(unsigned type, unsigned pixel_format, unsigned width, unsigned height, unsigned depth, unsigned levels,
    unsigned samples, unsigned usage, uint64_t *bytes);
/* the bytes of memory TEXTURE's layout takes (MTLResource.allocatedSize); a view answers with its parent's memory */
uint64_t arcturus_engine_texture_allocated_bytes(arcturus_engine_texture *texture);
unsigned arcturus_engine_texture_iosurface(arcturus_engine_texture *texture);   /* its IOSurface's ID, 0 for a texture of its own */
/* what an argument buffer holds for TEXTURE or SAMPLER (MTLTexture/MTLSamplerState.gpuResourceID): never 0, and found
 * again by a draw or dispatch reading the argument buffer while the object lives. A buffer's is its GPU address. */
uint64_t arcturus_engine_texture_resource_id(arcturus_engine_texture *texture);
uint64_t arcturus_engine_sampler_resource_id(arcturus_engine_sampler *sampler);
void arcturus_engine_texture_free(arcturus_engine_texture *texture);
/* TEXTURE's memory is the GPU's alone (MTLStorageModePrivate or Memoryless): no processor reads or writes it, so what a
 * pass leaves undefined in it (a pass in tiles that does not store it) is not loaded by the next (Buffer::setGpuOnly) */
void arcturus_engine_texture_set_gpu_only(arcturus_engine_texture *texture, int on);
void *arcturus_engine_texture_contents(arcturus_engine_texture *texture);        /* the GPU's rows, write-combined */
uint64_t arcturus_engine_texture_bytes_per_row(arcturus_engine_texture *texture); /* the GPU's pitch (MTLTexture.bufferBytesPerRow) */
uint64_t arcturus_engine_texture_gpu_address(arcturus_engine_texture *texture);
unsigned arcturus_engine_texture_width(arcturus_engine_texture *texture);
unsigned arcturus_engine_texture_height(arcturus_engine_texture *texture);
unsigned arcturus_engine_texture_format(arcturus_engine_texture *texture);
unsigned arcturus_engine_texture_type(arcturus_engine_texture *texture);
unsigned arcturus_engine_texture_usage(arcturus_engine_texture *texture);
/* one pixel's bytes in its rows (the luma plane's for a two-plane format): the bytes a copy of W pixels of a row moves */
unsigned arcturus_engine_texture_bytes_per_pixel(arcturus_engine_texture *texture);
/* PIXEL_FORMAT's element as the core lays it out: BLOCK_W x BLOCK_H texels (1 x 1 but for a compressed format) in BYTES
 * bytes. 0 with the reason when the format is not served. */
int arcturus_engine_format_block(unsigned pixel_format, unsigned *block_w, unsigned *block_h, unsigned *bytes);
/* a 3D texture (MTLTextureType3D) of DEPTH slices, one level, sampled alone (usage 1); its slices written and read as
 * -replaceRegion:...slice:withBytes:bytesPerRow:bytesPerImage: has them, Z to Z + D - 1 */
arcturus_engine_texture *arcturus_engine_texture_new_3d(arcturus_engine_device *device, unsigned pixel_format, unsigned width, unsigned height,
    unsigned depth, unsigned usage);
/* a 2D array (MTLTextureType2DArray) of LAYERS, one level, sampled alone; its layers are the slices the _3d copies move,
 * Z the layer (-replaceRegion:...slice:'s slice) */
arcturus_engine_texture *arcturus_engine_texture_new_array(arcturus_engine_device *device, unsigned pixel_format, unsigned width, unsigned height,
    unsigned layers, unsigned usage);
/* a layered texture of TYPE (MTLTextureType: 1DArray 1, 2DArray 3, Cube 5, CubeArray 6, 3D 7) and LAYERS slices --
 * a cube array's are its faces, six a cube, in Metal's slice order; a 1D array is HEIGHT 1. One level. */
arcturus_engine_texture *arcturus_engine_texture_new_layers(arcturus_engine_device *device, unsigned type, unsigned pixel_format, unsigned width,
    unsigned height, unsigned layers, unsigned usage);
/* a cube (MTLTextureTypeCube) of SIZE x SIZE faces, one level, sampled alone; face f (Metal's slice) is the slice copies' Z */
arcturus_engine_texture *arcturus_engine_texture_new_cube(arcturus_engine_device *device, unsigned pixel_format, unsigned size, unsigned usage);
/* a layered texture of TYPE (MTLTextureType: 1DArray 1, 2DArray 3, Cube 5, CubeArray 6) with LEVELS mip levels: each
 * layer the chain of them, as fdl6 lays it (arcturus_engine_texture_new_layers is LEVELS 1); LAYERS counts faces for a
 * cube or cube array, six a cube */
arcturus_engine_texture *arcturus_engine_texture_new_layered(arcturus_engine_device *device, unsigned type, unsigned pixel_format, unsigned width,
    unsigned height, unsigned layers, unsigned levels, unsigned usage);
unsigned arcturus_engine_texture_depth(arcturus_engine_texture *texture);   /* a 3D texture's slices, a 2D array's layers, else 1 */
/* slices Z to Z + D - 1 of mip level LEVEL (a layered texture's levels are each layer's own; a 3D texture has one) */
int arcturus_engine_texture_replace_3d(arcturus_engine_texture *texture, unsigned level, unsigned x, unsigned y, unsigned z, unsigned w, unsigned h,
    unsigned d, const void *bytes, uint64_t bytes_per_row, uint64_t bytes_per_image);
int arcturus_engine_texture_read_3d(arcturus_engine_texture *texture, unsigned level, unsigned x, unsigned y, unsigned z, unsigned w, unsigned h,
    unsigned d, void *bytes, uint64_t bytes_per_row, uint64_t bytes_per_image);
/* -replaceRegion:mipmapLevel:withBytes:bytesPerRow: for level 0: H rows of W pixels from BYTES, the caller's rows
 * BYTES_PER_ROW apart, into the texture at (X, Y); the pitch conversion happens here. -1 with the reason: a region outside
 * the texture, a stride shorter than W pixels. */
int arcturus_engine_texture_replace(arcturus_engine_texture *texture, unsigned x, unsigned y, unsigned w, unsigned h,
    const void *bytes, uint64_t bytes_per_row);
/* -getBytes:bytesPerRow:fromRegion:mipmapLevel:, the other way */
int arcturus_engine_texture_read(arcturus_engine_texture *texture, unsigned x, unsigned y, unsigned w, unsigned h,
    void *bytes, uint64_t bytes_per_row);
/* the two of mip level LEVEL (the region inside that level's size) */
int arcturus_engine_texture_replace_level(arcturus_engine_texture *texture, unsigned level, unsigned x, unsigned y, unsigned w,
    unsigned h, const void *bytes, uint64_t bytes_per_row);
int arcturus_engine_texture_read_level(arcturus_engine_texture *texture, unsigned level, unsigned x, unsigned y, unsigned w,
    unsigned h, void *bytes, uint64_t bytes_per_row);
/* the two of one plane of a depth texture (ARCTURUS_ENGINE_PLANE_*, whose rows these are) at slice SLICE. The GPU copies them, as
 * a depth buffer is in tiles of its own: the call waits for it, and for nothing that was committed before. The calls above do
 * the same where a depth texture is tiled */
int arcturus_engine_texture_replace_plane(arcturus_engine_texture *texture, unsigned plane, unsigned level, unsigned slice, unsigned x, unsigned y,
    unsigned w, unsigned h, const void *bytes, uint64_t bytes_per_row);
int arcturus_engine_texture_read_plane(arcturus_engine_texture *texture, unsigned plane, unsigned level, unsigned slice, unsigned x, unsigned y,
    unsigned w, unsigned h, void *bytes, uint64_t bytes_per_row);
/* whether BUFFER's bytes from OFFSET hold all that a write of a W x H region of TEXTURE reads from a pointer there:
 * arcturus_engine_texture_replace_level's rows (D 0) or arcturus_engine_texture_replace_3d's D images, at BYTES_PER_ROW and
 * BYTES_PER_IMAGE, in TEXTURE's format. What a copy out of a buffer's memory by the processor checks first: the offset
 * and the strides are a caller's (an MTLBlitCommandEncoder's), and the copy would read past the buffer. 0, or -1 with
 * the reason. */
int arcturus_engine_buffer_holds_region(arcturus_engine_buffer *buffer, uint64_t offset, arcturus_engine_texture *texture, unsigned w, unsigned h,
    unsigned d, uint64_t bytes_per_row, uint64_t bytes_per_image);

/* MTLSamplerDescriptor's fields, Metal's numbering and defaults (zero everywhere but normalized_coordinates 1,
 * lod_max_clamp FLT_MAX, max_anisotropy 1) */
struct arcturus_engine_sampler_desc {
	unsigned min_filter, mag_filter;      /* MTLSamplerMinMagFilter: Nearest 0, Linear 1 */
	unsigned mip_filter;                  /* MTLSamplerMipFilter: NotMipmapped 0, Nearest 1, Linear 2 */
	unsigned s_address, t_address, r_address;   /* MTLSamplerAddressMode: ClampToEdge 0, MirrorClampToEdge 1, Repeat 2, MirrorRepeat 3, ClampToZero 4, ClampToBorderColor 5 */
	int normalized_coordinates;
	float lod_min_clamp, lod_max_clamp;
	unsigned max_anisotropy;
	unsigned compare_function;            /* MTLCompareFunction: Never 0 .. Always 7 */
	unsigned border_color;                /* MTLSamplerBorderColor: TransparentBlack 0, OpaqueBlack 1, OpaqueWhite 2 */
};
/* NULL with the reason for a mode not served (texture.hpp: makeSampler) */
arcturus_engine_sampler *arcturus_engine_sampler_new(arcturus_engine_device *device, const struct arcturus_engine_sampler_desc *desc);
void arcturus_engine_sampler_free(arcturus_engine_sampler *sampler);
const uint32_t *arcturus_engine_sampler_words(arcturus_engine_sampler *sampler);   /* the four TEX_SAMP dwords, for the tests */

/* resource I of a kernel when it is a texture, image or sampler: the dimension (MTLTextureType numbering, 2 for 2D),
 * the element class the kernel addresses it as (0 float, 1 uint, 2 int) and the access it makes (bit 1 read, bit 2 write);
 * -1 for a buffer */
int arcturus_engine_kernel_resource_texture(arcturus_engine_kernel *kernel, unsigned i, unsigned *texture_type, unsigned *element,
    unsigned *access);

/* Rendering (render.hpp): a vertex function and a fragment function compiled and linked for one colour attachment, and
 * draws of them into it, in SYSMEM mode, with no depth yet. Metal's numbers are passed through as everywhere in this
 * header. */
typedef struct arcturus_engine_program arcturus_engine_program;

#define ARCTURUS_ENGINE_TEXTURE_USAGE_RENDER_TARGET 4   /* MTLTextureUsageRenderTarget: arcturus_engine_texture_new accepts it; a draw needs it */

/* VS of VS_LIBRARY and FS of FS_LIBRARY (the same library is fine) compiled here and linked, for a colour attachment of
 * COLOR_PIXEL_FORMAT (MTLPixelFormat, one of the served formats). NULL with the reason: not a vertex / fragment
 * function, the front end's or ir3's refusal by name, a fragment stage with more than one colour output, a depth/stencil/sample-mask output, framebuffer fetch, a varying the
 * vertex stage does not write, a vertex stage with textures, an image in either stage, a format whose element class
 * the fragment output does not match, no compiler in this build. */
arcturus_engine_program *arcturus_engine_program_new(arcturus_engine_library *vs_library, const char *vs,
    arcturus_engine_library *fs_library, const char *fs, unsigned color_pixel_format);
/* the same from two modules' bitcode (-[_MTLFunction bitcodeData] of each) */
arcturus_engine_program *arcturus_engine_program_new_bitcode(const void *vs_bitcode, size_t vs_size,
    const void *fs_bitcode, size_t fs_size, unsigned color_pixel_format);
/* ...each function specialised by its own constants, as each MTLFunction of a pipeline carries its own. FS_BITCODE
 * NULL (or FS_SIZE 0) is a pipeline with no fragment function: a built-in one that writes nothing is drawn, so only
 * depth and stencil come out (a depth-only pass's pipeline). */
arcturus_engine_program *arcturus_engine_program_new_bitcode_constants(const void *vs_bitcode, size_t vs_size,
    const arcturus_engine_constant *vs_constants, unsigned vs_count, const void *fs_bitcode, size_t fs_size,
    const arcturus_engine_constant *fs_constants, unsigned fs_count, unsigned color_pixel_format);
/* a visible function a pipeline links (MTLLinkedFunctions' functions and privateFunctions): its name and its AIR */
typedef struct arcturus_engine_linked {
    const char *name;
    const void *bitcode;
    size_t size;
} arcturus_engine_linked;
/* ...with the COUNT functions the two stages link: a call of a function a stage only declares, which the module names
 * NAME (air.visible_function_references), is a call of LINKED's function called NAME */
arcturus_engine_program *arcturus_engine_program_new_bitcode_linked(const void *vs_bitcode, size_t vs_size,
    const arcturus_engine_constant *vs_constants, unsigned vs_count, const void *fs_bitcode, size_t fs_size,
    const arcturus_engine_constant *fs_constants, unsigned fs_count, const arcturus_engine_linked *linked, unsigned count,
    unsigned color_pixel_format);
/* ...for a pipeline of SAMPLES (its rasterSampleCount: 1, 2 or 4), with COUNT LINKED functions (0: none): a fragment
 * function that reads its colour attachments (framebuffer fetch) reads, of a multisample one, the sample it runs for,
 * and runs once a sample, as Metal runs it. The program's count is SAMPLES, as arcturus_engine_program_set_samples would
 * set it. NULL with the reason (a count other than 1, 2 or 4 among them). */
arcturus_engine_program *arcturus_engine_program_new_bitcode_samples(const void *vs_bitcode, size_t vs_size,
    const arcturus_engine_constant *vs_constants, unsigned vs_count, const void *fs_bitcode, size_t fs_size,
    const arcturus_engine_constant *fs_constants, unsigned fs_count, const arcturus_engine_linked *linked, unsigned count,
    unsigned color_pixel_format, unsigned samples);
/* BASE again with its fragment stage (FS_BITCODE and FS_CONSTANTS, as BASE was made) compiled for the LENGTH BYTES its
 * constant buffer at [[buffer(BINDING)]] holds (compileStage's KnownBuffer): the branches those bytes decide are decided
 * at compile time. Draws whose buffer holds exactly these bytes may use it in BASE's place; BASE's blending, vertex
 * descriptor and sample count come with it. NULL with the reason. */
arcturus_engine_program *arcturus_engine_program_specialize(arcturus_engine_program *base, const void *fs_bitcode, size_t fs_size,
    const arcturus_engine_constant *fs_constants, unsigned fs_count, unsigned binding, const void *bytes, size_t length);
/* ...the same, but only the bytes FOLD marks (LENGTH of them, non-zero: known) compiled as their values; the others are
 * read from the draw's buffer as in BASE. Draws whose buffer holds the same marked bytes may use it, whatever the
 * others hold. FOLD NULL: every byte, as arcturus_engine_program_specialize. */
arcturus_engine_program *arcturus_engine_program_specialize_part(arcturus_engine_program *base, const void *fs_bitcode, size_t fs_size,
    const arcturus_engine_constant *fs_constants, unsigned fs_count, unsigned binding, const void *bytes, const uint8_t *fold, size_t length);
/* ...the same only if the stage cache holds that fragment stage already (compiler.hpp: compileStageCached): NULL, and no
 * reason left, when it does not -- nothing is compiled, so that a draw may ask and wait for the answer */
arcturus_engine_program *arcturus_engine_program_specialize_cached(arcturus_engine_program *base, const void *fs_bitcode, size_t fs_size,
    const arcturus_engine_constant *fs_constants, unsigned fs_count, unsigned binding, const void *bytes, const uint8_t *fold, size_t length);
/* what the compiler is (compiler.hpp: compilerBuild): a key for what is kept of its answers across boots */
const char *arcturus_engine_compiler_build(void);
/* the compiled stages of the writable cache (ARCTURUS_ENGINE_CACHE) that are of other builds of the compiler, taken away:
 * how many */
unsigned arcturus_engine_cache_prune(void);
/* the stage cache's generation: its files' names begin with it as 8 hex digits (0: no compiler) */
unsigned arcturus_engine_cache_generation(void);
/* Which of the LENGTH bytes of the fragment function's constant buffer at [[buffer(BINDING)]] its control flow depends on
 * (compiler.hpp: knownBufferControlBytes): MASK gets LENGTH bytes, 1 where so. 0, or -1 with the reason. */
int arcturus_engine_function_control_bytes(const void *fs_bitcode, size_t fs_size, const arcturus_engine_constant *fs_constants,
    unsigned fs_count, unsigned binding, size_t length, uint8_t *mask);
/* STAGE 0 = vertex, 1 = fragment: how many instruction words that stage compiled to */
unsigned arcturus_engine_program_stage_words(arcturus_engine_program *program, unsigned stage);
void arcturus_engine_program_free(arcturus_engine_program *program);
/* the buffers made from the kernel and those taken again from a queue's pool since the last call, and the bytes made */
void arcturus_engine_buffer_counts(unsigned *made, unsigned *reused, unsigned long long *bytes);
const char *arcturus_engine_program_name(arcturus_engine_program *program);   /* "vs+fs" */
/* STAGE 0 = vertex, 1 = fragment: the resources that stage binds, as arcturus_engine_kernel_resource reports a kernel's */
unsigned arcturus_engine_program_resource_count(arcturus_engine_program *program, unsigned stage);
int arcturus_engine_program_resource(arcturus_engine_program *program, unsigned stage, unsigned i,
    unsigned *kind, unsigned *index, unsigned *size_bytes);

/* the program's vertex descriptor (MTLRenderPipelineDescriptor.vertexDescriptor), Metal's numbers: [[attribute(INDEX)]]
 * is FORMAT (MTLVertexFormat; all but FloatRGB9E5 served) at OFFSET bytes into each vertex of
 * [[buffer(BUFFER_INDEX)]]; that buffer's layout is STRIDE bytes a vertex and STEP_FUNCTION (MTLVertexStepFunction;
 * PerVertex 1 served). -1 with the reason for an index past 30. What is not served is refused by the draw, by name. */
int arcturus_engine_program_set_vertex_attribute(arcturus_engine_program *program, unsigned index, unsigned format, unsigned offset,
    unsigned buffer_index);
int arcturus_engine_program_set_vertex_layout(arcturus_engine_program *program, unsigned buffer_index, unsigned stride,
    unsigned step_function, unsigned step_rate);
/* colour attachment 0's blend (MTLRenderPipelineColorAttachmentDescriptor), Metal's numbers: ENABLED (blendingEnabled),
 * RGB_OP / ALPHA_OP (MTLBlendOperation), the four factors (MTLBlendFactor; the Source1 ones refused at the draw: no
 * dual-source blending), WRITE_MASK (MTLColorWriteMask: Red 8, Green 4, Blue 2, Alpha 1). Off with the mask 0xf until
 * this is called. What a draw cannot serve (blending into an integer format, say) it refuses by name. */
void arcturus_engine_program_set_blend(arcturus_engine_program *program, int enabled, unsigned rgb_op, unsigned alpha_op,
    unsigned src_rgb, unsigned dst_rgb, unsigned src_alpha, unsigned dst_alpha, unsigned write_mask);
/* MTLRenderPipelineDescriptor.rasterSampleCount: 1 (the default), 2 or 4; a draw refuses attachments of another count.
 * -1 for any other count. A fragment function that reads its target was compiled for the count it was made with
 * (arcturus_engine_program_new_bitcode_samples): a draw of it into a target of another count is refused by name */
int arcturus_engine_program_set_samples(arcturus_engine_program *program, unsigned samples);
/* MTLRenderPipelineDescriptor.alphaToCoverageEnabled and alphaToOneEnabled (both 0 until this is called): the alpha of
 * [[color(0)]] says how many of a pixel's samples are drawn, and every float colour is then written with an alpha of 1 */
void arcturus_engine_program_set_alpha(arcturus_engine_program *program, int to_coverage, int to_one);
/* MTLRenderPipelineDescriptor.rasterizationEnabled (1 until this is called): 0, and a draw runs its vertex function, for
 * what it stores in device buffers, and draws nothing */
void arcturus_engine_program_set_rasterizes(arcturus_engine_program *program, int rasterizes);
/* the blending of colour attachment INDEX (0 to 7; 0 is arcturus_engine_program_set_blend): -1 past 7 */
int arcturus_engine_program_set_blend_at(arcturus_engine_program *program, unsigned index, int enabled, unsigned rgb_op, unsigned alpha_op,
    unsigned src_rgb, unsigned dst_rgb, unsigned src_alpha, unsigned dst_alpha, unsigned write_mask);

/* the colour attachments a draw of PROGRAM writes, as a mask: those its fragment function writes ([[color(n)]]) with a
 * write mask that lets something through (as arcturus_engine_program_set_blend_at left it) */
unsigned arcturus_engine_program_color_writes(arcturus_engine_program *program);

struct arcturus_engine_viewport { double x, y, width, height, znear, zfar; };   /* MTLViewport: origin top left, NDC y up */
struct arcturus_engine_scissor { unsigned x, y, width, height; };              /* MTLScissorRect */

/* MTLRenderPassDescriptor's colour attachment 0, as the plug-in reads it */
struct arcturus_engine_render_pass {
	arcturus_engine_texture *color0;     /* made with usage bit 4 */
	unsigned load_action;             /* MTLLoadAction: DontCare 0, Load 1, Clear 2 (the whole attachment filled before the draw) */
	unsigned store_action;            /* MTLStoreAction: DontCare 0, Store 1; others refused */
	double clear_color[4];            /* MTLClearColor, read only for Clear: RGBA; whole numbers 0..2^32-1 for a Uint attachment */
	float blend_color[4];             /* -setBlendColorRed:green:blue:alpha:, the encoder's state each draw reads (0 by default) */
	/* the depth attachment (a Depth32Float texture, 252, made with render-target usage alone) or NULL, its MTLLoadAction
	 * and MTLStoreAction, and the clear depth (0 to 1) read for a Clear */
	arcturus_engine_texture *depth;
	unsigned depth_load_action, depth_store_action;
	double clear_depth;
	/* -setDepthStencilState:'s depth half, each draw reads it: when DEPTH_STATE_SET is 0 Metal's default (compare Always,
	 * no write: no test), so that a zeroed struct is Metal's default; else DEPTH_COMPARE (MTLCompareFunction, Never 0 ..
	 * Always 7) and DEPTH_WRITE */
	int depth_state_set;
	unsigned depth_compare;
	int depth_write;
	/* colour attachments 1 to 7 (colorAttachments[1..7]), each the size of color0, TEXTURE NULL when not set, with
	 * color0's rules for the actions and the clear colour. One the fragment function writes ([[color(n)]]) is drawn
	 * into; one it does not write is cleared by a Clear and otherwise left as it is. */
	struct arcturus_engine_color_attachment {
		arcturus_engine_texture *texture;
		unsigned load_action, store_action;
		double clear_color[4];
		unsigned level;                   /* the mip level drawn into */
		unsigned slice;                   /* the 2D array's layer, cube's face or 3D texture's plane drawn into */
	} more[7];
	unsigned color0_level;                    /* color0's mip level drawn into (MTLRenderPassAttachmentDescriptor.level) */
	/* the stencil attachment: the depth texture itself when it is Depth32Float_Stencil8 (260), or NULL; its MTLLoadAction,
	 * MTLStoreAction and clear value (read for a Clear) */
	arcturus_engine_texture *stencil;
	unsigned stencil_load_action, stencil_store_action;
	unsigned clear_stencil;
	/* -setDepthStencilState:'s stencil half and -setStencilReferenceValue:, each draw reads them: STENCIL_STATE_SET 0 is
	 * no test (Metal's default, a descriptor with no stencil faces); each face an MTLCompareFunction, three
	 * MTLStencilOperations (stencil fail, depth fail, both pass) and the read and write masks */
	int stencil_state_set;
	struct arcturus_engine_stencil_face {
		unsigned compare, stencil_fail, depth_fail, pass, read_mask, write_mask;
	} stencil_front, stencil_back;
	unsigned stencil_front_reference, stencil_back_reference;
	/* the pass's visibilityResultBuffer and -setVisibilityResultMode:offset:, each draw reads them: VISIBILITY_MODE an
	 * MTLVisibilityResultMode (Disabled 0, Boolean 1, Counting 2); a kept mode adds the samples the draw lets through to
	 * the 64-bit word at VISIBILITY_OFFSET, zeroed first when VISIBILITY_RESET (the encoder's first draw into it) */
	arcturus_engine_buffer *visibility;
	unsigned visibility_mode;
	uint64_t visibility_offset;
	int visibility_reset;
	/* -setCullMode: and -setFrontFacingWinding:, each draw reads them: CULL_MODE an MTLCullMode (None 0, Front 1, Back 2),
	 * WINDING the front face's MTLWinding (Clockwise 0, Metal's default; CounterClockwise 1). Zero is Metal's default for both */
	unsigned cull_mode, winding;
	unsigned color0_slice;                    /* color0's layer, face or plane drawn into (MTLRenderPassAttachmentDescriptor.slice) */
	unsigned depth_level;                     /* the depth attachment's mip level drawn into */
	unsigned depth_slice;                     /* a depth 2D array's layer drawn into (MTLRenderPassDepthAttachmentDescriptor.slice) */
	/* each colour attachment's resolveTexture (MTLStoreActionMultisampleResolve or StoreAndMultisampleResolve, as the
	 * descriptor gives them): RESOLVE[0] colour 0's, RESOLVE[i] more[i - 1]'s, NULL for none; RESOLVE_LEVEL its level.
	 * The pass resolves into it as it ends -- in tiles as the store, in sysmem by the 2D engine after it -- and the
	 * attachment's STORE_ACTION says whether its samples are kept besides (Store 1) or not (DontCare 0) */
	arcturus_engine_texture *resolve[8];
	unsigned resolve_level[8];
	/* -setDepthBias:slopeScale:clamp:, each draw of triangles reads them: DEPTH_BIAS steps of the depth format,
	 * DEPTH_BIAS_SLOPE times the depth's slope, DEPTH_BIAS_CLAMP the bound of the two together (0: none).
	 * DEPTH_BIAS_STEP is how many of the format's steps one of DEPTH_BIAS is, for a depth kept in a finer format than
	 * the one it was asked in (0: one) */
	float depth_bias, depth_bias_slope, depth_bias_clamp, depth_bias_step;
	int depth_clamp;                          /* -setDepthClipMode:, each draw reads it: MTLDepthClipModeClip 0, Clamp 1 */
	int outlined;                             /* -setTriangleFillMode:, each draw reads it: MTLTriangleFillModeFill 0, Lines 1 */
	unsigned resolve_slice[8];                /* the layer, face or plane of RESOLVE[i] it is resolved into */
	/* MTLRenderPassDescriptor's renderTargetWidth and -Height, 0: as far as the attachments go. A pass that draws leaves
	 * what lies past them alone; one that only clears clears it all, as on a Mac */
	unsigned target_width, target_height;
};

/* One draw: PROGRAM over VERTEX_COUNT vertices from VERTEX_START, PRIMITIVE an MTLPrimitiveType (Point 0, Line 1,
 * LineStrip 2, Triangle 3, TriangleStrip 4; 3 and 4 are served), INSTANCE_COUNT (1 or more), into PASS's
 * attachment through VIEWPORT and SCISSOR (NULL: the whole attachment), with the two stages' [[buffer(n)]] tables (step
 * one: counts of 0 only). -1 with the reason when the program, the pass and the draw do not fit together; everything
 * stays alive until the command buffer completes. Each call is one complete pass (begin, state, draw, end). */
int arcturus_engine_cb_draw(arcturus_engine_cb *cb, arcturus_engine_program *program,
    const struct arcturus_engine_render_pass *pass, const struct arcturus_engine_viewport *viewport,
    const struct arcturus_engine_scissor *scissor, unsigned primitive, unsigned vertex_start, unsigned vertex_count,
    unsigned instance_count,
    arcturus_engine_buffer *const *vs_buffers, const uint64_t *vs_offsets, unsigned vs_count,
    arcturus_engine_buffer *const *fs_buffers, const uint64_t *fs_offsets, unsigned fs_count);
/* the same with the fragment stage's FS_TEXTURES[n] at [[texture(n)]] for n < FS_TEXTURE_COUNT and FS_SAMPLERS[m] at
 * [[sampler(m)]] (NULL: nothing there). -1 with the reason: a texture or sampler the fragment function samples and
 * nothing bound there, a texture whose element class is not the function's, one made without read usage.
 * arcturus_engine_cb_draw is this with neither. */
int arcturus_engine_cb_draw2(arcturus_engine_cb *cb, arcturus_engine_program *program,
    const struct arcturus_engine_render_pass *pass, const struct arcturus_engine_viewport *viewport,
    const struct arcturus_engine_scissor *scissor, unsigned primitive, unsigned vertex_start, unsigned vertex_count,
    unsigned instance_count,
    arcturus_engine_buffer *const *vs_buffers, const uint64_t *vs_offsets, unsigned vs_count,
    arcturus_engine_buffer *const *fs_buffers, const uint64_t *fs_offsets, unsigned fs_count,
    arcturus_engine_texture *const *fs_textures, unsigned fs_texture_count,
    arcturus_engine_sampler *const *fs_samplers, unsigned fs_sampler_count);
/* -drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:: arcturus_engine_cb_draw2 with BASE_INSTANCE, the first
 * instance [[instance_id]] counts from and per-instance attributes are fetched from */
int arcturus_engine_cb_draw3(arcturus_engine_cb *cb, arcturus_engine_program *program,
    const struct arcturus_engine_render_pass *pass, const struct arcturus_engine_viewport *viewport,
    const struct arcturus_engine_scissor *scissor, unsigned primitive, unsigned vertex_start, unsigned vertex_count,
    unsigned instance_count, unsigned base_instance,
    arcturus_engine_buffer *const *vs_buffers, const uint64_t *vs_offsets, unsigned vs_count,
    arcturus_engine_buffer *const *fs_buffers, const uint64_t *fs_offsets, unsigned fs_count,
    arcturus_engine_texture *const *fs_textures, unsigned fs_texture_count,
    arcturus_engine_sampler *const *fs_samplers, unsigned fs_sampler_count);
/* -drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:, the
 * tables as arcturus_engine_cb_draw2's: INDEX_COUNT indices of INDEX_TYPE (MTLIndexType: UInt16 0, UInt32 1) from
 * INDEX_BUFFER at INDEX_OFFSET, BASE_VERTEX added to each (a negative one too), primitive restart at the type's
 * all-ones as Metal has it; BASE_INSTANCE the first instance [[instance_id]] counts from. The index buffer stays alive until the command buffer completes. */
int arcturus_engine_cb_draw_indexed(arcturus_engine_cb *cb, arcturus_engine_program *program,
    const struct arcturus_engine_render_pass *pass, const struct arcturus_engine_viewport *viewport,
    const struct arcturus_engine_scissor *scissor, unsigned primitive, unsigned index_count, unsigned index_type,
    arcturus_engine_buffer *index_buffer, uint64_t index_offset, unsigned instance_count, int base_vertex, unsigned base_instance,
    arcturus_engine_buffer *const *vs_buffers, const uint64_t *vs_offsets, unsigned vs_count,
    arcturus_engine_buffer *const *fs_buffers, const uint64_t *fs_offsets, unsigned fs_count,
    arcturus_engine_texture *const *fs_textures, unsigned fs_texture_count,
    arcturus_engine_sampler *const *fs_samplers, unsigned fs_sampler_count);
/* The vertex stage's [[texture(n)]] and [[sampler(m)]] for the draws that follow on CB (setVertexTexture /
 * setVertexSamplerState): TEXTURES[n] for n < TEXTURE_COUNT and SAMPLERS[m] for m < SAMPLER_COUNT, NULL nothing
 * there; the tables are copied, and stay until the next call (counts of 0 clear them). The draws judge them as they
 * judge the fragment stage's. Every draw call above takes them. */
void arcturus_engine_cb_set_vertex_textures(arcturus_engine_cb *cb, arcturus_engine_texture *const *textures, unsigned texture_count,
    arcturus_engine_sampler *const *samplers, unsigned sampler_count);
/* A pass with no draw, as an encoder that recorded none ends: only a Clear writes anything then (PASS's load action
 * must be 2), and the attachment is filled with its clear colour. -1 with the reason otherwise. With draws, each
 * arcturus_engine_cb_draw is a whole pass of its own: the caller passes the Clear to the first and Load to the rest. */
int arcturus_engine_cb_clear(arcturus_engine_cb *cb, const struct arcturus_engine_render_pass *pass);

arcturus_engine_queue *arcturus_engine_queue_new(arcturus_engine_device *device);
void arcturus_engine_queue_free(arcturus_engine_queue *queue);
/* Deferred recording, off by default: with ON, what each command buffer of this queue is told to record (draws, clears,
 * the state the draws read, the commit) is done by a thread of the queue's own, in the order it was told, and the call
 * returns at once -- a draw's encoding then runs beside the caller's next work. A refused draw or clear is reported
 * there (stderr) and fails its command buffer, as arcturus_engine_cb_refuse would; the call itself returns 0. Copies,
 * fills, blits, dispatches and anything asked back wait for what was told before them. Set it with no command buffer
 * of the queue being recorded. */
void arcturus_engine_queue_set_deferred(arcturus_engine_queue *queue, int on);

arcturus_engine_cb *arcturus_engine_cb_new(arcturus_engine_queue *queue);
/* the command buffer is released by its owner; one still in flight is waited for first. It may be freed inside its
 * own callback (the callback is the last thing to use the pointer). */
void arcturus_engine_cb_free(arcturus_engine_cb *cb);
int arcturus_engine_cb_copy(arcturus_engine_cb *cb, arcturus_engine_buffer *from, uint64_t from_offset, arcturus_engine_buffer *to,
    uint64_t to_offset, uint64_t length);
int arcturus_engine_cb_fill(arcturus_engine_cb *cb, arcturus_engine_buffer *buffer, uint64_t offset, uint64_t length, uint8_t value);
/* -copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:...: SW x SH at (SX, SY) of FROM's level
 * FROM_LEVEL into DW x DH at (DX, DY) of TO's level TO_LEVEL, one pixel format; another size is a scale, LINEAR filtered.
 * -1 with the reason (the command buffer ends in error). */
int arcturus_engine_cb_blit(arcturus_engine_cb *cb, arcturus_engine_texture *from, unsigned from_level, unsigned sx, unsigned sy,
    unsigned sw, unsigned sh, arcturus_engine_texture *to, unsigned to_level, unsigned dx, unsigned dy, unsigned dw,
    unsigned dh, int linear);
/* A depth attachment's resolve (MTLStoreActionMultisampleResolve): one depth out of each pixel's samples in FROM, a
 * multisample depth texture whose pass stored them, into slice TO_SLICE of level TO_LEVEL of TO, a depth texture of one
 * sample and that size: WIDTH x HEIGHT of it from the top left corner, 0 the whole of a side. FILTER is an
 * MTLMultisampleDepthResolveFilter: Sample0 0, Min 1, Max 2. It is a draw over the window, a pass of its own. The stencil of either is left alone. -1 with the reason. */
int arcturus_engine_cb_resolve_depth(arcturus_engine_cb *cb, arcturus_engine_texture *from, arcturus_engine_texture *to, unsigned to_level,
    unsigned to_slice, unsigned width, unsigned height, unsigned filter);
/* A stencil attachment's: one stencil out of each pixel's samples in FROM, a multisample texture that has one and whose pass
 * stored it, into TO's, of one sample and that size (a texture's first level and slice alone have a stencil). FILTER is whose:
 * sample 0's 0, that of the sample with the least depth 1, with the greatest 2 -- MTLMultisampleStencilResolveFilterDepthResolvedSample
 * is the depth's own filter, and reads FROM's depths, which must be stored then. The depths of TO are left alone. */
int arcturus_engine_cb_resolve_stencil(arcturus_engine_cb *cb, arcturus_engine_texture *from, arcturus_engine_texture *to, unsigned width,
    unsigned height, unsigned filter);
/* arcturus_engine_cb_blit, texel for texel, out of FROM's slice FROM_SLICE into TO's slice TO_SLICE: an array's layer, a cube's face or a
 * 3D texture's plane, 0 of anything else. A depth texture's (one sample) is drawn into the other, and its stencil too. */
int arcturus_engine_cb_copy_slice(arcturus_engine_cb *cb, arcturus_engine_texture *from, unsigned from_slice, unsigned from_level, unsigned sx,
    unsigned sy, unsigned w, unsigned h, arcturus_engine_texture *to, unsigned to_slice, unsigned to_level, unsigned dx, unsigned dy);
/* -copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:...: BUFFER's rows from OFFSET,
 * BYTES_PER_ROW and BYTES_PER_IMAGE apart (any strides that hold them), into W x H at (X, Y) of TEXTURE's level LEVEL,
 * slices Z to Z + D - 1; the other way, -copyFromTexture:...toBuffer:.... The bits as they are when the GPU gets to it, a
 * block format's blocks. -1 with the reason: a region either does not hold, or a texture that is no rows of its format
 * (two planes, several samples, PVRTC). A depth texture's are its floats, an image at a time: a kernel writes them, a draw
 * puts them back (within 0 to 1, as a depth is), and the stencil of one that has it is left alone. */
int arcturus_engine_cb_copy_rows_in(arcturus_engine_cb *cb, arcturus_engine_buffer *buffer, uint64_t offset, uint64_t bytes_per_row,
    uint64_t bytes_per_image, arcturus_engine_texture *texture, unsigned level, unsigned x, unsigned y, unsigned z, unsigned w, unsigned h, unsigned d);
int arcturus_engine_cb_copy_rows_out(arcturus_engine_cb *cb, arcturus_engine_buffer *buffer, uint64_t offset, uint64_t bytes_per_row,
    uint64_t bytes_per_image, arcturus_engine_texture *texture, unsigned level, unsigned x, unsigned y, unsigned z, unsigned w, unsigned h, unsigned d);
/* the same of one plane of a depth texture, its rows in the buffer being: PLANE_DEPTH, floats; PLANE_DEPTH16, 16 bits a depth, 0
 * to 1 in 65535 steps (a Depth16Unorm texture is kept as Depth32Float); PLANE_STENCIL, a byte a pixel (of the first level and
 * slice, which alone have one). The other plane is left alone. OFFSET and BYTES_PER_ROW are whole texels of it */
#define ARCTURUS_ENGINE_PLANE_DEPTH 0
#define ARCTURUS_ENGINE_PLANE_DEPTH16 1
#define ARCTURUS_ENGINE_PLANE_STENCIL 2
int arcturus_engine_cb_copy_plane_in(arcturus_engine_cb *cb, arcturus_engine_buffer *buffer, uint64_t offset, uint64_t bytes_per_row,
    arcturus_engine_texture *texture, unsigned plane, unsigned level, unsigned x, unsigned y, unsigned slice, unsigned w, unsigned h);
int arcturus_engine_cb_copy_plane_out(arcturus_engine_cb *cb, arcturus_engine_buffer *buffer, uint64_t offset, uint64_t bytes_per_row,
    arcturus_engine_texture *texture, unsigned plane, unsigned level, unsigned x, unsigned y, unsigned slice, unsigned w, unsigned h);
unsigned arcturus_engine_texture_slices(arcturus_engine_texture *texture);   /* how many of them */
/* FROM's level 0 into TO's level 0 turned by the 2D engine (a6xx_rotation ROTATION: 1 and 3 quarter turns, which take
 * a TO of FROM's sides swapped, 2 a half turn, 4 and 5 the flips): one pixel format, copied pixel for pixel. A
 * framebuffer CoreAnimation renders landscape over the portrait display surface goes into it so. -1 with the reason. */
int arcturus_engine_cb_blit_rotated(arcturus_engine_cb *cb, arcturus_engine_texture *from, arcturus_engine_texture *to, unsigned rotation);
/* What a refused draw, dispatch, copy or clear does to CB (CommandBuffer::setSkipRefused): 0, the default, ends CB in
 * error with the reason; 1 leaves that piece of work out and runs the rest, as Apple's driver runs a frame whatever is
 * wrong in it. arcturus_engine_cb_refuse is the caller's own refusal of a piece of work, by the same rule; it returns -1,
 * and arcturus_engine_cb_skipped how many were left out and the last reason. */
void arcturus_engine_cb_skip_refused(arcturus_engine_cb *cb, int on);
/* CB's passes timed by the GPU's own counter (CommandBuffer::setProfile, before anything is recorded) and, once it has
 * completed, pass I's kind (0 draw, 1 copy, 2 clear, 3 dispatch), target size, draws and microseconds; the count of
 * passes timed is returned, -1 for an I past them (any pointer may be NULL) */
void arcturus_engine_cb_set_profile(arcturus_engine_cb *cb, int on);
int arcturus_engine_cb_pass_time(arcturus_engine_cb *cb, unsigned i, unsigned *kind, unsigned *width, unsigned *height, unsigned *draws, double *us);
/* what CB holds so far (CommandBuffer::counts): passes opened, draws, dispatches, copies and clears; any pointer NULL */
void arcturus_engine_cb_counts(arcturus_engine_cb *cb, unsigned *passes, unsigned *draws, unsigned *dispatches, unsigned *copies, unsigned *clears);
/* of CB's GMEM passes, those binned by the hardware first (0 once a visibility stream overran: CommandQueue::binningOk) */
unsigned arcturus_engine_cb_binned_passes(arcturus_engine_cb *cb);
/* tiled rendering (render::Options::gmem) for CB's passes from now on, on by default; and of what CB holds, the passes
 * drawn in GMEM and their tiles, and pass I's tiles as profiled (0: in sysmem, -1 past them) */
void arcturus_engine_cb_set_gmem(arcturus_engine_cb *cb, int on);
/* GMEM's refinements turned off (CommandBuffer::setGmemOff's bits: 1 whole area, 2 every attachment, 4 fetch barrier) */
void arcturus_engine_cb_set_gmem_off(arcturus_engine_cb *cb, unsigned bits);
/* GMEM or sysmem for each of CB's passes by what such passes cost the queue before (CommandBuffer::setGmemTuned) */
void arcturus_engine_cb_set_gmem_tuned(arcturus_engine_cb *cb, int on);
/* GMEM only for a pass whose like had at least DRAWS draws the last time (CommandBuffer::setGmemMinDraws); 0: off */
void arcturus_engine_cb_set_gmem_min_draws(arcturus_engine_cb *cb, unsigned draws);
/* the next draw's triangles cover every pixel of its pass (CommandBuffer::setCovers): if it replaces what it covers, the
 * pass's draws before it are left out; and how many were, in CB so far */
void arcturus_engine_cb_set_covers(arcturus_engine_cb *cb);
unsigned arcturus_engine_cb_hidden_draws(arcturus_engine_cb *cb);
/* GMEM only when a single-sample pass spans at most TILES tiles (CommandBuffer::setGmemMaxTiles); 0: no limit */
void arcturus_engine_cb_set_gmem_max_tiles(arcturus_engine_cb *cb, unsigned tiles);
/* CB's GMEM passes binned by the hardware first, each tile drawing only the draws that reach it (CommandBuffer::setGmemBinning) */
void arcturus_engine_cb_set_gmem_binning(arcturus_engine_cb *cb, int on);
/* every fragment texture of CB's draws the null texture (CommandBuffer::setNullFsTextures): for measuring only */
void arcturus_engine_cb_set_null_fs_textures(arcturus_engine_cb *cb, int on);
/* each draw of CB's sysmem passes timed alone (CommandBuffer::setProfileDraws, before anything is recorded) and, once it
 * has completed, draw I's program name (valid while CB lives) and microseconds; the count is returned, -1 past them */
void arcturus_engine_cb_set_profile_draws(arcturus_engine_cb *cb, int on);
int arcturus_engine_cb_draw_time(arcturus_engine_cb *cb, unsigned i, const char **name, double *us);
/* draw I's pass (an index of arcturus_engine_cb_pass_time's) and the pixels it can touch, X0 Y0 X1 Y1; -1 past them */
int arcturus_engine_cb_draw_place(arcturus_engine_cb *cb, unsigned i, unsigned *pass, unsigned area[4]);
void arcturus_engine_cb_gmem_counts(arcturus_engine_cb *cb, unsigned *passes, unsigned *tiles);
/* pass I's colour attachments as a mask, and those its draws wrote or read (a GMEM pass's; 0 for a sysmem one): -1 past the passes */
int arcturus_engine_cb_pass_attachments(arcturus_engine_cb *cb, unsigned i, unsigned *attached, unsigned *touched);
/* the first draw of that pass that read a colour attachment past the first, "ATTACHMENT by draw N PROGRAM"; "" when none did */
const char *arcturus_engine_cb_pass_reader(arcturus_engine_cb *cb, unsigned i);
int arcturus_engine_cb_pass_tiles(arcturus_engine_cb *cb, unsigned i);
/* pass I's draws that read their attachments (framebuffer fetches) and those of them that had the fetch barrier: -1 past the passes */
int arcturus_engine_cb_pass_fetches(arcturus_engine_cb *cb, unsigned i, unsigned *fetches, unsigned *barriers);
/* why CB's last pass refused for GMEM was refused ("" when none was); valid while CB lives */
const char *arcturus_engine_cb_gmem_refusal(arcturus_engine_cb *cb);
/* why profiled pass I (arcturus_engine_cb_pass_time's) of draws was drawn in sysmem, "" for a GMEM pass or past the passes;
 * valid while CB lives */
const char *arcturus_engine_cb_pass_sysmem_why(arcturus_engine_cb *cb, unsigned i);
int arcturus_engine_cb_refuse(arcturus_engine_cb *cb, const char *why);
/* what the draws recorded so far store in buffers and textures is there for the draws after this, in the same pass too
 * (-memoryBarrierWithScope:afterStages:beforeStages:); between passes, dispatches and copies it always is */
void arcturus_engine_cb_barrier(arcturus_engine_cb *cb);
unsigned arcturus_engine_cb_skipped(arcturus_engine_cb *cb, const char **last);
/* -generateMipmapsForTexture: */
int arcturus_engine_cb_generate_mipmaps(arcturus_engine_cb *cb, arcturus_engine_texture *texture);
/* KERNEL over GROUPS threadgroups of THREADS threads each (MTLComputeCommandEncoder's dispatchThreadgroups:
 * threadsPerThreadgroup:), with BUFFERS[i] at OFFSETS[i] bound at Metal index i for i < COUNT (NULL: nothing there).
 * -1 with the reason when the kernel and the bindings do not fit together; the kernel and the buffers stay alive
 * until the command buffer completes, whatever the caller frees meanwhile. */
int arcturus_engine_cb_dispatch(arcturus_engine_cb *cb, arcturus_engine_kernel *kernel, const unsigned groups[3], const unsigned threads[3],
    arcturus_engine_buffer *const *buffers, const uint64_t *offsets, unsigned count);
/* the same with TEXTURES[n] at Metal texture index n for n < TEXTURE_COUNT (a sampled texture or an image, whichever the
 * kernel declared at n; NULL: nothing there) and SAMPLERS[m] at sampler index m for m < SAMPLER_COUNT. -1 with the reason:
 * a declared texture or sampler missing, a texture whose dimension or element class is not the kernel's, one made without
 * write usage where the kernel writes. arcturus_engine_cb_dispatch is this with no textures and no samplers. */
int arcturus_engine_cb_dispatch2(arcturus_engine_cb *cb, arcturus_engine_kernel *kernel, const unsigned groups[3], const unsigned threads[3],
    arcturus_engine_buffer *const *buffers, const uint64_t *offsets, unsigned count,
    arcturus_engine_texture *const *textures, unsigned texture_count,
    arcturus_engine_sampler *const *samplers, unsigned sampler_count);
/* dispatchThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerThreadgroup:: as arcturus_engine_cb_dispatch2
 * with the group counts three 32-bit words in ARGS at ARGS_OFFSET (a multiple of 4), read by the GPU when the dispatch
 * runs -- an earlier dispatch on the queue may write them. -1 with the reason, as the direct form. */
int arcturus_engine_cb_dispatch_indirect(arcturus_engine_cb *cb, arcturus_engine_kernel *kernel, arcturus_engine_buffer *args, uint64_t args_offset,
    const unsigned threads[3], arcturus_engine_buffer *const *buffers, const uint64_t *offsets, unsigned count,
    arcturus_engine_texture *const *textures, unsigned texture_count, arcturus_engine_sampler *const *samplers, unsigned sampler_count);
/* the next draw on CB (arcturus_engine_cb_draw2/3 or _draw_indexed) is indirect: its counts, starts and bases are the
 * words at OFFSET of ARGS when the GPU runs it (MTLDrawPrimitivesIndirectArguments, or the indexed form for an indexed
 * draw), and the call's own counts are not read; the index buffer, type and offset still are. That draw alone. */
void arcturus_engine_cb_set_indirect(arcturus_engine_cb *cb, arcturus_engine_buffer *args, uint64_t offset);
/* OTHER's recorded work after CB's, as if recorded on CB (a parallel render encoder's sub-encoders, appended in the
 * order they were made): OTHER is left empty, to be freed uncommitted. -1 with the reason, the error OTHER ended in
 * among them (CB ends in it too). */
int arcturus_engine_cb_append(arcturus_engine_cb *cb, arcturus_engine_cb *other);
/* dispatchThreads:threadsPerThreadgroup:: as arcturus_engine_cb_dispatch2 over a grid of THREADS in groups of SIZE. Along
 * an axis SIZE does not divide, the last group is as short as Metal makes it. The GPU runs groups of one size in a
 * dispatch, so such a grid is up to eight of them, one after another, and the kernel is compiled a second time, at the
 * first such grid, to be told where in the grid each of them lies. A grid of whole groups, or one short group along an
 * axis, is one dispatch of the kernel as it was compiled. */
int arcturus_engine_cb_dispatch_threads(arcturus_engine_cb *cb, arcturus_engine_kernel *kernel, const uint64_t threads[3], const uint64_t size[3],
    arcturus_engine_buffer *const *buffers, const uint64_t *offsets, unsigned count,
    arcturus_engine_texture *const *textures, unsigned texture_count,
    arcturus_engine_sampler *const *samplers, unsigned sampler_count);
/* setThreadgroupMemoryLength:atIndex: 0 for the dispatches that follow on CB: LENGTH bytes for a kernel's
 * [[threadgroup(0)]] argument, given past its static threadgroup arrays (a kernel without the argument ignores it) */
void arcturus_engine_cb_set_threadgroup_length(arcturus_engine_cb *cb, unsigned length);
/* setThreadgroupMemoryLength:atIndex: for any INDEX below 8 (0 as above): a kernel with more than one [[threadgroup(n)]]
 * argument has them end to end past its static arrays in index order, each LENGTH rounded up to 16 */
void arcturus_engine_cb_set_threadgroup_length_at(arcturus_engine_cb *cb, unsigned index, unsigned length);
/* something the caller could not record: the command buffer will end in ARCTURUS_ENGINE_ERROR, saying WHY */
void arcturus_engine_cb_fail(arcturus_engine_cb *cb, const char *why);
/* CALLBACK(CB, CONTEXT) runs once, after completion or error, on the queue's thread; may be NULL */
void arcturus_engine_cb_commit(arcturus_engine_cb *cb, void (*callback)(arcturus_engine_cb *cb, void *context), void *context);
/*
 * The same for a buffer that draws into the COUNT IOSurfaces of these IDs, one of which the caller has the display show right
 * after. Not 0: the display knows of the drawing already, though the recording thread may still be at it, and waits for it
 * itself. 0: it does not, for one of them at least, and arcturus_engine_cb_wait_scheduled comes before the surface is shown.
 */
int arcturus_engine_cb_commit_ahead(arcturus_engine_cb *cb, void (*callback)(arcturus_engine_cb *cb, void *context), void *context,
				    const uint32_t *surfaces, unsigned count);
void arcturus_engine_cb_wait(arcturus_engine_cb *cb);
/* until the commit has reached the kernel (Metal's waitUntilScheduled): with deferred recording arcturus_engine_cb_commit
 * only posts it to the queue's recording thread, and the GPU has nothing of it when that call returns */
void arcturus_engine_cb_wait_scheduled(arcturus_engine_cb *cb);
/* (metal_canary) the submission number a committed buffer was given, 0 before; whether QUEUE's submission FENCE has
 * been passed by the GPU, now, without waiting */
uint32_t arcturus_engine_cb_fence(arcturus_engine_cb *cb);
int arcturus_engine_queue_fence_passed(arcturus_engine_queue *queue, uint32_t fence);
enum arcturus_engine_status arcturus_engine_cb_status(arcturus_engine_cb *cb);
/* why it ended in ARCTURUS_ENGINE_ERROR, or "" */
const char *arcturus_engine_cb_error(arcturus_engine_cb *cb);
/* how long the GPU had it, in nanoseconds (commit to fence), once completed */
int64_t arcturus_engine_cb_gpu_nanoseconds(arcturus_engine_cb *cb);

#ifdef __cplusplus
}
#endif

#endif

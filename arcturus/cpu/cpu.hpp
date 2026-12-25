// The engine without a GPU: shaders, draws, dispatches and copies run by this device's processor cores.
//
// SPDX-License-Identifier: MIT
//
// Everything above this line of the engine is the same for every device: Metal's objects, the formats, the front end
// that reads Apple's bitcode, reflection, argument buffers, the cache of compiled stages. What differs is who runs the
// work, and there are two who can:
//
//   Adreno      ir3 machine code and PM4 packets (compiler.cpp's ir3 half, render.cpp, compute.cpp, pm4.cpp)
//   processor   this file: a program of its own instructions, run here over 32 lanes at a time
//
// A stage compiled for the processor is a CompiledStage like any other: its instructions are the Kernel's `words`, so the
// caches, the pipelines and the linking carry it without knowing what is in it. A program says what it is by its first
// word (isProgram), and a command buffer of a processor's queue records jobs instead of packets (Recorder).
//
//   cpu/compile.cpp   NIR to a program (needs Mesa's NIR, nothing of ir3 or freedreno)
//   cpu/exec.cpp      the interpreter
//   cpu/texture.cpp   the formats in memory
//   cpu/sample.cpp    where texels are: sampling, loads and stores
//   cpu/render.cpp    vertices, triangles, tiles, depth, blending; clears and copies; dispatches
//   cpu/device.cpp    the Transport: memory, IOSurfaces, the thread the jobs run on, the worker threads
#pragma once

#include <cstddef>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/command.hpp"
#include "core/gpu.hpp"
#include "core/kernel.hpp"
#include "core/recorder.hpp"
#include "core/render.hpp"
#include "core/texture.hpp"

namespace arcturus::engine::cpu {

// --- a program -------------------------------------------------------------------------------------------------------------
// Values live in slots of one 32-bit word a lane. 8- and 16-bit values are zero-extended, a bool is 0 or ~0, a 64-bit value
// is two slots, low half first. Lanes 4q to 4q + 3 are a quad of a fragment stage: (0, 0), (1, 0), (0, 1), (1, 1).
constexpr uint32_t kLanes = 32;
constexpr uint32_t kQuads = kLanes / 4;
constexpr uint32_t kNoSlot = ~0u;
constexpr uint32_t kMagic = 0x55504341;   // "ACPU"
constexpr uint32_t kVersion = 2;

struct ProgramHeader {
    uint32_t magic, version;
    uint32_t words;           // the whole of it, this header included
    uint32_t slots;           // the register file: slots * kLanes words
    uint32_t mainAt;          // where the part run for every batch starts; from the header to there once a draw (what is the same for all of it)
    uint32_t constantAt;      // the module's constant data, in words from the start, and its bytes
    uint32_t constantBytes;
    uint32_t scratchBytes;    // private memory a lane
    uint32_t flags;           // kHas...
    uint32_t instructions;    // how many, for the record
};
constexpr uint32_t kHeaderWords = sizeof(ProgramHeader) / 4;
enum : uint32_t {
    kHasBarrier = 1,          // a threadgroup barrier: a group's batches take turns
    kHasKill = 2,             // a fragment may be discarded
    kHasStores = 4,           // writes memory other than its outputs
    kReadsTarget = 8,         // a framebuffer fetch
    kWritesDepth = 16,
    kWritesSampleMask = 32,
    kPerSample = 64,          // run once a sample
    kEarlyTests = 128,        // [[early_fragment_tests]]
};

// The operands of each instruction, a letter each: d a slot written, s a slot read, o a slot read or none, e a slot
// written or none, i a number, j a place to go on from (a word of the program). An instruction's first word is its Op in
// the low 16 bits and how many words it is, that one included, in the high ones.
#define ARCTURUS_CPU_OPS(X)                                                                                                     \
    /* moves */                                                                                                              \
    X(kConst, "di") X(kMov, "ds") X(kMerge, "ds") X(kSelect, "dsss")                                                          \
    /* floats */                                                                                                             \
    X(kFadd, "dss") X(kFsub, "dss") X(kFmul, "dss") X(kFdiv, "dss") X(kFfma, "dsss") X(kFneg, "ds") X(kFabs, "ds")             \
    X(kFsat, "ds") X(kFmin, "dss") X(kFmax, "dss") X(kFsqrt, "ds") X(kFrsq, "ds") X(kFrcp, "ds") X(kFfloor, "ds")             \
    X(kFceil, "ds") X(kFtrunc, "ds") X(kFround, "ds") X(kFfract, "ds") X(kFsign, "ds") X(kFexp2, "ds") X(kFlog2, "ds")       \
    X(kFsin, "ds") X(kFcos, "ds") X(kFlt, "dss") X(kFge, "dss") X(kFeq, "dss") X(kFneu, "dss")                                \
    /* integers */                                                                                                           \
    X(kIadd, "dss") X(kIsub, "dss") X(kImul, "dss") X(kIdiv, "dss") X(kIrem, "dss") X(kImod, "dss") X(kUdiv, "dss")           \
    X(kUmod, "dss") X(kIneg, "ds") X(kIabs, "ds") X(kImin, "dss") X(kImax, "dss") X(kUmin, "dss") X(kUmax, "dss")            \
    X(kIlt, "dss") X(kIge, "dss") X(kUlt, "dss") X(kUge, "dss") X(kIeq, "dss") X(kIne, "dss") X(kIand, "dss")                 \
    X(kIor, "dss") X(kIxor, "dss") X(kInot, "ds") X(kIshl, "dss") X(kIshr, "dss") X(kUshr, "dss") X(kImulHigh, "dss")         \
    X(kUmulHigh, "dss") X(kBitCount, "ds") X(kBitReverse, "ds") X(kUfindMsb, "ds") X(kIfindMsb, "ds") X(kFindLsb, "ds")      \
    /* with a number beside the slot */                                                                                      \
    X(kIaddI, "dsi") X(kIandI, "dsi") X(kIshlI, "dsi") X(kUshrI, "dsi") X(kIshrI, "dsi")                                      \
    /* conversions */                                                                                                        \
    X(kF2i, "ds") X(kF2u, "ds") X(kI2f, "ds") X(kU2f, "ds") X(kF2h, "ds") X(kH2f, "ds") X(kSext8, "ds") X(kSext16, "ds")     \
    /* the way through: a mask of the lanes still here, kept on a stack */                                                   \
    X(kIf, "sj") X(kElse, "j") X(kEndIf, "j") X(kLoop, "") X(kEndLoop, "j") X(kBreak, "") X(kContinue, "")                    \
    X(kBarrier, "") X(kKill, "") X(kKillIf, "s") X(kEnd, "")                                                                  \
    /* memory: buffer number, byte offset (a slot and a number added), the width in bytes */                                 \
    X(kLoadUboConst, "diii") X(kLoadUbo, "disii") X(kLoadSsbo, "disii") X(kStoreSsbo, "isiis")                               \
    X(kLoadShared, "dsii") X(kStoreShared, "siis") X(kLoadScratch, "dsii") X(kStoreScratch, "siis")                          \
    X(kLoadConstData, "dsii") X(kSsboSize, "di")                                                                             \
    /* atomics: the Atomic, then the buffer, offset, data and the value compared with */                                     \
    X(kSsboAtomic, "eiisiso") X(kSharedAtomic, "eisiso")                                                                     \
    /* what a stage is given and gives */                                                                                    \
    X(kSystem, "di") X(kAttribute, "di") X(kVarying, "dii") X(kVaryingAt, "diiss") X(kOutput, "is") X(kTarget, "dii")         \
    X(kDdx, "ds") X(kDdy, "ds")                                                                                              \
    /* across the lanes (a SIMD-group is the 32 of them) */                                                                  \
    X(kVoteAny, "ds") X(kVoteAll, "ds") X(kBallot, "ds") X(kElect, "d") X(kReadFirst, "ds") X(kShuffle, "dss")               \
    X(kReduce, "dsiii")                                                                                                      \
    /* of a quad's four: from the one 1 (across), 2 (down) or 3 (both) away; from the one said */                             \
    X(kQuadSwap, "dsi") X(kQuadRead, "dss")                                                                                  \
    /* textures: four results, texture, sampler, TexFlags, then x y z, layer, lod or bias, reference, ddx, ddy, offset, sample */ \
    X(kTex, "eeeeiiioooooooooooooooo") X(kTexSize, "eeeio") X(kTexLevels, "di") X(kTexSamples, "di") X(kTexLod, "eeiiiooo")       \
    X(kImageLoad, "eeeeioooo") X(kImageStore, "iooooooo") X(kImageSize, "eeei")

enum Op : uint16_t {
#define X(name, sig) name,
    ARCTURUS_CPU_OPS(X)
#undef X
    kOpCount
};
const char* opName(uint32_t op);
const char* opSignature(uint32_t op);

enum Atomic : uint32_t { kAtomicAdd, kAtomicImin, kAtomicUmin, kAtomicImax, kAtomicUmax, kAtomicAnd, kAtomicOr, kAtomicXor, kAtomicXchg, kAtomicCmpxchg, kAtomicFadd,
                         kAtomicFmin, kAtomicFmax };
// kReduce's kind and operation
enum Scan : uint32_t { kReduceAll, kScanInclusive, kScanExclusive };
enum ReduceOp : uint32_t { kRedIadd, kRedFadd, kRedImul, kRedFmul, kRedImin, kRedImax, kRedUmin, kRedUmax, kRedFmin, kRedFmax, kRedAnd, kRedOr, kRedXor };

enum TexFlags : uint32_t {
    kTexOpMask = 0xf,         // TexOp
    kTexDimShift = 4,         // KernelTextureDim, 3 bits
    kTexArray = 1 << 7,
    kTexShadow = 1 << 8,
    kTexComponentShift = 9,   // a gather's component, 2 bits
    kTexIntegerResult = 1 << 11,
};
enum TexOp : uint32_t { kTexSample, kTexBias, kTexLevel, kTexGrad, kTexFetch, kTexFetchMs, kTexGather };

// kSystem's values
enum System : uint32_t {
    kSysVertexId, kSysInstanceId, kSysBaseVertex, kSysFirstVertex, kSysBaseInstance, kSysDrawId,
    kSysFragX, kSysFragY, kSysFragZ, kSysFragW, kSysFrontFace, kSysSampleId, kSysSampleMaskIn, kSysPointX, kSysPointY, kSysPrimitiveId, kSysHelper,
    kSysBaryX, kSysBaryY, kSysBaryZ,
    kSysLocalX, kSysLocalY, kSysLocalZ, kSysLocalIndex, kSysGroupX, kSysGroupY, kSysGroupZ, kSysGroupsX, kSysGroupsY, kSysGroupsZ,
    kSysSizeX, kSysSizeY, kSysSizeZ, kSysSubgroupId, kSysNumSubgroups, kSysLane, kSysLayer,
    kSysLanes,   // how wide a SIMD-group is: kLanes here, and what a GPU has where the program goes on to one (vulkan/)
    kSystemCount
};
// kVarying's way of interpolating
enum Interpolation : uint32_t { kPerspective, kLinear, kFlat };

// a stage's outputs, by kOutput's number: a vertex stage's position, point size, clip distances and then its varyings (4
// a location), a fragment stage's colours (4 each), the second source, depth, stencil reference and sample mask
constexpr uint32_t kOutPosition = 0, kOutPointSize = 4, kOutLayer = 5, kOutViewport = 6, kOutClip = 8, kOutVaryings = 16, kMaxVaryings = 32;
constexpr uint32_t kOutColors = 0, kOutDualSource = 32, kOutDepth = 36, kOutStencil = 37, kOutSampleMask = 38;
constexpr uint32_t kMaxOutputs = kOutVaryings + 4 * kMaxVaryings, kMaxFragmentOutputs = 40;

// whether K's words are a program of this kind (and not a GPU's machine code)
bool isProgram(const Kernel& k);
inline const ProgramHeader& headerOf(const uint32_t* words) { return *reinterpret_cast<const ProgramHeader*>(words); }
// every slot, jump and length of it inside its bounds: what the interpreter then takes as read. A program read back from a
// file is held to it before it is believed.
bool verify(const uint32_t* words, size_t count, std::string* why);
// what a verified program may be run as, a bit each: it reads and writes nothing but what a batch of that kind has
enum : uint32_t { kRunsAsKernel = 1, kRunsAsVertex = 2, kRunsAsFragment = 4 };
uint32_t runsAs(const uint32_t* words);
std::string listing(const uint32_t* words, size_t count);

// --- running one --------------------------------------------------------------------------------------------------------------

struct BufferView {
    uint8_t* data = nullptr;
    uint64_t bytes = 0;
};

// the formats that are read by a short way of their own, and the one in two planes
enum class Plain : uint8_t { kNone, kRgba, kBgra, kRed, kAlpha, kHalves, kPlanes };
// a texture as the processor reads it: taken off the Texture when the work is recorded
struct TextureView {
    uint8_t* data = nullptr;      // nullptr: nothing bound (reads zero, stores go nowhere)
    PixelFormat format = PixelFormat::kRGBA8Unorm;
    TextureType type = TextureType::k2D;
    uint32_t bytesPerPixel = 4, width = 1, height = 1, depth = 1, levels = 1, samples = 1;
    uint32_t blockW = 1, blockH = 1;
    uint64_t sliceBytes = 0;
    uint8_t swizzle[4] = {2, 3, 4, 5};
    TextureLevel level[16] = {};
    const uint8_t* chroma = nullptr;   // a two-plane format's second plane
    uint32_t chromaPitch = 0;
    // of the format (describe())
    Plain plain = Plain::kRgba;
    bool integer = false, alpha = true;
};
void describe(TextureView* v);
// the two of a texture in planes, each a texture: its brightness, and its colour at half the size
void planesOf(const TextureView& t, TextureView two[2]);
TextureView viewOf(const Texture& t);
// ...of mip level LEVEL alone
TextureView levelViewOf(const Texture& t, uint32_t level);

struct Environment {
    BufferView ubos[32], ssbos[32];
    TextureView textures[kMaxTextureSlots];
    SamplerDesc samplers[kMaxTextureSlots];
    uint32_t threadgroupBases[8 + 2 * 16] = {};
};

// a triangle's varyings for the quads of a batch, each kMaxVaryings * 4 as the vertex stage left them
struct VaryingSource {
    const float *at0, *at1, *at2;
    const float* flat;   // the provoking vertex's
};

struct alignas(64) Batch {
    const uint32_t* words = nullptr;
    uint32_t* slots = nullptr;         // headerOf(words).slots * kLanes
    const Environment* env = nullptr;
    uint8_t* shared = nullptr;         // a group's memory
    uint32_t sharedBytes = 0;
    uint8_t* scratch = nullptr;        // scratchBytes a lane
    uint32_t active = 0;               // the lanes it starts with
    uint32_t covered = ~0u;            // of them, those that may write memory (a fragment's helpers may not)
    uint32_t killed = 0;               // discarded so far
    const uint32_t (*system)[kLanes] = nullptr;       // kSystemCount of them
    const uint32_t (*attributes)[kLanes] = nullptr;   // 31 * 4
    uint32_t (*outputs)[kLanes] = nullptr;            // kMaxOutputs (a vertex stage's) or kMaxFragmentOutputs
    VaryingSource quads[kQuads] = {};
    const float* bary1 = nullptr;      // at each lane, perspective-correct and then linear in the window
    const float* bary2 = nullptr;
    const float* line1 = nullptr;
    const float* line2 = nullptr;
    const float* baryDx[4] = {};       // what each of the four gains a pixel right and a pixel down (kVaryingAt)
    const float* baryDy[4] = {};
    const uint32_t (*targets)[kLanes] = nullptr;      // what the colour attachments hold (kTarget): 8 * 4
    bool one = false;                  // every quad is of one triangle: quads[0] speaks for all of them
    // where it is
    uint32_t pc = 0, mask = 0, depth = 0, turns = 0;
    struct Frame {
        uint32_t other, joined, kind;
    } frames[64];
};
// the part that is the same for a whole draw, into the slots of one thread's register file
void runPreamble(Batch& b);
void start(Batch& b);
// on from where it is: true at a barrier (call it again), false at the end. There is one of it in C++ (exec.cpp) and one in
// Rust (rust/src/exec.rs), and they answer the same bits; what a texture is asked for is C++'s in both
bool runCpp(Batch& b);
#ifdef ARCTURUS_ENGINE_RUST
bool runRust(Batch& b);
#endif
bool run(Batch& b);
// the instruction at PC, one of a texture or an image, for the lanes of MASK: false for any other
bool texture(Batch& b, const uint32_t* pc, uint32_t mask);

// --- textures (cpu/texture.cpp, cpu/sample.cpp) ------------------------------------------------------------------------------------------

// 32 texels at DATA + OFFSET[i] in FORMAT, into four arrays of float or integer bits; lanes outside MASK are left alone
void decodeTexels(PixelFormat format, const uint8_t* data, const uint64_t* offsets, uint32_t mask, uint32_t out[4][kLanes]);
void encodeTexels(PixelFormat format, uint8_t* data, const uint64_t* offsets, uint32_t mask, const uint32_t in[4][kLanes], uint32_t channels = 0xf);
// whether the processor reads and writes FORMAT at all
bool formatServed(PixelFormat format);
// what a format holds a colour to before it is blended and written: nothing (floats), 0 to 1, -1 to 1, or whole numbers
enum class ColorRange : uint8_t { kFloat, kUnorm, kSnorm, kInteger };
ColorRange rangeOf(PixelFormat format);
// kTex and the others, from their operands
struct TexCall {
    uint32_t flags;
    const uint32_t *x, *y, *z, *layer, *lod, *reference, *dx[3], *dy[3], *offset[3], *sample;
};
void sample(const TextureView& t, const SamplerDesc& s, const TexCall& c, uint32_t mask, uint32_t out[4][kLanes]);
void sampleLod(const TextureView& t, const SamplerDesc& s, const uint32_t* const at[3], uint32_t dim, uint32_t mask, uint32_t out[2][kLanes]);
void imageLoad(const TextureView& t, const uint32_t* x, const uint32_t* y, const uint32_t* z, const uint32_t* sample, uint32_t mask, uint32_t out[4][kLanes]);
void imageStore(const TextureView& t, const uint32_t* x, const uint32_t* y, const uint32_t* z, uint32_t mask, const uint32_t in[4][kLanes]);
// the four formats of four 8-bit channels a screen is made of: 1 RGBA, 2 BGRA, and 4 beside it with the sRGB curve; 0 for any other
uint32_t bytesOf(PixelFormat format);
void loadHalves(const uint8_t* at, uint64_t pitch, uint32_t out[4][kLanes]);
void storeHalves(uint8_t* at, uint64_t pitch, const uint32_t in[4][kLanes]);
// a block-compressed level into RGBA8 texels (ETC2, EAC and ASTC, which the processor keeps decoded): false for a format it has no decoder for
bool decodeBlocks(PixelFormat format, const uint8_t* blocks, uint64_t bytesPerRow, uint32_t width, uint32_t height, uint8_t* rgba, uint64_t rgbaPitch);

// --- the device (cpu/device.cpp) --------------------------------------------------------------------------------------------

// a Transport with no GPU behind it: memory of this process, its address the "GPU address"; jobs run one after another, in
// the order they were given, on a thread of its own
std::unique_ptr<Transport> openProcessor();
// FN(i, worker) for i below COUNT, on the worker threads and this one, done when it returns; worker is below workers()
void parallel(uint32_t count, const std::function<void(uint32_t, uint32_t)>& fn);
uint32_t workers();

// --- keeping the phone cool (cpu/device.cpp) -------------------------------------------------------------------------------------
// The threads that draw are given back one at a time while the phone is hot, and taken again one at a time once it has cooled:
// the kernel's thermometer (hw.thermal, bsd/dev/board/power/thermal.c) is looked at once a second while there is work. It is only read.
struct Heat {
    bool known = false;                                  // a reading, and the three marks beside it
    int32_t hottest = 0, trip = 0, clear = 0, critical = 0;   // tenths of a degree
    int32_t step = 0, most = 0;                          // how far the kernel holds the cores back, of how far it can (0: it does not)
};
// how many threads may draw after a look that found H, of MOST, with NOW drawing until it
uint32_t threadsFor(const Heat& h, uint32_t now, uint32_t most);
// READ in place of the kernel's thermometer, looked at for every job (a test); nullptr: the kernel's again
void setThermometer(bool (*read)(Heat*));
uint32_t threadsNow();
// How many threads draw on a phone of CORES cores when nobody says: half. The other half are small ones, which add little to
// a picture and take as much from the battery: on the POCO X5 Pro three threads drew about as fast as seven.
constexpr uint32_t usualThreads(uint32_t cores) { return cores < 2 ? 1 : (cores + 1) / 2; }
// no more threads than MOST from now on, whatever the heat says; 0: usualThreads() on a phone, one a core anywhere else
void setMostThreads(uint32_t most);
namespace load {   // what was done since somebody asked
extern std::atomic<uint32_t> jobs;
extern std::atomic<uint64_t> us;
extern std::atomic<bool> byProgram;      // whether a pass's time is counted by the program that took it, too
void took(const char* program, uint64_t ns, uint64_t pixels);
std::string programs(uint32_t most);     // the MOST that took longest, a line each, and forgotten
}

// Whether a program that draws the screen may start on the processor once more. Every start is written down in DIR (a file of
// NAME's); kStartsMost within kStartsWithin seconds is a program that dies each time, and from then on the answer is no, for
// as long as BOOT (the kernel's name for this boot) is the same. NOW is in seconds and never goes back within a boot.
constexpr uint32_t kStartsMost = 4, kStartsWithin = 180;
bool startAllowed(const char* dir, const char* name, const char* boot, uint64_t now);

// The short ways (a colour laid over a tile, a block of pixels read and written as rows) leave the very bytes the long way
// leaves. SET false: the long way alone, for a test that holds the one to the other, or a picture nobody can explain
// (ARCTURUS_ENGINE_SHORT=0 from outside).
void setShortWays(bool on);
bool shortWays();

// --- recording (cpu/render.cpp) ---------------------------------------------------------------------------------------------

// what a command buffer of the processor's queue has recorded, in order
class Recorder final : public engine::Recorder {
public:
    Recorder();
    ~Recorder() override;
    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;

    bool draw(const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vs, const Bindings& fs, bool* opened, std::string* why) override;
    bool clear(const RenderPass& pass, std::string* why) override;
    bool dispatch(const Kernel& k, const uint32_t* groups, const Buffer* args, uint64_t argsOffset, const uint32_t local[3], const Bindings& bindings, std::string* why) override;
    bool blit(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear,
              uint32_t rotation, std::string* why) override;
    void copy(const Buffer& from, uint64_t fromOffset, const Buffer& to, uint64_t toOffset, uint64_t length) override;
    bool copyRows(const render::RowsCopy& c, const Texture& t, bool intoTexture, std::vector<render::Rows> rows, std::string* why) override;
    void fill(const Buffer& b, uint64_t offset, uint64_t length, uint8_t value) override;
    // the open pass ended: what comes next is another one
    void endPass();
    // (the pass ended, if any of its draws stores)
    void barrier() override;
    void append(engine::Recorder& other) override;
    bool empty() const;
    // (on this thread and the workers)
    void run() override;

    struct State;

private:
    std::unique_ptr<State> s_;
};

}  // namespace arcturus::engine::cpu

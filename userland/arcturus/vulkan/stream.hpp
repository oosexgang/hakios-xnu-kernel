// What the engine sends to whoever has the phone's Vulkan driver: a stream of records, made by recorder.cpp and carried out
// by player.cpp, in this process or in another.
//
// SPDX-License-Identifier: MIT
//
// The stream speaks Metal: formats, blend factors, compare functions and the rest are Metal's numbers, and only the player
// knows Vulkan's. A record is a Record, its fields, and what follows them; all of them are multiples of 8 bytes. Things are
// named by numbers the sender chose, each made once and good until it is let go. Memory is named by the number the player
// gave it (Link::allocate); memory 0 is the player's own process, at the address in the offset, for pixels only, and only where
// that is the sender's process too.
//
// Who plays a stream may not trust who made it: the player checks each length, name and place before it uses one. What it
// cannot check is a shader, which it hands to the driver as it is: whoever plays for several processes has a device for each.
// (Where a stream comes out of memory the other side can still write, whoever takes it from there has to copy it first.)
#pragma once

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

namespace arcturus::engine::vulkan {

enum class Op : uint32_t {
    kShader = 1, kPipeline, kKernel, kImage, kView, kSampler, kLetGo,          // things
    kUpload, kDownload, kPass, kEndPass, kDraw, kDispatch, kCopy, kFill, kBlit,   // work
};
struct Record {
    Op op;
    uint32_t bytes;   // of the record, this included
};

struct Place {
    uint32_t memory = 0, unused = 0;
    uint64_t offset = 0;
};

// --- things ----------------------------------------------------------------------------------------------------------------

// (of the things only images go before the device does: what there is of the others is what the programs have)
struct LetGo {
    uint32_t image, unused;
};

// (then its SPIR-V)
struct ShaderRecord {
    uint32_t id, stage;       // ShaderStage
    uint32_t uses[14];        // ShaderUses
    uint32_t words, unused;
};

struct AttributeRecord {
    uint32_t format, offset, buffer;   // MTLVertexFormat; 0: not read
};
struct LayoutRecord {
    uint32_t stride, step, rate;       // MTLVertexStepFunction
};
struct BlendRecord {
    uint32_t enabled, rgbOp, alphaOp, srcRgb, dstRgb, srcAlpha, dstAlpha, writeMask;
};
struct StencilRecord {
    uint32_t compare, stencilFail, depthFail, pass, readMask, writeMask;
};
// Everything of a draw that a Vulkan pipeline has inside it. Compared as bytes, so there is no padding
struct PipelineState {
    uint32_t vertex = 0, fragment = 0;        // shaders
    uint32_t primitive = 3;                   // MTLPrimitiveType
    uint32_t cull = 0, winding = 0, outlined = 0, depthClamp = 0, rasterizes = 1;
    uint32_t depthCompare = 7, depthWrite = 0, stencilTest = 0, biased = 0;
    StencilRecord front{}, back{};
    uint32_t samples = 1, alphaToCoverage = 0, alphaToOne = 0, unused = 0;
    BlendRecord blend[8] = {};
    AttributeRecord attributes[31] = {};
    LayoutRecord layouts[31] = {};
};
static_assert(std::has_unique_object_representations_v<PipelineState> && sizeof(PipelineState) % 8 == 0);
struct PipelineRecord {
    uint32_t id, unused;
    PipelineState state;
};
struct KernelRecord {
    uint32_t id, shader, local[3], unused;
};

enum ImageUsage : uint32_t { kUsedSampled = 1, kUsedStorage = 2, kUsedTarget = 4, kUsedInput = 8, kUsedAnew = 16 };   // ANEW: seen in other formats too
// (an ID there is already: that image, made again to be of use for more, with what it held and its views)
struct ImageRecord {
    uint32_t id, type, format;                 // MTLTextureType, MTLPixelFormat
    uint32_t width, height, depth;             // DEPTH of a 3D one
    uint32_t levels, layers, samples, usage;   // ImageUsage
};
// (let go with its image)
struct ViewRecord {
    uint32_t id, image, type, format;
    uint8_t swizzle[4];                        // MTLTextureSwizzle
    uint32_t level, levels, layer, layers, usage;
};
struct SamplerRecord {
    uint32_t id, minFilter, magFilter, mipFilter, sAddress, tAddress, rAddress, texels;
    float lodMin, lodMax;
    uint32_t anisotropy, compare, border, unused;
};

// --- work --------------------------------------------------------------------------------------------------------------------

struct Rect {
    uint32_t x, y, width, height;
};
// a box of an image and the rows of its texels in memory
struct RowsRecord {
    uint32_t image, plane;                     // PLANE 1: the stencil's
    uint32_t level, layer, layers, z, depth, unused;
    Rect at;
    Place memory;
    uint64_t rowBytes, imageBytes;
};

enum class Load : uint32_t { kDontCare = 0, kLoad = 1, kClear = 2 };
struct AttachmentRecord {
    uint32_t view, resolve;                    // 0: none
    Load load;
    uint32_t store;                            // 0: what is drawn is of no use afterwards
    double clear[4];
};
struct PassRecord {
    uint32_t width, height, samples, inputs;   // INPUTS: a bit for each colour some draw reads back
    AttachmentRecord color[8];
    AttachmentRecord depth;                    // clear[0]: the depth's, clear[1]: the stencil's
    Load stencilLoad;
    uint32_t stencilStore, hasStencil, unused;
};

enum class Bound : uint32_t { kUniform, kStorage, kTexture, kImage, kSampler, kInput };
// Something bound for a stage; SET counts from the pipeline's first. With OBJECT 0 a texture is one of zeros, in the shape
// OFFSET says (dim | array << 8 | element << 16), and a buffer is one of zeros too
struct BoundRecord {
    Bound kind;
    uint16_t set, binding;
    uint32_t object, unused;                   // a view, a sampler, or the buffer's memory
    uint64_t offset, range;
};
struct VertexBufferRecord {
    uint32_t slot, unused;
    Place at;
};
// (then its BoundRecords, its VertexBufferRecords and the words of its push constants)
struct DrawRecord {
    uint32_t pipeline, bounds, vertexBuffers, indexed;     // INDEXED 0, or an index's 2 or 4 bytes
    uint32_t count, instances, first, baseInstance;
    int32_t baseVertex;
    uint32_t indirect;                                     // the counts are at ARGUMENTS
    Place indices, arguments, counter;                     // COUNTER: the samples that passed are added there (COUNTING)
    uint32_t counting, resets;                             // RESETS: from 0
    float viewport[6];                                     // MTLViewport
    Rect scissor;
    float blendColor[4], bias[3];
    uint32_t frontReference, backReference, pushes;
};
// (then its BoundRecords and the words of its push constants)
struct DispatchRecord {
    uint32_t pipeline, bounds, groups[3], indirect, pushes, unused;
    Place arguments;
};
struct CopyRecord {
    Place from, to;
    uint64_t bytes;
};
struct FillRecord {
    Place at;
    uint64_t bytes;
    uint32_t value, unused;                                // (a byte)
};
struct BlitRecord {
    uint32_t from, to, fromLevel, toLevel, fromLayer, toLayer, fromZ, toZ;
    Rect source, target;
    uint32_t linear, turn;                     // TURN: 1 to 3 quarters to the right, 4 mirrored across, 5 mirrored down
};

// --- making one ---------------------------------------------------------------------------------------------------------------

class Stream {
public:
    // a record of T and room for EXTRA bytes after it; the place of T in the stream, good until the next one
    template <typename T>
    T* add(Op op, const T& fields, const void* extra = nullptr, size_t extraBytes = 0) {
        static_assert(std::is_trivially_copyable_v<T> && sizeof(T) % 8 == 0 && alignof(T) <= 8);
        const size_t bytes = sizeof(Record) + sizeof(T) + (extraBytes + 7) / 8 * 8, at = words_.size();
        words_.resize(at + bytes / 8);
        new (&words_[at]) Record{op, uint32_t(bytes)};
        T* t = new (&words_[at + 1]) T(fields);
        if (extraBytes != 0) memcpy(t + 1, extra, extraBytes);
        return t;
    }
    // room for EXTRA bytes, to be written before the next record
    template <typename T>
    T* addWith(Op op, const T& fields, size_t extraBytes) {
        const size_t at = words_.size();
        add(op, fields);
        words_.resize(words_.size() + (extraBytes + 7) / 8);
        reinterpret_cast<Record*>(&words_[at])->bytes = uint32_t((words_.size() - at) * 8);
        return this->at<T>(at);
    }
    void add(Op op) {
        words_.push_back(0);
        new (&words_.back()) Record{op, sizeof(Record)};
    }
    // COUNT words of 64 bits from somewhere else, which need not be a stream
    void take(const void* words, size_t count) {
        words_.resize(count);
        if (count != 0) memcpy(words_.data(), words, 8 * count);
    }
    void append(const Stream& o) { words_.insert(words_.end(), o.words_.begin(), o.words_.end()); }
    size_t size() const { return words_.size(); }
    // the fields of the record that starts at word AT
    template <typename T>
    T* at(size_t at) { return reinterpret_cast<T*>(&words_[at + 1]); }
    const std::vector<uint64_t>& words() const { return words_; }
    void clear() { words_.clear(); }

private:
    std::vector<uint64_t> words_;
};

// --- who has the driver ---------------------------------------------------------------------------------------------------------

struct Caps {
    uint32_t has = 0;                  // ShaderNeeds the device can do, and:
    uint32_t shaders = 0;              // DeviceHas
    uint32_t uniformAlign = 256, storageAlign = 256;
    uint32_t samples = 1;              // a bit for each number of samples
    uint32_t features = 0;             // CapsFeature
    uint32_t threads = 128, side[3] = {128, 128, 64};   // of a threadgroup
    uint32_t sharedBytes = 16384;
    uint32_t lanes = 32;               // of a kernel's SIMD-group
};
enum CapsFeature : uint32_t { kDepthClamp = 1, kOutlines = 2, kPreciseCounts = 4, kInstanceRates = 8, kAnisotropy = 16, kAlphaToOne = 32, kDepthBiasClamp = 64,
                              kStoresBgra = 128 };   // (a shader writes BGRA8 as such; else as RGBA8, shader.hpp: kTurned)

class Link {
public:
    virtual ~Link() = default;
    virtual const Caps& caps() const = 0;
    virtual const char* device() const = 0;
    // whether a Place of memory 0 means something to whoever plays: his process is this one
    virtual bool sharesAddresses() const = 0;
    // memory both sides see, zeros, and its number; nullptr when there is none
    virtual void* allocate(uint64_t bytes, uint32_t* memory) = 0;
    virtual void release(uint32_t memory) = 0;
    // the streams carried out one after another, and done when this returns. False with *WHY: some of it was not
    virtual bool play(const std::vector<const Stream*>& streams, std::string* why) = 0;
    // Whoever shows the IOSurfaces of these IDs, or locks them, waits until drawn(NUMBER), numbers going up; false: nobody is told
    virtual bool drawing(const std::vector<uint32_t>& surfaces, uint32_t number) { return (void)surfaces, (void)number, false; }
    virtual void drawn(uint32_t number) { (void)number; }
};

// The driver in this process: GET is its vkGetInstanceProcAddr (nullptr: that of the system's Vulkan library). nullptr with
// *WHY when there is no driver, or none that does what the engine cannot do without. FOREIGN: the streams are another process's
std::unique_ptr<Link> openDriver(void* get, bool foreign, std::string* why);

}  // namespace arcturus::engine::vulkan

// A draw's packets, written from numbers alone: the state its program and pass decide, the state of its own, the draw.
// Whether the draw may be, and which buffers and textures the numbers come from, is render.cpp's. In C++ (draw_packets.cpp)
// and, with RUST=1, in Rust (rust/src/draw_packets.rs), which is then what it is.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

#include "adreno/pm4.hpp"
#include "core/render.hpp"

namespace arcturus::engine::draw_packets {

// COUNT of them at AT
template <typename T>
struct Span {
    const T* at = nullptr;
    size_t count = 0;
};

// The parts of a draw, in the order they are written. Up to kFsOutputs, but for the kConstants, a draw's program and pass
// alone decide them: the numbers of render::kStatics* where there is one.
enum Block : uint32_t {
    kDepth = 1,
    kColours = 2,
    kSamples = 4,
    kRenderControl = 8,
    kLrz = 16,
    kConfig = 32,
    kVsCode = 64,
    kVaryings = 128,
    kFsInputs = 256,
    kFsOutputs = 512,
    kFsCode = 1 << 10,
    kVsConstants = 1 << 11,   // (the ranges pushed out of its buffers, the descriptors of its constant buffers)
    kFsConstants = 1 << 12,
    kBuffers = 1 << 13,   // (the table of the buffers both stages store into)
    kFsTextures = 1 << 14,
    kVsTextures = 1 << 15,
    kFetch = 1 << 16,
    kRaster = 1 << 17,
    kViewport = 1 << 18,
    kBlending = 1 << 19,
};
// Those the program and the pass decide alone, so that many draws can share them: only these may be written apart. The
// rest reads the draw's table or its own numbers.
constexpr uint32_t kShareable = 2 * kFsCode - 1;

// Where in the draw's table its descriptors are: the buffers' in kTableVsAt's part, the textures' and samplers' in
// kTableFsAt's, and past them the constants the command processor copies there
constexpr uint32_t kIbosAt = render::kTableVsAt;
constexpr uint32_t kFsTexturesAt = render::kTableFsAt;   // kMaxDrawTextureSlots * 64 = 1024 bytes, 64-aligned
constexpr uint32_t kFsSamplersAt = kFsTexturesAt + kMaxDrawTextureSlots * 64;   // kMaxDrawTextureSlots * 16 = 256 bytes
constexpr uint32_t kVsTexturesAt = kFsSamplersAt + kMaxDrawTextureSlots * 16;
constexpr uint32_t kVsSamplersAt = kVsTexturesAt + kMaxDrawTextureSlots * 64;
constexpr uint32_t kCopiesAt = kVsSamplersAt + kMaxDrawTextureSlots * 16;

// UNITS vec4 of constants for vec4 TO on: WORDS where there are any, else what is in memory at FROM -- copied to COPY_AT of
// the draw's table first where that is not 0, FROM not being a multiple of 16
struct Range {
    uint64_t from = 0;
    Span<uint32_t> words;
    uint32_t to = 0, units = 0, copyAt = 0, pad = 0;
};

// What of a stage both kinds have. FULL and HALF are how many registers it takes, SAMPLERS ir3's num_samp, BUFFERS those it
// stores into; TEXTURES and TEXTURE_SAMPLERS how many descriptors of each the table has.
struct Shader {
    enum Is : uint32_t { kMerged = 1, kEarlyPreamble = 2, kDoubled = 4, kWholeQuads = 8, kLods = 16 };
    uint64_t code = 0, privateAt = 0;
    Span<uint32_t> immediates;
    Span<Range> ranges;
    Span<uint32_t> ubos;
    uint32_t privatePerFiber = 0, privatePerSp = 0, privatePerWave = 0;
    uint32_t instructions = 0, constants = 0, samplers = 0, buffers = 0;
    uint32_t full = 0, half = 0, branches = 0, is = 0;
    uint32_t immediatesAt = 0, textures = 0, textureSamplers = 0;
};

// What a fragment stage reads and writes: registers, a6xx::kRegidNone for none. COLOURS is a slot's, HALF a bit for each
// in a half register; VARYINGS the locations it reads.
struct Fragment {
    enum Is : uint32_t { kPerSample = 1, kTestedEarly = 2, kDiscards = 4, kQuadsEnd = 8 };
    uint32_t ij[kIjCount] = {};
    uint32_t face = 0, sample = 0, sampleMask = 0, coordinate = 0, coordinateMask = 0, varyings = 0, depth = 0;
    uint32_t colours[kMaxColorOutputs] = {};
    uint32_t half = 0, is = 0, prefetches = 0;
    SamplerPrefetch prefetch[kMaxSamplerPrefetch] = {};
};

// The vertex fetch: decode entry n for [[attribute(n)]], fetch entry b for [[buffer(b)]], USED a bit for each of those
struct VertexFetch {
    uint32_t count = 0;            // VFD_CONTROL_0.FETCH_CNT = DECODE_CNT (turnip writes both as the attribute count)
    uint32_t decode[kMaxVertexAttributes] = {};
    uint32_t stepRate[kMaxVertexAttributes] = {};
    uint32_t dest[kMaxVertexAttributes] = {};
    uint32_t usedMask = 0;
    uint32_t pad = 0;
    uint64_t base[kMaxVertexBuffers] = {};
    uint32_t size[kMaxVertexBuffers] = {};
    uint32_t stride[kMaxVertexBuffers] = {};
};

// A colour attachment's registers: RB_MRT[i]'s six, SP_FS_MRT_REG[i], the flag buffer's three (0 for a linear one)
struct Colour {
    uint32_t info = 0, pitch = 0, layer = 0, lo = 0, hi = 0, bin = 0, shader = 0, flagLo = 0, flagHi = 0, flagPitch = 0;
};
// The depth attachment, in bytes, and its S8 plane apart (STENCIL_AT 0: none)
struct Depth {
    uint64_t at = 0, stencilAt = 0;
    uint32_t pitch = 0, layer = 0, bin = 0, stencilPitch = 0, stencilLayer = 0, stencilBin = 0;
};
// RB_MRT_CONTROL and RB_MRT_BLEND_CONTROL of a target
struct Blend {
    uint32_t control = 0, factors = 0;
};

struct Draw {
    enum Is : uint32_t {
        kHasDepth = 1,   // (the pass has a depth attachment)
        kDepthTest = 2,
        kDepthWrite = 4,
        kDepthClamp = 8,
        kStencil = 16,
        kBias = 32,
        kOutlined = 64,
        kDiscarded = 128,   // (nothing is rasterized)
        kDual = 256,
        kToCoverage = 512,
        kToOne = 1024,
        kByVisibility = 2048,   // (USE_VISIBILITY)
        kNoCacheLines = 4096,   // (RB_RENDER_CNTL 0)
        kCountFromZero = 8192,   // (the visibility result zeroed first)
    };
    // what a draw that reads its target waits for: nothing, in a tile, in a tile with a wait before it, in memory
    enum Barrier : uint32_t { kNoBarrier = 0, kTile = 1, kTileHeavy = 2, kMemory = 3 };
    // GRAS_SC_CNTL's order of primitives over each other
    enum Order : uint32_t { kNoOrder = 0, kOrderInTile = 1, kOrderInMemory = 2 };

    uint32_t blocks = 0, apart = 0;   // of Block: which are written, and which of those apart (of kShareable)
    uint64_t table = 0;
    Shader vs, fs;
    const Fragment* fragment = nullptr;
    const VertexFetch* fetch = nullptr;
    const Linkage* link = nullptr;   // (read by kVaryings, kFsInputs and kFsOutputs alone)
    const Depth* depth = nullptr;            // (by kDepth)
    Span<Colour> colours;                    // (by kColours and kRenderControl)
    Span<Blend> blends;                      // (by kBlending: TARGETS of them)
    // the indices, the words of an indirect draw, the word the samples are counted into: 0 for none
    uint64_t indices = 0, arguments = 0, counted = 0;
    Viewport viewport{};
    Scissor scissor{};
    uint32_t width = 0, height = 0;
    float blendColour[4] = {};
    float biasSlope = 0, bias = 0, biasClamp = 0;
    uint32_t is = 0, barrier = 0, order = 0;
    uint32_t samples = 1, targets = 0, outputs = 0, srgb = 0;
    uint32_t written = 0, blended = 0;   // a bit for each target: its register goes to the RB, it is blended
    uint32_t ibos = 0;
    uint32_t cull = 0, winding = 0;   // MTLCullMode, MTLWinding
    uint32_t vertexId = 0, instanceId = 0;   // the vertex stage's registers of them
    int32_t params = -1;                     // the vec4 it reads its base vertex and instance from, -1 for none
    uint32_t primitive = 0;                  // pc_di_primtype
    uint32_t count = 0, instances = 0, start = 0, baseInstance = 0;   // (START: the base vertex of an indexed draw)
    uint32_t indexSize = 0, maxIndices = 0;
    uint32_t compare = 0;   // MTLCompareFunction, as a StencilFace's
    StencilFace front, back;
    uint32_t frontReference = 0, backReference = 0;
};

// The most words a draw's own packets can be: the registers and loads there are, and what of its constants it has in it
inline size_t mostOf(const Draw& d) {
    size_t words = 1024;
    for (const Shader* s : {&d.vs, &d.fs}) {
        words += s->immediates.count + s->ubos.count;
        for (size_t i = 0; i < s->ranges.count; i++) words += 16 + s->ranges.at[i].words.count;
    }
    return words;
}

// D's packets at STREAM's end, the blocks named in D.apart at APART's instead (null where D names none)
void writeCpp(pm4::Stream& stream, pm4::Stream* apart, const Draw& d);
#ifdef ARCTURUS_ENGINE_RUST
void writeRust(pm4::Stream& stream, pm4::Stream* apart, const Draw& d);
inline void write(pm4::Stream& stream, pm4::Stream* apart, const Draw& d) { writeRust(stream, apart, d); }
#else
inline void write(pm4::Stream& stream, pm4::Stream* apart, const Draw& d) { writeCpp(stream, apart, d); }
#endif

}  // namespace arcturus::engine::draw_packets

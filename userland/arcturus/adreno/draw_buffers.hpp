// What a draw takes out of the buffers bound for it, as numbers: the constants of both stages, the fetch of its vertices, the
// descriptors of its constant and device buffers; and a dispatch the same of its one stage. In C++ (draw_buffers.cpp) and, with RUST=1,
// in Rust (rust/src/draw_buffers.rs), which is then what it is. Either says why a draw may not be as a number and what the number is
// about; words() has the sentence.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <string>

#include "adreno/draw_packets.hpp"

namespace arcturus::engine::draw_buffers {

using draw_packets::VertexFetch;
using shader_packets::Range, shader_packets::Span;

// A buffer as it is bound: its GPU address, 0 where nothing is, the OFFSET it is bound at, its LENGTH, and its memory as this
// processor has it, null where it has not: MAPPED bytes, whole pages, so more than its length may be
struct Bound {
    uint64_t at = 0, offset = 0, length = 0;
    const uint8_t* bytes = nullptr;
    uint64_t mapped = 0;
};

// A stage's constants: the RANGES ir3 made of its constant buffers, CONSTANTS vec4 of room, UBOS buffers read through
// descriptors, STORED device buffers. DATA_UBO - 1 is the one that is a table of the program's own, DATA_BYTES at DATA_AT of
// WORDS, which are at PROGRAM (0: it has none); BASES_UBO - 1 is a kernel's that holds BASES, where its threadgroup memory lies
struct Stage {
    Span<Bound> bound;   // (kMaxVertexBuffers at most)
    Span<KernelUboRange> ranges;
    Span<uint32_t> words;
    uint64_t program = 0;
    uint32_t constants = 0, ubos = 0, stored = 0;
    uint32_t dataUbo = 0, dataAt = 0, dataBytes = 0;
    Span<uint32_t> bases;
    uint32_t basesUbo = 0, pad = 0;
};

// The vertices it fetches: COUNT from FIRST, INSTANCES from FIRST_INSTANCE. An indexed draw's are named in its indices, an
// indirect one's counts in a buffer: what is not known here the GPU bounds
struct Vertices {
    enum Is : uint32_t { kIndexed = 1, kIndirect = 2 };
    Span<Bound> bound;
    Span<StageInput> inputs;
    const VertexDescriptor* how = nullptr;
    uint32_t first = 0, count = 0, firstInstance = 0, instances = 0, is = 0, pad = 0;
};

struct Draw {
    Stage vs, fs;
    Vertices vertices;
    uint32_t fsStoredFrom = 0;              // the fragment stage's device buffer n is n past this in the table of both
    uint32_t copiesAt = 0, copiesEnd = 0;   // the room in the draw's table for constants the command processor copies there
    uint32_t pad = 0;
};

// A kernel's, and the device buffers it stores into: those UNDECLARED (a bit each) are counted by ir3 for a higher one's sake, and one
// left unbound is the 4 bytes at HOLE. DECLARED: a text kernel's own, each with the bytes its descriptor covers
struct Dispatch {
    Stage kernel;
    Span<KernelBuf> declared;
    uint64_t hole = 0;
    uint32_t undeclared = 0, pad = 0;
};

// The words the Ranges of both stages may name, which the caller has beside a Taken
constexpr uint32_t kWords = 4 * a6xx::kMaxConstPipeline;
struct Taken {
    Range ranges[2][kMaxUboRanges];                 // the vertex stage's, the fragment stage's
    uint32_t ubos[2][2 * kMaxVertexBuffers];        // two words a descriptor
    uint32_t rangeCount[2], uboWords[2];
    uint32_t stored, pad;                           // how many descriptors of device buffers there are
    uint32_t descriptors[kMaxVertexBuffers][16];
};

// A dispatch's, the ranges' words beside it as a Taken's
struct DispatchTaken {
    Range ranges[kMaxUboRanges];
    uint32_t ubos[2 * kMaxVertexBuffers];
    uint32_t rangeCount, uboWords;
    uint32_t stored, pad;
    uint32_t descriptors[kMaxVertexBuffers][16];
};

struct Refusal {
    enum What : uint32_t {
        kNone,
        kDataPastConstants,    // the program's table goes to vec4 N0, past its constants
        kNoConstants,          // nothing bound at N0, a constant buffer
        kNotWhole,             // buffer N0 at offset N1: no multiple of 4 inside it
        kNotVec4,              // a range of N0 words
        kPastConstants,        // a range of buffer N0 to vec4 N1
        kUnmapped,             // N0 bytes at N1 of buffer N2, N3 bound and N4 mapped, and not here
        kNoRoomToCopy,         // a range bound where the command processor cannot load from, and nothing else to do
        kTooManyWords,         // the ranges hold more than the constants there are
        kTooManyBuffers,       // N0 constant buffers, or N1 device buffers
        kNotAnAttribute,       // an input at slot N0
        kNotDescribed,         // attribute N0
        kFormat,               // attribute N0's, N1
        kFarBuffer,            // attribute N0 from buffer N1
        kFarOffset,            // attribute N0 at offset N1
        kStep,                 // buffer N0's step function N1
        kNoRate,               // buffer N0, an instance at a time, at a rate of 0
        kStride,               // buffer N0's, N1
        kNoVertices,           // nothing bound at N0, attribute N1's
        kPastEnd,              // buffer N0's offset N1
        kSharedShort,          // attribute N0, one for all vertices, ends at N1 of buffer N2, N3 bound
        kShort,                // attribute N0 of vertex N4 (N5: instance step) ends at N1 of buffer N2, N3 bound
        kNoUbo,                // nothing bound at N0, which it indexes
        kTwoTables,            // the stages' device buffers at N0 of the one table are not one
        kLong,                 // buffer N0
        kNoBases,              // the kernel's BASES are in no range
        kNoStored,             // nothing bound at N0, a device buffer of the kernel's
        kStoredShort,          // buffer N0 declared as N1 bytes, N2 bound
    };
    uint32_t what = kNone;
    uint32_t stage = 0;        // 1: the fragment stage's
    uint64_t n[6] = {};
};

#define ARCTURUS_ENGINE_DRAW_BUFFERS(WHO)                                                     \
    /* FETCH is as the last call left it or fresh; not whole where the draw is refused */     \
    Refusal fetch##WHO(const Vertices& v, VertexFetch* fetch);                                \
    /* WORDS has room for kWords */                                                           \
    Refusal take##WHO(const Draw& draw, Taken* out, VertexFetch* fetch, uint32_t* words);     \
    Refusal dispatch##WHO(const Dispatch& d, DispatchTaken* out, uint32_t* words);
ARCTURUS_ENGINE_DRAW_BUFFERS(Cpp)
ARCTURUS_ENGINE_DRAW_BUFFERS()
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_DRAW_BUFFERS(Rust)
#endif
#undef ARCTURUS_ENGINE_DRAW_BUFFERS

// What is bound of B as numbers, TO having kMaxVertexBuffers, and a stage's constants of them
Span<Bound> boundOf(const Bindings& b, Bound* to);
Stage constantsOf(const Kernel& k, uint64_t program, Span<Bound> bound);
Dispatch dispatchOf(const Kernel& k, uint64_t program, Span<Bound> bound, uint64_t hole);

// CONSTANTS: the constlen of the stage it is of
std::string words(const Refusal& r, const char* stage, uint32_t constants);

}  // namespace arcturus::engine::draw_buffers

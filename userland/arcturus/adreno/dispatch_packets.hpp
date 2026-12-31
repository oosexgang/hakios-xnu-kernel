// A dispatch's packets, written from numbers alone. Whether it may be, and which buffers and textures the numbers come from,
// is compute.cpp's. In C++ (dispatch_packets.cpp) and, with RUST=1, in Rust (rust/src/dispatch_packets.rs), which is then
// what it is.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

#include "adreno/pm4.hpp"
#include "adreno/shader_packets.hpp"

namespace arcturus::engine::dispatch_packets {

using shader_packets::Range, shader_packets::Shader, shader_packets::Span;

struct Dispatch {
    // (compute.hpp's Options has the reasons for those that are its)
    enum Is : uint32_t {
        kPrelude = 1,
        kTextureMode = 2,
        kDropsLoads = 4,
        kCopies = 8,   // (the HLSQ's and the SP's second copies)
        kNoPrivate = 16,   // (its registers zeroed, where the kernel has none)
        kInvalidates = 32,
        kMarker = 64,
        kLong = 128,   // (not all of it preloaded: the workaround for its length)
        kDone = 256,
        kFlushed = 512,
        kTimestamps = 1024,
    };
    uint64_t table = 0;
    uint64_t indirect = 0;   // the counts' address, 0 for GROUPS
    Shader kernel;
    uint32_t groups[3] = {}, local[3] = {1, 1, 1};
    uint32_t shared = 0;   // bytes of threadgroup memory
    uint32_t samplerStates = 0, preload = 0;   // NSAMP; the units of instructions preloaded
    uint32_t groupId = 0, localId = 0;   // the registers of them, a6xx::kRegidNone for none
    uint32_t is = 0;
    int32_t counts = -1, params = -1;   // the vec4 the counts go to when the GPU reads them, and that of the driver's parameters
};

// D's packets at STREAM's end
void writeCpp(pm4::Stream& stream, const Dispatch& d);
#ifdef ARCTURUS_ENGINE_RUST
void writeRust(pm4::Stream& stream, const Dispatch& d);
inline void write(pm4::Stream& stream, const Dispatch& d) { writeRust(stream, d); }
#else
inline void write(pm4::Stream& stream, const Dispatch& d) { writeCpp(stream, d); }
#endif

}  // namespace arcturus::engine::dispatch_packets

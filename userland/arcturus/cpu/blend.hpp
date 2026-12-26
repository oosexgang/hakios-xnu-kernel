// A block's 32 colours laid on what a target holds, as an attachment's blend has it. From numbers alone: whoever asks has
// made floats of the target's texels, or hands over the words of its 8-bit ones.
//
// SPDX-License-Identifier: MIT
//
// There is one of it here in C++ (blend.cpp) and one in Rust (rust/src/blend.rs), which are to agree to the bit: what is
// multiplied and added in one step is written out as such, and nothing else is.
#pragma once

#include <cstdint>

namespace arcturus::engine::cpu::blend {

struct How {
    static constexpr uint32_t kOn = 1, kLong = 2;   // bits of `is`: there is a blend; the long way for every one (a test's)
    static constexpr uint32_t kUnorm = 1, kSnorm = 2;
    uint32_t is, channels;         // R 1, G 2, B 4, A 8: those written
    uint32_t range;                // the numbers the target's format holds: kUnorm, kSnorm, or 0 for floats
    uint32_t rgbOp, alphaOp;       // MTLBlendOperations
    uint32_t srcRgb, dstRgb, srcAlpha, dstAlpha;   // MTLBlendFactors
    float constant[4];
    bool on() const { return (is & kOn) != 0; }
};

// colours: COLOR, and the stage's SECOND or nullptr, laid on DST into OUT, all four channels of it. All are floats, held as
// words: a stage keeps its outputs so.
// words: the same for 32 texels of RGBA8Unorm, or BGRA8Unorm, held as words; where there is no blend they are laid down as
// they are. A channel that is not written stays.
#define ARCTURUS_ENGINE_BLEND(WHO)                                                                                                              \
    void colours##WHO(const How& h, const uint32_t color[4][32], const uint32_t (*second)[32], const uint32_t dst[4][32], uint32_t out[4][32]); \
    void words##WHO(const How& h, bool bgra, const uint32_t color[4][32], const uint32_t (*second)[32], uint32_t raw[32]);
ARCTURUS_ENGINE_BLEND(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_BLEND(Rust)
#endif
ARCTURUS_ENGINE_BLEND()
#undef ARCTURUS_ENGINE_BLEND

}  // namespace arcturus::engine::cpu::blend

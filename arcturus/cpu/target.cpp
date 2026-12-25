// SPDX-License-Identifier: MIT
#include "cpu/target.hpp"

#include <cstring>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#define LANES for (uint32_t i = 0; i < kLanes; i++)

namespace arcturus::engine::cpu::target {
namespace {

using cover::kBlockH;

// where sample S of LANE is
inline uint64_t offsetOf(const Target& t, const Quads& q, uint32_t samples, uint32_t lane, uint32_t s) {
    const uint32_t k = lane >> 2;
    return uint64_t(q.y[k] + int32_t(lane >> 1 & 1)) * t.pitch + (uint64_t(q.x[k] + int32_t(lane & 1)) * samples + s) * t.bpp;
}

// COLOR into the texels at DATA + AT of the lanes of MASK
void blendInto(PixelFormat format, uint8_t* data, const How& h, const uint32_t (*color)[kLanes], const uint32_t (*second)[kLanes], const uint64_t* at, uint32_t mask) {
    if (!h.on()) {
        encodeTexels(format, data, at, mask, color, h.channels);
        return;
    }
    alignas(64) uint32_t there[4][kLanes] = {}, out[4][kLanes];
    decodeTexels(format, data, at, mask, there);
    blend::colours(h, color, second, there, out);
    encodeTexels(format, data, at, mask, out, h.channels);
}

// a block of eight by four pixels of four bytes, or of one, in the order of the lanes (a quad's two pixels of a row lie side
// by side)
template <typename T> inline void loadBlock(const uint8_t* at, uint64_t pitch, T raw[kLanes]) {
    static_assert(sizeof(T) == 4 || sizeof(T) == 1);
#if defined(__ARM_NEON)
    // (whole vectors written: two halves are not to be had back as one until both have left the processor's queue)
    uint8_t* to = reinterpret_cast<uint8_t*>(raw);
    for (uint32_t y = 0; y < kBlockH; y += 2, at += 2 * pitch) {
        if constexpr (sizeof(T) == 1) {
            const uint16x4_t a = vreinterpret_u16_u8(vld1_u8(at)), b = vreinterpret_u16_u8(vld1_u8(at + pitch));
            vst1q_u8(to + 8 * y, vreinterpretq_u8_u16(vcombine_u16(vzip1_u16(a, b), vzip2_u16(a, b))));
            continue;
        }
        for (uint32_t x = 0; x < 2; x++) {
            const uint64x2_t a = vreinterpretq_u64_u8(vld1q_u8(at + 16 * x)), b = vreinterpretq_u64_u8(vld1q_u8(at + pitch + 16 * x));
            vst1q_u8(to + 32 * y + 32 * x, vreinterpretq_u8_u64(vzip1q_u64(a, b)));
            vst1q_u8(to + 32 * y + 32 * x + 16, vreinterpretq_u8_u64(vzip2q_u64(a, b)));
        }
    }
#else
    for (uint32_t y = 0; y < kBlockH; y++) {
        for (uint32_t q = 0; q < 4; q++) memcpy(&raw[(y >> 1) * 16 + 4 * q + (y & 1) * 2], at + y * pitch + 2 * sizeof(T) * q, 2 * sizeof(T));
    }
#endif
}
template <typename T> inline void storeBlock(uint8_t* at, uint64_t pitch, const T raw[kLanes]) {
    static_assert(sizeof(T) == 4 || sizeof(T) == 1);
#if defined(__ARM_NEON)
    const uint8_t* from = reinterpret_cast<const uint8_t*>(raw);
    for (uint32_t y = 0; y < kBlockH; y += 2, at += 2 * pitch) {
        if constexpr (sizeof(T) == 1) {
            const uint16x8_t v = vreinterpretq_u16_u8(vld1q_u8(from + 8 * y));
            vst1_u8(at, vreinterpret_u8_u16(vuzp1_u16(vget_low_u16(v), vget_high_u16(v))));
            vst1_u8(at + pitch, vreinterpret_u8_u16(vuzp2_u16(vget_low_u16(v), vget_high_u16(v))));
            continue;
        }
        for (uint32_t x = 0; x < 2; x++) {
            const uint64x2_t a = vreinterpretq_u64_u8(vld1q_u8(from + 32 * y + 32 * x)), b = vreinterpretq_u64_u8(vld1q_u8(from + 32 * y + 32 * x + 16));
            vst1q_u8(at + 16 * x, vreinterpretq_u8_u64(vzip1q_u64(a, b)));
            vst1q_u8(at + pitch + 16 * x, vreinterpretq_u8_u64(vzip2q_u64(a, b)));
        }
    }
#else
    for (uint32_t y = 0; y < kBlockH; y++) {
        for (uint32_t q = 0; q < 4; q++) memcpy(at + y * pitch + 2 * sizeof(T) * q, &raw[(y >> 1) * 16 + 4 * q + (y & 1) * 2], 2 * sizeof(T));
    }
#endif
}
// COUNT pixels from AT on
void washRow(const Wash& w, uint32_t bpp, uint8_t* at, uint32_t count) {
    if (w.fills) {
        if (bpp == 4) {
            uint32_t v;
            memcpy(&v, w.value, 4);
            uint32_t* __restrict p = reinterpret_cast<uint32_t*>(at);
            for (uint32_t i = 0; i < count; i++) p[i] = v;
        } else {
            for (uint32_t i = 0; i < count; i++) memcpy(at + i * bpp, w.value, bpp);
        }
        return;
    }
    uint32_t i = 0;
#if defined(__ARM_NEON)
    if (count >= 16) {
        uint8x16x4_t table[4][4];
        for (uint32_t c = 0; c < 4; c++) {
            for (uint32_t q = 0; q < 4; q++) table[c][q] = vld1q_u8_x4(&w.to[c][64 * q]);
        }
        const uint8x16_t next = vdupq_n_u8(64);
        for (; i + 16 <= count; i += 16) {
            uint8x16x4_t p = vld4q_u8(at + 4 * i);
            for (uint32_t c = 0; c < 4; c++) {
                uint8x16_t x = p.val[c], r = vqtbl4q_u8(table[c][0], x);
                for (uint32_t q = 1; q < 4; q++) x = vsubq_u8(x, next), r = vqtbx4q_u8(r, table[c][q], x);
                p.val[c] = r;
            }
            vst4q_u8(at + 4 * i, p);
        }
    }
#endif
    for (; i < count; i++) {
        uint8_t* p = at + 4 * i;
        for (uint32_t c = 0; c < 4; c++) p[c] = w.to[c][p[c]];
    }
}

}  // namespace

bool washes(const Target& t, const How& h) {
    if (!h.on() && h.channels == 0xf) return t.bpp <= 16;
    if (t.bytes == 0) return false;
    // (a byte must not depend on another byte of its pixel)
    auto own = [](uint32_t f) { return f != 8 && f != 9 && f != 10; };
    return !h.on() || (own(h.srcRgb) && own(h.dstRgb));
}

void mixCpp(const Target& t, const How& h, const uint32_t color[4][kLanes], Wash* w) {
    uint64_t at[kLanes] = {};
    for (uint32_t c = 0; c < 4; c++) w->key[c] = color[c][0];
    w->made = true;
    if (!h.on() && h.channels == 0xf) {
        blendInto(t.format, w->value, h, color, nullptr, at, 1);
        w->fills = true;
        return;
    }
    uint32_t ramp[256];
    for (uint32_t v = 0; v < 256; v++) ramp[v] = v * 0x01010101u;
    for (uint32_t from = 0; from < 256; from += kLanes) {
        LANES at[i] = 4 * uint64_t(from + i);
        blendInto(t.format, reinterpret_cast<uint8_t*>(ramp), h, color, nullptr, at, ~0u);
    }
    w->fills = true;
    for (uint32_t v = 0; v < 256; v++) {
        for (uint32_t c = 0; c < 4; c++) w->to[c][v] = uint8_t(ramp[v] >> (8 * c));
        w->fills = w->fills && ramp[v] == ramp[0];
    }
    memcpy(w->value, &ramp[0], 4);
}
void washCpp(const Target& t, const Wash& w, const cover::Rect& r) {
    for (int32_t y = r.y0; y < r.y1; y++) washRow(w, t.bpp, t.data + uint64_t(y) * t.pitch + uint64_t(r.x0) * t.bpp, uint32_t(r.x1 - r.x0));
}

void layCpp(const Target& t, const How& h, const Quads& q, uint32_t samples, uint32_t s, uint32_t mask, const uint32_t color[4][kLanes], const uint32_t (*second)[kLanes]) {
    // (a block whole is rows of pixels)
    const bool all = h.channels == 0xf, rows = q.whole && samples == 1 && mask == ~0u;
    uint8_t* first = t.data + offsetOf(t, q, samples, 0, 0);
    if (rows && t.format == PixelFormat::kR32Float && !h.on()) {
        if (h.channels & 1) storeBlock(first, t.pitch, color[0]);
        return;
    }
    if (rows && t.format == PixelFormat::kRGBA16Float && !h.on() && all) return storeHalves(first, t.pitch, color);
    // (not where a channel stays: what is no number would come back from a float another such)
    if (rows && t.format == PixelFormat::kRGBA16Float && all) {
        alignas(64) uint32_t there[4][kLanes], out[4][kLanes];
        loadHalves(first, t.pitch, there);
        blend::colours(h, color, second, there, out);
        return storeHalves(first, t.pitch, out);
    }
    if (rows && (t.bytes == 1 || t.bytes == 2)) {
        alignas(64) uint32_t raw[kLanes];
        if (h.on() || !all) loadBlock(first, t.pitch, raw);
        blend::words(h, t.bytes == 2, color, second, raw);
        storeBlock(first, t.pitch, raw);
        return;
    }
    uint64_t at[kLanes] = {};
    for (uint32_t i = 0; i < 4 * q.count; i++) at[i] = offsetOf(t, q, samples, i, s);
    blendInto(t.format, t.data, h, color, second, at, mask);
}

void heldCpp(const Target& t, const Quads& q, uint32_t samples, uint32_t s, uint32_t mask, uint32_t out[4][kLanes]) {
    if (q.whole && samples == 1 && mask == ~0u && t.format == PixelFormat::kRGBA16Float) return loadHalves(t.data + offsetOf(t, q, 1, 0, 0), t.pitch, out);
    uint64_t at[kLanes] = {};
    for (uint32_t i = 0; i < 4 * q.count; i++) at[i] = offsetOf(t, q, samples, i, s);
    decodeTexels(t.format, t.data, at, mask, out);
}

uint32_t testCpp(const Target& depth, const Target& stencil, const depth::Tests& t, bool writes, const Quads& q, uint32_t samples, uint32_t s, uint32_t mask, const float z[kLanes]) {
    const bool deep = t.is & depth::Tests::kDepth, stencils = t.is & depth::Tests::kStencil;
    const bool rows = q.whole && samples == 1;
    alignas(64) uint32_t was[kLanes] = {};
    alignas(64) float there[kLanes];
    alignas(64) uint8_t held[kLanes] = {}, now[kLanes];
    if (deep && rows) {
        loadBlock(depth.data + offsetOf(depth, q, 1, 0, 0), depth.pitch, was);
    } else if (deep) {
        for (uint32_t m = mask; m != 0; m &= m - 1) {
            const uint32_t i = uint32_t(__builtin_ctz(m));
            memcpy(&was[i], depth.data + offsetOf(depth, q, samples, i, s), 4);
        }
    }
    memcpy(there, was, sizeof there);
    uint32_t front = 0;
    if (stencils) {
        for (uint32_t k = 0; k < q.count; k++) front |= q.tri[k]->front ? 15u << (4 * k) : 0;
        for (uint32_t m = rows ? 0 : mask; m != 0; m &= m - 1) {
            const uint32_t i = uint32_t(__builtin_ctz(m));
            held[i] = stencil.data[offsetOf(stencil, q, samples, i, s)];
        }
        if (rows) loadBlock(stencil.data + offsetOf(stencil, q, 1, 0, 0), stencil.pitch, held);
        memcpy(now, held, sizeof now);
    }
    const uint32_t pass = depth::run(t, mask, front, z, there, now);
    if (stencils && memcmp(now, held, sizeof now) != 0) {
        for (uint32_t m = rows ? 0 : mask; m != 0; m &= m - 1) {
            const uint32_t i = uint32_t(__builtin_ctz(m));
            stencil.data[offsetOf(stencil, q, samples, i, s)] = now[i];
        }
        if (rows) storeBlock(stencil.data + offsetOf(stencil, q, 1, 0, 0), stencil.pitch, now);
    }
    if (!deep || !writes || pass == 0) return pass;
    if (rows) {
        uint32_t bits[kLanes];
        memcpy(bits, z, sizeof bits);
        LANES was[i] = pass >> i & 1 ? bits[i] : was[i];
        storeBlock(depth.data + offsetOf(depth, q, 1, 0, 0), depth.pitch, was);
        return pass;
    }
    for (uint32_t m = pass; m != 0; m &= m - 1) {
        const uint32_t i = uint32_t(__builtin_ctz(m));
        memcpy(depth.data + offsetOf(depth, q, samples, i, s), &z[i], 4);
    }
    return pass;
}

#ifndef ARCTURUS_ENGINE_RUST
void lay(const Target& t, const How& h, const Quads& q, uint32_t samples, uint32_t s, uint32_t mask, const uint32_t color[4][kLanes], const uint32_t (*second)[kLanes]) {
    layCpp(t, h, q, samples, s, mask, color, second);
}
void held(const Target& t, const Quads& q, uint32_t samples, uint32_t s, uint32_t mask, uint32_t out[4][kLanes]) { heldCpp(t, q, samples, s, mask, out); }
uint32_t test(const Target& depth, const Target& stencil, const depth::Tests& t, bool writes, const Quads& q, uint32_t samples, uint32_t s, uint32_t mask, const float z[kLanes]) {
    return testCpp(depth, stencil, t, writes, q, samples, s, mask, z);
}
void mix(const Target& t, const How& h, const uint32_t color[4][kLanes], Wash* w) { mixCpp(t, h, color, w); }
void wash(const Target& t, const Wash& w, const cover::Rect& r) { washCpp(t, w, r); }
#endif

}  // namespace arcturus::engine::cpu::target

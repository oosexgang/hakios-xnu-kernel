// The processor's texture unit: the formats in memory, sampling, loads and stores (cpu.hpp).
//
// SPDX-License-Identifier: MIT
//
// Everything is worked out for 32 lanes at once and in the same steps: where each lane's texels are, the texels as four
// arrays, their blend. The formats are the engine's (texture.hpp); one the processor does not read is refused by name
// where a texture of it is made, so nothing here meets it.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include "arcturus-engine/cpu.hpp"

namespace arcturus::engine::cpu {

namespace {

typedef float __attribute__((may_alias)) f32;

#define LANES for (uint32_t i = 0; i < kLanes; i++)

inline uint32_t bitsOf(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}
inline float floatOf(uint32_t u) {
    float f;
    memcpy(&f, &u, 4);
    return f;
}
constexpr uint32_t kOne = 0x3f800000u;

inline float halfToFloat(uint16_t h) {
#if defined(__aarch64__) || defined(__arm64__)
    __fp16 f;
    memcpy(&f, &h, 2);
    return f;
#else
    const uint32_t sign = (h & 0x8000u) << 16, e = (h >> 10) & 31, m = h & 0x3ffu;
    if (e == 31) return floatOf(sign | 0x7f800000u | m << 13);
    if (e != 0) return floatOf(sign | (e + 112) << 23 | m << 13);
    const float f = float(m) * 5.9604644775390625e-8f;
    return sign ? -f : f;
#endif
}
inline uint16_t floatToHalf(float f) {
#if defined(__aarch64__) || defined(__arm64__)
    const __fp16 h = __fp16(f);
    uint16_t u;
    memcpy(&u, &h, 2);
    return u;
#else
    return uint16_t(render::halfBitsOf(f));
#endif
}

// the unsigned small floats of RG11B10Float: 5 bits of exponent and MANTISSA of fraction
float smallToFloat(uint32_t v, uint32_t mantissa) {
    const uint32_t e = v >> mantissa, m = v & ((1u << mantissa) - 1);
    if (e == 31) return m ? NAN : INFINITY;
    if (e == 0) return float(m) * (mantissa == 6 ? 9.5367431640625e-7f : 1.9073486328125e-6f);
    return floatOf((e + 112) << 23 | m << (23 - mantissa));
}
uint32_t floatToSmall(float f, uint32_t mantissa) {
    if (f != f) return (31u << mantissa) | 1;
    if (!(f > 0.0f)) return 0;
    // through the half, whose exponent is the same, its fraction rounded to the shorter one; past the largest: the largest
    const uint32_t h = floatToHalf(f), drop = 10 - mantissa;
    if (h >= 0x7c00u) return f == INFINITY ? 31u << mantissa : (31u << mantissa) - 1;
    const uint32_t r = (h + (1u << (drop - 1)) - (((h >> drop) & 1) ^ 1)) >> drop;
    return std::min(r, (31u << mantissa) - 1);
}

struct SrgbTables {
    float toLinear[256];
    SrgbTables() {
        for (uint32_t i = 0; i < 256; i++) {
            const double c = i / 255.0;
            toLinear[i] = float(c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4));
        }
    }
};
const SrgbTables& srgb() {
    static const SrgbTables t;
    return t;
}
// linear to the nearest of the 256 encoded values: a first guess from the curve, then settled by the table's midpoints
struct EncodeTable {
    uint8_t guess[4096 + 1];
    float edge[256];   // the linear value halfway (in the encoded domain) between I and I + 1
    EncodeTable() {
        for (uint32_t i = 0; i < 256; i++) {
            const double c = (i + 0.5) / 255.0;
            edge[i] = float(c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4));
        }
        uint32_t at = 0;
        for (uint32_t i = 0; i <= 4096; i++) {
            while (at < 255 && edge[at] < float(i) / 4096.0f) at++;
            guess[i] = uint8_t(at);
        }
    }
};
uint32_t toSrgb(float v) {
    static const EncodeTable t;
    const float c = __builtin_fminf(__builtin_fmaxf(v, 0.0f), 1.0f);
    uint32_t i = t.guess[uint32_t(c * 4096.0f)];
    while (i < 255 && c >= t.edge[i]) i++;
    return i;
}

inline uint32_t unorm(float v, float most) { return uint32_t(__builtin_rintf(__builtin_fminf(__builtin_fmaxf(v, 0.0f), 1.0f) * most)); }
inline uint32_t snorm(float v, float most) {
    return uint32_t(int32_t(__builtin_rintf(__builtin_fminf(__builtin_fmaxf(v == v ? v : 0.0f, -1.0f), 1.0f) * most)));
}

// the texels' own bytes, one load a lane: the part that cannot be done for all lanes at once
template <typename T, uint32_t N>
inline void gather(const uint8_t* data, const uint64_t* at, uint32_t mask, T raw[N][kLanes]) {
    memset(raw, 0, sizeof(T) * N * kLanes);
    for (uint32_t m = mask; m != 0; m &= m - 1) {
        const uint32_t i = uint32_t(__builtin_ctz(m));
        T v[N];
        memcpy(v, data + at[i], sizeof v);
        for (uint32_t c = 0; c < N; c++) raw[c][i] = v[c];
    }
}

enum Kind { kUnorm, kSnorm, kUint, kSint, kFloat, kOdd };
// the formats that are 1, 2 or 4 channels of one width in order, and those that are not
struct Codec {
    Kind kind;
    uint8_t channels, bits;
    bool bgra;
};
bool codecOf(PixelFormat f, Codec* c) {
    using P = PixelFormat;
    switch (f) {
    case P::kR8Unorm: *c = {kUnorm, 1, 8, false}; return true;
    case P::kRG8Unorm: *c = {kUnorm, 2, 8, false}; return true;
    case P::kRGBA8Unorm: case P::kRGBA8UnormSrgb: *c = {kUnorm, 4, 8, false}; return true;
    case P::kBGRA8Unorm: case P::kBGRA8UnormSrgb: case P::kBGR10A8_2P_XR: case P::kBGR10A8_2P_XR_sRGB: case P::kBGR10_XR: case P::kBGR10_XR_sRGB:
        *c = {kUnorm, 4, 8, true};
        return true;
    case P::kR8Snorm: *c = {kSnorm, 1, 8, false}; return true;
    case P::kRG8Snorm: *c = {kSnorm, 2, 8, false}; return true;
    case P::kRGBA8Snorm: *c = {kSnorm, 4, 8, false}; return true;
    case P::kR8Uint: case P::kX32Stencil8: *c = {kUint, 1, 8, false}; return true;
    case P::kRG8Uint: *c = {kUint, 2, 8, false}; return true;
    case P::kRGBA8Uint: *c = {kUint, 4, 8, false}; return true;
    case P::kR8Sint: *c = {kSint, 1, 8, false}; return true;
    case P::kRG8Sint: *c = {kSint, 2, 8, false}; return true;
    case P::kRGBA8Sint: *c = {kSint, 4, 8, false}; return true;
    case P::kR16Unorm: *c = {kUnorm, 1, 16, false}; return true;
    case P::kRG16Unorm: *c = {kUnorm, 2, 16, false}; return true;
    case P::kRGBA16Unorm: *c = {kUnorm, 4, 16, false}; return true;
    case P::kR16Snorm: *c = {kSnorm, 1, 16, false}; return true;
    case P::kRG16Snorm: *c = {kSnorm, 2, 16, false}; return true;
    case P::kRGBA16Snorm: *c = {kSnorm, 4, 16, false}; return true;
    case P::kR16Uint: *c = {kUint, 1, 16, false}; return true;
    case P::kRG16Uint: *c = {kUint, 2, 16, false}; return true;
    case P::kRGBA16Uint: *c = {kUint, 4, 16, false}; return true;
    case P::kR16Sint: *c = {kSint, 1, 16, false}; return true;
    case P::kRG16Sint: *c = {kSint, 2, 16, false}; return true;
    case P::kRGBA16Sint: *c = {kSint, 4, 16, false}; return true;
    case P::kR16Float: *c = {kFloat, 1, 16, false}; return true;
    case P::kRG16Float: *c = {kFloat, 2, 16, false}; return true;
    case P::kRGBA16Float: case P::kBGRA10_XR: case P::kBGRA10_XR_sRGB: *c = {kFloat, 4, 16, false}; return true;
    case P::kR32Float: case P::kDepth32Float: case P::kDepth32FloatStencil8: *c = {kFloat, 1, 32, false}; return true;
    case P::kRG32Float: *c = {kFloat, 2, 32, false}; return true;
    case P::kRGBA32Float: *c = {kFloat, 4, 32, false}; return true;
    case P::kR32Uint: *c = {kUint, 1, 32, false}; return true;
    case P::kRG32Uint: *c = {kUint, 2, 32, false}; return true;
    case P::kRGBA32Uint: *c = {kUint, 4, 32, false}; return true;
    case P::kR32Sint: *c = {kSint, 1, 32, false}; return true;
    case P::kRG32Sint: *c = {kSint, 2, 32, false}; return true;
    case P::kRGBA32Sint: *c = {kSint, 4, 32, false}; return true;
    case P::kA8Unorm: case P::kB5G6R5Unorm: case P::kBGR5A1Unorm: case P::kRG11B10Float: case P::kRGB10A2Unorm: case P::kBGR10A2Unorm:
        *c = {kOdd, 4, 0, false};
        return true;
    default: return false;
    }
}
bool isSrgb(PixelFormat f) {
    const FormatInfo* i = formatInfo(f);
    return i != nullptr && i->srgb;
}
bool hasAlpha(PixelFormat f) { return f != PixelFormat::kBGR10_XR && f != PixelFormat::kBGR10_XR_sRGB; }

template <typename T, uint32_t N>
void decodeChannels(Kind kind, const uint8_t* data, const uint64_t* at, uint32_t mask, uint32_t out[4][kLanes]) {
    T raw[N][kLanes];
    gather<T, N>(data, at, mask, raw);
    typedef typename std::make_signed<T>::type S;
    constexpr float kMost = float((uint64_t(1) << (8 * sizeof(T))) - 1), kMostSigned = float((uint64_t(1) << (8 * sizeof(T) - 1)) - 1);
    for (uint32_t c = 0; c < N; c++) {
        uint32_t* __restrict d = out[c];
        f32* __restrict f = reinterpret_cast<f32*>(out[c]);
        const T* __restrict r = raw[c];
        switch (kind) {
        case kUnorm: LANES f[i] = float(r[i]) * (1.0f / kMost); break;
        case kSnorm: LANES f[i] = __builtin_fmaxf(float(S(r[i])) * (1.0f / kMostSigned), -1.0f); break;
        case kUint: LANES d[i] = uint32_t(r[i]); break;
        case kSint: LANES d[i] = uint32_t(int32_t(S(r[i]))); break;
        default:
            if constexpr (sizeof(T) == 2) {
                LANES f[i] = halfToFloat(uint16_t(r[i]));
            } else {
                LANES d[i] = uint32_t(r[i]);
            }
            break;
        }
    }
}
template <typename T>
void decodeWidth(const Codec& c, const uint8_t* data, const uint64_t* at, uint32_t mask, uint32_t out[4][kLanes]) {
    if (c.channels == 1) decodeChannels<T, 1>(c.kind, data, at, mask, out);
    else if (c.channels == 2) decodeChannels<T, 2>(c.kind, data, at, mask, out);
    else decodeChannels<T, 4>(c.kind, data, at, mask, out);
}

void decodeOdd(PixelFormat format, const uint8_t* data, const uint64_t* at, uint32_t mask, uint32_t out[4][kLanes]) {
    using P = PixelFormat;
    f32* o[4];
    for (uint32_t c = 0; c < 4; c++) o[c] = reinterpret_cast<f32*>(out[c]);
    for (uint32_t m = mask; m != 0; m &= m - 1) {
        const uint32_t i = uint32_t(__builtin_ctz(m));
        const uint8_t* p = data + at[i];
        float r = 0, g = 0, b = 0, a = 1;
        uint16_t h;
        uint32_t w;
        switch (format) {
        case P::kA8Unorm: a = float(*p) * (1.0f / 255.0f); break;
        case P::kB5G6R5Unorm:
            memcpy(&h, p, 2);
            b = float(h & 31) / 31.0f, g = float(h >> 5 & 63) / 63.0f, r = float(h >> 11) / 31.0f;
            break;
        case P::kBGR5A1Unorm:
            memcpy(&h, p, 2);
            b = float(h & 31) / 31.0f, g = float(h >> 5 & 31) / 31.0f, r = float(h >> 10 & 31) / 31.0f, a = float(h >> 15);
            break;
        case P::kRG11B10Float:
            memcpy(&w, p, 4);
            r = smallToFloat(w & 0x7ff, 6), g = smallToFloat(w >> 11 & 0x7ff, 6), b = smallToFloat(w >> 22, 5);
            break;
        default:   // RGB10A2 and BGR10A2
            memcpy(&w, p, 4);
            r = float(w & 1023) / 1023.0f, g = float(w >> 10 & 1023) / 1023.0f, b = float(w >> 20 & 1023) / 1023.0f, a = float(w >> 30) / 3.0f;
            if (format == P::kBGR10A2Unorm) std::swap(r, b);
            break;
        }
        o[0][i] = r, o[1][i] = g, o[2][i] = b, o[3][i] = a;
    }
}

template <typename T, uint32_t N>
void encodeChannels(Kind kind, uint8_t* data, const uint64_t* at, uint32_t mask, const uint32_t in[4][kLanes], uint32_t channels) {
    T raw[N][kLanes];
    constexpr float kMost = float((uint64_t(1) << (8 * sizeof(T))) - 1), kMostSigned = float((uint64_t(1) << (8 * sizeof(T) - 1)) - 1);
    for (uint32_t c = 0; c < N; c++) {
        const uint32_t* __restrict s = in[c];
        const f32* __restrict f = reinterpret_cast<const f32*>(in[c]);
        T* __restrict r = raw[c];
        constexpr uint32_t kMax = sizeof(T) == 4 ? ~0u : (1u << (8 * sizeof(T) % 32)) - 1;
        switch (kind) {
        case kUnorm: LANES r[i] = T(unorm(f[i], kMost)); break;
        case kSnorm: LANES r[i] = T(snorm(f[i], kMostSigned)); break;
        case kUint: LANES r[i] = T(std::min(s[i], kMax)); break;
        case kSint: LANES r[i] = T(std::max(std::min(int32_t(s[i]), int32_t(kMax >> 1)), int32_t(~(kMax >> 1)))); break;
        default:
            if constexpr (sizeof(T) == 2) {
                LANES r[i] = floatToHalf(f[i]);
            } else {
                LANES r[i] = T(s[i]);
            }
            break;
        }
    }
    for (uint32_t m = mask; m != 0; m &= m - 1) {
        const uint32_t i = uint32_t(__builtin_ctz(m));
        T v[N];
        if (channels != 0xf) memcpy(v, data + at[i], sizeof v);
        for (uint32_t c = 0; c < N; c++) {
            if (channels >> c & 1) v[c] = raw[c][i];
        }
        memcpy(data + at[i], v, sizeof v);
    }
}
template <typename T>
void encodeWidth(const Codec& c, uint8_t* data, const uint64_t* at, uint32_t mask, const uint32_t in[4][kLanes], uint32_t channels) {
    if (c.channels == 1) encodeChannels<T, 1>(c.kind, data, at, mask, in, channels);
    else if (c.channels == 2) encodeChannels<T, 2>(c.kind, data, at, mask, in, channels);
    else encodeChannels<T, 4>(c.kind, data, at, mask, in, channels);
}

}  // namespace

ColorRange rangeOf(PixelFormat format) {
    Codec c;
    if (!codecOf(format, &c)) return ColorRange::kFloat;
    switch (c.kind) {
    case kUnorm: return ColorRange::kUnorm;
    case kSnorm: return ColorRange::kSnorm;
    case kUint: case kSint: return ColorRange::kInteger;
    case kOdd: return format == PixelFormat::kRG11B10Float ? ColorRange::kFloat : ColorRange::kUnorm;
    default: return ColorRange::kFloat;
    }
}

uint32_t bytesOf(PixelFormat format) {
    switch (format) {
    case PixelFormat::kRGBA8Unorm: return 1;
    case PixelFormat::kBGRA8Unorm: return 2;
    case PixelFormat::kRGBA8UnormSrgb: return 5;
    case PixelFormat::kBGRA8UnormSrgb: return 6;
    default: return 0;
    }
}

// rows of a block of eight by four RGBA16Float pixels PITCH apart, in the order of the lanes (cpu_render.cpp's kX and kY)
void loadHalves(const uint8_t* at, uint64_t pitch, uint32_t out[4][kLanes]) {
    uint16_t raw[4][kLanes];
    for (uint32_t y = 0; y < 4; y++) {
        for (uint32_t x = 0; x < 8; x++) {
            uint16_t v[4];
            memcpy(v, at + y * pitch + 8 * x, 8);
            const uint32_t i = (y >> 1) * 16 + (x >> 1) * 4 + (y & 1) * 2 + (x & 1);
            raw[0][i] = v[0], raw[1][i] = v[1], raw[2][i] = v[2], raw[3][i] = v[3];
        }
    }
    for (uint32_t c = 0; c < 4; c++) {
        f32* __restrict f = reinterpret_cast<f32*>(out[c]);
        LANES f[i] = halfToFloat(raw[c][i]);
    }
}
void storeHalves(uint8_t* at, uint64_t pitch, const uint32_t in[4][kLanes]) {
    uint16_t raw[4][kLanes];
    for (uint32_t c = 0; c < 4; c++) {
        const f32* __restrict f = reinterpret_cast<const f32*>(in[c]);
        LANES raw[c][i] = floatToHalf(f[i]);
    }
    for (uint32_t y = 0; y < 4; y++) {
        for (uint32_t x = 0; x < 8; x++) {
            const uint32_t i = (y >> 1) * 16 + (x >> 1) * 4 + (y & 1) * 2 + (x & 1);
            const uint16_t v[4] = {raw[0][i], raw[1][i], raw[2][i], raw[3][i]};
            memcpy(at + y * pitch + 8 * x, v, 8);
        }
    }
}

bool formatServed(PixelFormat format) {
    Codec c;
    return format == PixelFormat::kYCbCr8_420_2P || codecOf(format, &c);
}

void decodeTexels(PixelFormat format, const uint8_t* data, const uint64_t* at, uint32_t mask, uint32_t out[4][kLanes]) {
    Codec c;
    if (!codecOf(format, &c)) {
        memset(out, 0, 16 * kLanes);
        return;
    }
    if (c.kind == kOdd) return decodeOdd(format, data, at, mask, out);
    const bool integer = c.kind == kUint || c.kind == kSint;
    const bool curve = c.bits == 8 && c.channels == 4 && c.kind == kUnorm && isSrgb(format);
    if (curve) {
        uint8_t raw[4][kLanes];
        gather<uint8_t, 4>(data, at, mask, raw);
        const float* t = srgb().toLinear;
        for (uint32_t k = 0; k < 3; k++) {
            f32* o = reinterpret_cast<f32*>(out[c.bgra ? 2 - k : k]);
            LANES o[i] = t[raw[k][i]];
        }
        f32* a = reinterpret_cast<f32*>(out[3]);
        LANES a[i] = float(raw[3][i]) * (1.0f / 255.0f);
    } else {
        if (c.bits == 8) decodeWidth<uint8_t>(c, data, at, mask, out);
        else if (c.bits == 16) decodeWidth<uint16_t>(c, data, at, mask, out);
        else decodeWidth<uint32_t>(c, data, at, mask, out);
        if (c.bgra) {
            uint32_t t[kLanes];
            memcpy(t, out[0], sizeof t);
            memcpy(out[0], out[2], sizeof t);
            memcpy(out[2], t, sizeof t);
        }
    }
    for (uint32_t k = c.channels; k < 4; k++) {
        const uint32_t v = k < 3 ? 0 : integer ? 1 : kOne;
        LANES out[k][i] = v;
    }
    if (!hasAlpha(format)) LANES out[3][i] = kOne;
}

void encodeTexels(PixelFormat format, uint8_t* data, const uint64_t* at, uint32_t mask, const uint32_t in[4][kLanes], uint32_t channels) {
    using P = PixelFormat;
    Codec c;
    if (mask == 0 || channels == 0 || !codecOf(format, &c)) return;
    if (c.kind != kOdd) {
        const uint32_t (*from)[kLanes] = in;
        uint32_t turned[4][kLanes];
        const bool curve = c.bits == 8 && c.channels == 4 && c.kind == kUnorm && isSrgb(format);
        if (c.bgra || curve || !hasAlpha(format)) {
            for (uint32_t k = 0; k < 4; k++) memcpy(turned[c.bgra && k < 3 ? 2 - k : k], in[k], sizeof turned[k]);
            if (c.bgra) channels = (channels & 10) | (channels >> 2 & 1) | (channels & 1) << 2;
            if (curve) {
                for (uint32_t k = 0; k < 3; k++) {
                    for (uint32_t m = mask; m != 0; m &= m - 1) {
                        const uint32_t i = uint32_t(__builtin_ctz(m));
                        turned[k][i] = bitsOf(float(toSrgb(floatOf(turned[k][i]))) * (1.0f / 255.0f));
                    }
                }
            }
            if (!hasAlpha(format)) LANES turned[3][i] = kOne;
            from = turned;
        }
        if (c.bits == 8) encodeWidth<uint8_t>(c, data, at, mask, from, channels);
        else if (c.bits == 16) encodeWidth<uint16_t>(c, data, at, mask, from, channels);
        else encodeWidth<uint32_t>(c, data, at, mask, from, channels);
        return;
    }
    if (channels != 0xf && format != P::kA8Unorm) {
        uint32_t was[4][kLanes];
        decodeTexels(format, data, at, mask, was);
        for (uint32_t k = 0; k < 4; k++) {
            if (channels >> k & 1) memcpy(was[k], in[k], sizeof was[k]);
        }
        return encodeTexels(format, data, at, mask, was, 0xf);
    }
    if (format == P::kA8Unorm && !(channels & 8)) return;
    for (uint32_t m = mask; m != 0; m &= m - 1) {
        const uint32_t i = uint32_t(__builtin_ctz(m));
        uint8_t* p = data + at[i];
        float r = floatOf(in[0][i]), g = floatOf(in[1][i]), b = floatOf(in[2][i]);
        const float a = floatOf(in[3][i]);
        uint16_t h;
        uint32_t w;
        switch (format) {
        case P::kA8Unorm: *p = uint8_t(unorm(a, 255.0f)); break;
        case P::kB5G6R5Unorm: h = uint16_t(unorm(b, 31) | unorm(g, 63) << 5 | unorm(r, 31) << 11); memcpy(p, &h, 2); break;
        case P::kBGR5A1Unorm: h = uint16_t(unorm(b, 31) | unorm(g, 31) << 5 | unorm(r, 31) << 10 | unorm(a, 1) << 15); memcpy(p, &h, 2); break;
        case P::kRG11B10Float: w = floatToSmall(r, 6) | floatToSmall(g, 6) << 11 | floatToSmall(b, 5) << 22; memcpy(p, &w, 4); break;
        default:
            if (format == P::kBGR10A2Unorm) std::swap(r, b);
            w = unorm(r, 1023) | unorm(g, 1023) << 10 | unorm(b, 1023) << 20 | unorm(a, 3) << 30;
            memcpy(p, &w, 4);
            break;
        }
    }
}

TextureView viewOf(const Texture& t) {
    TextureView v;
    v.data = static_cast<uint8_t*>(t.contents());
    v.format = t.format();
    v.type = t.type();
    v.bytesPerPixel = t.info().bytesPerPixel;
    v.width = t.width(), v.height = t.height(), v.depth = t.depth(), v.samples = t.samples();
    v.levels = std::min<uint32_t>(t.levels(), 16);
    v.blockW = t.info().blockW, v.blockH = t.info().blockH;
    v.sliceBytes = t.sliceBytes();
    memcpy(v.swizzle, t.swizzle(), 4);
    for (uint32_t l = 0; l < v.levels; l++) v.level[l] = t.level(l);
    if (t.info().twoPlane && t.buffer()->contents() != nullptr) {
        v.chroma = static_cast<const uint8_t*>(t.buffer()->contents()) + t.chroma().offset;
        v.chromaPitch = t.chroma().rowBytes;
    }
    return v;
}

TextureView levelViewOf(const Texture& t, uint32_t level) {
    TextureView v = viewOf(t);
    if (level >= v.levels) return v;
    v.level[0] = v.level[level];
    v.width = v.level[0].width, v.height = v.level[0].height;
    v.levels = 1;
    return v;
}

namespace {

void applySwizzle(const TextureView& t, uint32_t mask, bool integer, uint32_t out[4][kLanes]) {
    const uint8_t* z = t.swizzle;
    if (z[0] == 2 && z[1] == 3 && z[2] == 4 && z[3] == 5) return;
    (void)mask;
    uint32_t was[4][kLanes];
    memcpy(was, out, sizeof was);
    for (uint32_t c = 0; c < 4; c++) {
        if (z[c] >= 2) {
            memcpy(out[c], was[z[c] - 2], sizeof was[0]);
        } else {
            const uint32_t v = z[c] == 0 ? 0 : integer ? 1 : kOne;
            LANES out[c][i] = v;
        }
    }
}
bool integerFormat(PixelFormat f) {
    Codec c;
    return codecOf(f, &c) && (c.kind == kUint || c.kind == kSint);
}

// a texel coordinate brought into 0 to SIZE - 1 by the address mode; false: the border's
inline bool wrapped(uint32_t mode, int32_t* v, int32_t size) {
    int32_t x = *v;
    if (x >= 0 && x < size) return true;
    switch (mode) {
    case 1: x = x < 0 ? -1 - x : x; *v = std::min(x, size - 1); return true;                     // MirrorClampToEdge
    case 2: x %= size; *v = x < 0 ? x + size : x; return true;                                     // Repeat
    case 3: x %= 2 * size; x = x < 0 ? x + 2 * size : x; *v = x < size ? x : 2 * size - 1 - x; return true;   // MirrorRepeat
    case 4: case 5: return false;
    default: *v = x < 0 ? 0 : size - 1; return true;
    }
}

// Where between two texels a linear filter stands, in steps of 1/256 as a GPU has it: U becomes the whole texel, and the share
// of the next comes back. (So a picture drawn at its own size reads its texels and no mixture, for all that its coordinates
// went through a plane's equation and back.)
inline float between(float* u) {
    const float whole = __builtin_floorf(*u);
    const float share = __builtin_rintf((*u - whole) * 256.0f) * (1.0f / 256.0f), over = share >= 1.0f ? 1.0f : 0.0f;
    *u = whole + over;
    return share - over;
}

struct Coordinates {
    float s[kLanes], t[kLanes], r[kLanes];   // r: a 3D texture's depth
    int32_t layer[kLanes];                   // the slice (a cube's face with its cube)
};

// +X -X +Y -Y +Z -Z, as Metal and every GPU lay them out
inline uint32_t faceOf(float x, float y, float z, float* s, float* t) {
    const float ax = fabsf(x), ay = fabsf(y), az = fabsf(z);
    uint32_t face;
    float a, b, m;
    if (ax >= ay && ax >= az) {
        face = x < 0, m = ax, a = face ? z : -z, b = -y;
    } else if (ay >= az) {
        face = 2 + (y < 0), m = ay, a = x, b = face == 3 ? -z : z;
    } else {
        face = 4 + (z < 0), m = az, a = face == 5 ? -x : x, b = -y;
    }
    const float o = m > 0.0f ? 0.5f / m : 0.0f;
    *s = a * o + 0.5f;
    *t = b * o + 0.5f;
    return face;
}
void toFace(const float* x, const float* y, const float* z, const uint32_t* layer, uint32_t slices, Coordinates* c) {
    const uint32_t cubes = std::max(slices / 6, 1u);
    LANES {
        const uint32_t face = faceOf(x[i], y[i], z[i], &c->s[i], &c->t[i]);
        c->r[i] = 0.0f;
        uint32_t cube = 0;
        if (layer != nullptr) cube = std::min(uint32_t(std::max(0.0f, floorf(floatOf(layer[i]) + 0.5f))), cubes - 1);
        c->layer[i] = int32_t(std::min(6 * cube + face, slices - 1));   // (a texture that is no cube, read as one, has fewer)
    }
}

// A texel past the edge of a cube's face is the one the next face has there: found by the way the eye looks at it. (Past
// a corner no face has one: the nearest along the edge stands for it.)
void overTheEdge(const TextureView& t, const uint32_t* lv, uint32_t mask, int32_t* x, int32_t* y, int32_t* slice) {
    for (uint32_t m = mask; m != 0; m &= m - 1) {
        const uint32_t i = uint32_t(__builtin_ctz(m));
        const int32_t N = int32_t(t.level[lv[i]].width);
        const bool ox = x[i] < 0 || x[i] >= N, oy = y[i] < 0 || y[i] >= N;
        if (!ox && !oy) continue;
        if (ox && oy) y[i] = std::min(std::max(y[i], 0), N - 1);
        const float s = (2.0f * float(x[i]) + 1.0f) / float(N) - 1.0f, u = (2.0f * float(y[i]) + 1.0f) / float(N) - 1.0f;
        float d[3] = {};
        const int32_t face = slice[i] % 6;
        switch (face) {
        case 0: d[0] = 1.0f, d[1] = -u, d[2] = -s; break;
        case 1: d[0] = -1.0f, d[1] = -u, d[2] = s; break;
        case 2: d[0] = s, d[1] = 1.0f, d[2] = u; break;
        case 3: d[0] = s, d[1] = -1.0f, d[2] = -u; break;
        case 4: d[0] = s, d[1] = -u, d[2] = 1.0f; break;
        default: d[0] = -s, d[1] = -u, d[2] = -1.0f; break;
        }
        float a = 0, b = 0;
        const int32_t next = int32_t(faceOf(d[0], d[1], d[2], &a, &b));
        x[i] = std::min(std::max(int32_t(a * float(N)), 0), N - 1);
        y[i] = std::min(std::max(int32_t(b * float(N)), 0), N - 1);
        slice[i] = std::min(slice[i] + next - face, int32_t(t.depth) - 1);
    }
}

// one level's texels: nearest or linear by lane (LINEAR), into out; LEVEL[i] is each lane's. Returns nothing for lanes outside MASK
struct Fetch {
    const TextureView& t;
    const SamplerDesc& s;
    uint32_t border[4];
    bool integer, cube;
};

void blend(uint32_t out[4][kLanes], uint32_t texels[4][kLanes], const float* w, bool first) {
    for (uint32_t c = 0; c < 4; c++) {
        f32* __restrict o = reinterpret_cast<f32*>(out[c]);
        const f32* __restrict x = reinterpret_cast<const f32*>(texels[c]);
        if (first) {
            LANES o[i] = x[i] * w[i];
        } else {
            LANES o[i] = __builtin_fmaf(x[i], w[i], o[i]);
        }
    }
}

void place(const Fetch& f, const uint32_t* level, const int32_t* x, const int32_t* y, const int32_t* z, const int32_t* layer, uint32_t mask, uint64_t* at,
           uint32_t* outside) {
    const TextureView& t = f.t;
    const bool deep = t.type == TextureType::k3D;
    uint32_t border = 0;
    for (uint32_t m = mask; m != 0; m &= m - 1) {
        const uint32_t i = uint32_t(__builtin_ctz(m));
        const TextureLevel& L = t.level[level[i]];
        int32_t u = x[i], v = y[i], w = deep ? z[i] : 0;
        bool in = wrapped(f.s.sAddress, &u, int32_t(L.width));
        in = wrapped(f.s.tAddress, &v, int32_t(L.height)) && in;
        in = (!deep || wrapped(f.s.rAddress, &w, int32_t(t.depth))) && in;
        if (!in) {
            border |= 1u << i;
            at[i] = 0;
            continue;
        }
        at[i] = L.offset + uint64_t(deep ? w : layer[i]) * t.sliceBytes + uint64_t(v) * L.pitch + uint64_t(u) * t.bytesPerPixel;
    }
    *outside = border;
}

void texelsAt(const Fetch& f, const uint64_t* at, uint32_t mask, uint32_t outside, uint32_t out[4][kLanes]) {
    decodeTexels(f.t.format, f.t.data, at, mask & ~outside, out);
    for (uint32_t m = outside & mask; m != 0; m &= m - 1) {
        const uint32_t i = uint32_t(__builtin_ctz(m));
        for (uint32_t c = 0; c < 4; c++) out[c][i] = f.border[c];
    }
}

// the catmull-rom weights of Metal's bicubic filter (as the GPU's own cubic filter has them)
inline void cubic(float f, float w[4]) {
    const float f2 = f * f, f3 = f2 * f;
    w[0] = -0.5f * f3 + f2 - 0.5f * f;
    w[1] = 1.5f * f3 - 2.5f * f2 + 1.0f;
    w[2] = -1.5f * f3 + 2.0f * f2 + 0.5f * f;
    w[3] = 0.5f * f3 - 0.5f * f2;
}

inline bool compared(uint32_t function, float reference, float texel) {
    switch (function) {
    case 1: return reference < texel;
    case 2: return reference == texel;
    case 3: return reference <= texel;
    case 4: return reference > texel;
    case 5: return reference != texel;
    case 6: return reference >= texel;
    case 7: return true;
    default: return false;
    }
}
void compareWith(const SamplerDesc& s, const f32* reference, uint32_t texels[4][kLanes]) {
    f32* t = reinterpret_cast<f32*>(texels[0]);
    LANES t[i] = compared(s.compareFunction, __builtin_fminf(__builtin_fmaxf(reference[i], 0.0f), 1.0f), t[i]) ? 1.0f : 0.0f;
}

// the lanes of MASK at LEVEL, filtered as FILTER says (0 nearest, 1 linear, 2 bicubic), added by WEIGHT (nullptr: 1, and then written)
void level(const Fetch& f, const Coordinates& c, const uint32_t* lv, uint32_t filter, const uint32_t* const offset[3], const f32* reference, uint32_t mask,
           uint32_t out[4][kLanes]) {
    const TextureView& t = f.t;
    const bool deep = t.type == TextureType::k3D, flat = t.type == TextureType::k1D || t.type == TextureType::k1DArray;
    float u[kLanes], v[kLanes], w[kLanes];
    const float unit = f.s.normalizedCoordinates ? 1.0f : 0.0f;
    if (t.levels == 1) {
        const float W = unit != 0.0f ? float(t.level[0].width) : 1.0f, H = unit != 0.0f ? float(t.level[0].height) : 1.0f, Z = unit != 0.0f ? float(t.depth) : 1.0f;
        LANES u[i] = c.s[i] * W, v[i] = c.t[i] * H, w[i] = c.r[i] * Z;
    } else {
        LANES {
            const TextureLevel& L = t.level[lv[i]];
            u[i] = c.s[i] * float(L.width), v[i] = c.t[i] * float(L.height), w[i] = c.r[i] * float(t.depth);
        }
    }
    // (a coordinate past what an int holds, or no number, is a texel at the edge of nowhere: brought in first)
    auto whole = [](float x) { return __builtin_fminf(__builtin_fmaxf(x, -1.0e9f), 1.0e9f); };
    int32_t ox[kLanes] = {}, oy[kLanes] = {}, oz[kLanes] = {};
    if (offset[0]) memcpy(ox, offset[0], sizeof ox);
    if (offset[1]) memcpy(oy, offset[1], sizeof oy);
    if (offset[2]) memcpy(oz, offset[2], sizeof oz);
    uint64_t at[kLanes] = {};
    uint32_t outside = 0, texels[4][kLanes];
    int32_t x[kLanes], y[kLanes], z[kLanes];
    if (filter == 0) {
        LANES x[i] = int32_t(__builtin_floorf(whole(u[i]))) + ox[i];
        LANES y[i] = flat ? 0 : int32_t(__builtin_floorf(whole(v[i]))) + oy[i];
        LANES z[i] = int32_t(__builtin_floorf(whole(w[i]))) + oz[i];
        place(f, lv, x, y, z, c.layer, mask, at, &outside);
        texelsAt(f, at, mask, outside, out);
        if (reference != nullptr) compareWith(f.s, reference, out);
        return;
    }
    float fx[kLanes], fy[kLanes], fz[kLanes];
    LANES {
        float a = whole(u[i] - 0.5f), b = flat ? 0.0f : whole(v[i] - 0.5f), d = deep ? whole(w[i] - 0.5f) : 0.0f;
        if (filter == 1) {
            fx[i] = between(&a), fy[i] = between(&b), fz[i] = between(&d);
            x[i] = int32_t(a) + ox[i], y[i] = flat ? 0 : int32_t(b) + oy[i], z[i] = deep ? int32_t(d) + oz[i] : 0;
            continue;
        }
        const float fa = __builtin_floorf(a), fb = __builtin_floorf(b), fd = __builtin_floorf(d);
        x[i] = int32_t(fa) + ox[i], y[i] = flat ? 0 : int32_t(fb) + oy[i], z[i] = deep ? int32_t(fd) + oz[i] : 0;
        fx[i] = a - fa, fy[i] = b - fb, fz[i] = d - fd;
    }
    const int32_t taps = filter == 2 ? 4 : 2, from = filter == 2 ? -1 : 0;
    bool first = true;
    for (int32_t k = 0; k < (deep ? taps : 1); k++) {
        for (int32_t j = 0; j < (flat ? 1 : taps); j++) {
            for (int32_t h = 0; h < taps; h++) {
                int32_t xx[kLanes], yy[kLanes], zz[kLanes];
                float weight[kLanes];
                LANES xx[i] = x[i] + h + from, yy[i] = flat ? 0 : y[i] + j + from, zz[i] = deep ? z[i] + k + from : 0;
                if (filter == 2) {
                    LANES {
                        float a[4], b[4], d[4];
                        cubic(fx[i], a), cubic(fy[i], b), cubic(fz[i], d);
                        weight[i] = a[h] * (flat ? 1.0f : b[j]) * (deep ? d[k] : 1.0f);
                    }
                } else {
                    LANES weight[i] = (h ? fx[i] : 1.0f - fx[i]) * (j ? fy[i] : flat ? 1.0f : 1.0f - fy[i]) * (k ? fz[i] : deep ? 1.0f - fz[i] : 1.0f);
                }
                const int32_t* slices = c.layer;
                int32_t over[kLanes];
                if (f.cube) {
                    memcpy(over, c.layer, sizeof over);
                    overTheEdge(t, lv, mask, xx, yy, over);
                    slices = over;
                }
                place(f, lv, xx, yy, zz, slices, mask, at, &outside);
                texelsAt(f, at, mask, outside, texels);
                if (reference != nullptr) compareWith(f.s, reference, texels);
                blend(out, texels, weight, first);
                first = false;
            }
        }
    }
}

// the level of detail of each lane from how the coordinates change a pixel across and a pixel down, in texels of level 0
void lodOf(const TextureView& t, const float* const d[6], float* lod) {
    const float W = float(t.level[0].width), H = float(t.level[0].height), Z = float(t.depth);
    const bool deep = t.type == TextureType::k3D;
    LANES {
        const float ax = d[0][i] * W, ay = d[1][i] * H, az = deep ? d[2][i] * Z : 0.0f;
        const float bx = d[3][i] * W, by = d[4][i] * H, bz = deep ? d[5][i] * Z : 0.0f;
        const float r = std::max(ax * ax + ay * ay + az * az, bx * bx + by * by + bz * bz);
        lod[i] = r > 0.0f ? 0.5f * log2f(r) : -127.0f;
    }
}
void quadDifferences(const float* v, float* dx, float* dy) {
    for (uint32_t q = 0; q < kLanes; q += 4) {
        dx[q] = dx[q + 1] = v[q + 1] - v[q];
        dx[q + 2] = dx[q + 3] = v[q + 3] - v[q + 2];
        dy[q] = dy[q + 2] = v[q + 2] - v[q];
        dy[q + 1] = dy[q + 3] = v[q + 3] - v[q + 1];
    }
}

// ...and of a cube, whose places are directions: D, how the direction changes, becomes how the place on the face each lane looks
// at does, as if the face went on past its edges. (From the places themselves, a quad over an edge had its pixels a whole face
// apart, and read the smallest level: a seam along every edge.)
void slopesOnFace(const uint32_t* const at[3], float d[6][kLanes]) {
    const f32 *x = reinterpret_cast<const f32*>(at[0]), *y = reinterpret_cast<const f32*>(at[1]), *z = reinterpret_cast<const f32*>(at[2]);
    LANES {
        const float v[3] = {x[i], y[i], z[i]}, ax = fabsf(v[0]), ay = fabsf(v[1]), az = fabsf(v[2]);
        const uint32_t major = ax >= ay && ax >= az ? 0 : ay >= az ? 1 : 2, one = major == 0 ? 2 : 0, two = major == 1 ? 2 : 1;
        const float m = fabsf(v[major]), sign = v[major] < 0.0f ? -1.0f : 1.0f, o = m > 0.0f ? 0.5f / (m * m) : 0.0f;
        for (uint32_t k = 0; k < 6; k += 3) {
            const float s = d[k + one][i], t = d[k + two][i], grows = sign * d[k + major][i];
            d[k][i] = (s * m - v[one] * grows) * o;
            d[k + 1][i] = (t * m - v[two] * grows) * o;
            d[k + 2][i] = 0.0f;
        }
    }
}

void coordinatesOf(const TextureView& t, const uint32_t* x, const uint32_t* y, const uint32_t* z, const uint32_t* layer, uint32_t dim, Coordinates* c) {
    if (dim == kTexDimCube) return toFace(reinterpret_cast<const f32*>(x), reinterpret_cast<const f32*>(y), reinterpret_cast<const f32*>(z), layer, t.depth, c);
    memcpy(c->s, x, sizeof c->s);
    if (y != nullptr) memcpy(c->t, y, sizeof c->t);
    else memset(c->t, 0, sizeof c->t);
    if (z != nullptr) memcpy(c->r, z, sizeof c->r);
    else memset(c->r, 0, sizeof c->r);
    if (layer != nullptr) {
        const f32* l = reinterpret_cast<const f32*>(layer);
        LANES c->layer[i] = int32_t(std::min(std::max(0.0f, floorf(l[i] + 0.5f)), float(t.depth - 1)));
    } else {
        memset(c->layer, 0, sizeof c->layer);
    }
}

// how a quad's places change across it and down it: C's, or a cube's, which AT has as directions
void differencesOf(const uint32_t* const at[3], bool cube, const Coordinates& c, float d[6][kLanes]) {
    quadDifferences(cube ? reinterpret_cast<const f32*>(at[0]) : c.s, d[0], d[3]);
    quadDifferences(cube ? reinterpret_cast<const f32*>(at[1]) : c.t, d[1], d[4]);
    quadDifferences(cube ? reinterpret_cast<const f32*>(at[2]) : c.r, d[2], d[5]);
    if (cube) slopesOnFace(at, d);
}

// a lane's texel by its own whole coordinates; outside the texture: zero
void fetch(const TextureView& t, const uint32_t* x, const uint32_t* y, const uint32_t* z, const uint32_t* layer, const uint32_t* lod, const uint32_t* smp, uint32_t mask,
           uint32_t out[4][kLanes]) {
    uint64_t at[kLanes] = {};
    uint32_t in = 0;
    const bool deep = t.type == TextureType::k3D;
    for (uint32_t m = mask; m != 0; m &= m - 1) {
        const uint32_t i = uint32_t(__builtin_ctz(m));
        const uint32_t l = lod ? lod[i] : 0;
        if (l >= t.levels) continue;
        const TextureLevel& L = t.level[l];
        const uint32_t u = x[i], v = y ? y[i] : 0, slice = deep ? (z ? z[i] : 0) : layer ? layer[i] : 0, s = smp ? smp[i] : 0;
        if (u >= L.width || v >= L.height || slice >= t.depth || s >= t.samples) continue;
        in |= 1u << i;
        at[i] = L.offset + uint64_t(slice) * t.sliceBytes + uint64_t(v) * L.pitch + (uint64_t(u) * t.samples + s) * t.bytesPerPixel;
    }
    if (t.format == PixelFormat::kYCbCr8_420_2P) {
        uint32_t c[4][kLanes];
        uint64_t second[kLanes] = {};
        LANES if (in >> i & 1) second[i] = uint64_t(y ? y[i] / 2 : 0) * t.chromaPitch + uint64_t(x[i] / 2) * 2;
        decodeTexels(PixelFormat::kR8Unorm, t.data, at, in, out);
        decodeTexels(PixelFormat::kRG8Unorm, t.chroma, second, in, c);
        memcpy(out[1], c[0], sizeof c[0]);
        memcpy(out[2], c[1], sizeof c[1]);
    } else {
        decodeTexels(t.format, t.data, at, in, out);
    }
    if (in != ~0u) {
        for (uint32_t c = 0; c < 4; c++) LANES out[c][i] = in >> i & 1 ? out[c][i] : 0;
    }
    applySwizzle(t, mask, integerFormat(t.format), out);
}

}  // namespace

void sampleLod(const TextureView& t, const SamplerDesc& s, const uint32_t* const at[3], uint32_t flags, uint32_t mask, uint32_t out[2][kLanes]) {
    (void)mask;
    memset(out, 0, 8 * kLanes);
    if (t.data == nullptr || at[0] == nullptr) return;
    Coordinates c;
    coordinatesOf(t, at[0], at[1], at[2], nullptr, flags >> kTexDimShift & 7, &c);
    float d[6][kLanes], lod[kLanes];
    differencesOf(at, (flags >> kTexDimShift & 7) == kTexDimCube, c, d);
    const float* const p[6] = {d[0], d[1], d[2], d[3], d[4], d[5]};
    lodOf(t, p, lod);
    f32 *clamped = reinterpret_cast<f32*>(out[0]), *raw = reinterpret_cast<f32*>(out[1]);
    LANES raw[i] = lod[i], clamped[i] = __builtin_fminf(__builtin_fmaxf(__builtin_fmaxf(lod[i], s.lodMinClamp), 0.0f), std::min(s.lodMaxClamp, float(t.levels - 1)));
}

namespace {
// What most of a screen is made of: one level of an 8-bit texture, nearest or linear, every texel inside it (or held to its
// edge). The same arithmetic as level()'s, with the four texels of a lane read as words and no address worked out twice.
// false, and nothing done, for anything else.
bool sampleBytes(const TextureView& t, const SamplerDesc& s, const Coordinates& c, uint32_t mask, uint32_t out[4][kLanes]) {
    using P = PixelFormat;
    const bool bgra = t.format == P::kBGRA8Unorm, one = t.format == P::kR8Unorm || t.format == P::kA8Unorm, halves = t.format == P::kRGBA16Float;
    if (!bgra && !one && !halves && t.format != P::kRGBA8Unorm) return false;
    const TextureLevel& L = t.level[0];
    const float W = s.normalizedCoordinates ? float(L.width) : 1.0f, H = s.normalizedCoordinates ? float(L.height) : 1.0f;
    const int32_t right = int32_t(L.width) - 1, bottom = int32_t(L.height) - 1;
    const bool linear = s.minFilter == 1;
    float fx[kLanes], fy[kLanes];
    int32_t x0[kLanes], y0[kLanes], x1[kLanes], y1[kLanes];
    if (linear) {
        LANES {
            // (in two steps, as level() has it: in one the product is not rounded, and the texel beside is taken once in a while)
            float u = c.s[i] * W, v = c.t[i] * H;
            u = __builtin_fminf(__builtin_fmaxf(u - 0.5f, -1.0e9f), 1.0e9f), v = __builtin_fminf(__builtin_fmaxf(v - 0.5f, -1.0e9f), 1.0e9f);
            fx[i] = between(&u), fy[i] = between(&v);
            x0[i] = int32_t(u), y0[i] = int32_t(v);
        }
    } else {
        LANES {
            x0[i] = int32_t(__builtin_floorf(__builtin_fminf(__builtin_fmaxf(c.s[i] * W, -1.0e9f), 1.0e9f)));
            y0[i] = int32_t(__builtin_floorf(__builtin_fminf(__builtin_fmaxf(c.t[i] * H, -1.0e9f), 1.0e9f)));
        }
    }
    LANES x1[i] = x0[i] + 1, y1[i] = y0[i] + 1;
    bool whole = true;   // each lane right on a texel: a layer drawn at its own size
    if (linear) {
        uint32_t some = 0;
        LANES some |= bitsOf(fx[i]) | bitsOf(fy[i]);
        whole = some == 0;
    }
    // (a lane of no interest may stand anywhere: what it reads is held to the texture below. A texel whose share is nothing
    // counts as read all the same, for the border's sake)
    int32_t past = 0;
    if (s.sAddress != 0) {
        LANES past |= (mask >> i & 1 ? -1 : 0) & (x0[i] | (right - (linear ? x1[i] : x0[i])));
    }
    if (s.tAddress != 0) {
        LANES past |= (mask >> i & 1 ? -1 : 0) & (y0[i] | (bottom - (linear ? y1[i] : y0[i])));
    }
    if (past < 0) return false;

    if (halves) {        // (what a blur is made of: CoreAnimation's are passes over RGBA16Float)
        auto held = [](int32_t v, int32_t most) { return v < 0 ? 0 : v > most ? most : v; };
        LANES x0[i] = held(x0[i], right), x1[i] = held(x1[i], right), y0[i] = held(y0[i], bottom), y1[i] = held(y1[i], bottom);
        uint16_t raw[4][4][kLanes];      // texel, channel
        for (uint32_t i = 0; i < kLanes; i++) {
            const uint8_t* base = t.data + L.offset + uint64_t(uint32_t(c.layer[i])) * t.sliceBytes;
            const uint8_t *a = base + uint64_t(uint32_t(y0[i])) * L.pitch, *b = base + uint64_t(uint32_t(y1[i])) * L.pitch;
            const uint8_t* const from[4] = {a + uint64_t(uint32_t(x0[i])) * 8, a + uint64_t(uint32_t(x1[i])) * 8, b + uint64_t(uint32_t(x0[i])) * 8, b + uint64_t(uint32_t(x1[i])) * 8};
            for (uint32_t n = 0; n < (whole ? 1u : 4u); n++) {
                uint16_t v[4];
                memcpy(v, from[n], 8);
                raw[n][0][i] = v[0], raw[n][1][i] = v[1], raw[n][2][i] = v[2], raw[n][3][i] = v[3];
            }
        }
        float w00[kLanes], w10[kLanes], w01[kLanes], w11[kLanes];
        if (!whole) LANES w00[i] = (1.0f - fx[i]) * (1.0f - fy[i]), w10[i] = fx[i] * (1.0f - fy[i]), w01[i] = (1.0f - fx[i]) * fy[i], w11[i] = fx[i] * fy[i];
        for (uint32_t k = 0; k < 4; k++) {
            f32* __restrict o = reinterpret_cast<f32*>(out[k]);
            if (whole) {
                LANES o[i] = halfToFloat(raw[0][k][i]);
                continue;
            }
            LANES {
                float v = halfToFloat(raw[0][k][i]) * w00[i];
                v = __builtin_fmaf(halfToFloat(raw[1][k][i]), w10[i], v);
                v = __builtin_fmaf(halfToFloat(raw[2][k][i]), w01[i], v);
                v = __builtin_fmaf(halfToFloat(raw[3][k][i]), w11[i], v);
                o[i] = v;
            }
        }
        return true;
    }

    const uint32_t size = t.bytesPerPixel;
    uint32_t texel[4][kLanes];
    const uint8_t* const first = t.data + L.offset;
    bool rows = false;       // the lanes are a block of eight by four texels of one slice, as a block of pixels is
    if (whole && size == 4 && x0[0] >= 0 && y0[0] >= 0 && x0[0] + 7 <= right && y0[0] + 3 <= bottom) {
        alignas(64) static constexpr int32_t kX[kLanes] = {0, 1, 0, 1, 2, 3, 2, 3, 4, 5, 4, 5, 6, 7, 6, 7, 0, 1, 0, 1, 2, 3, 2, 3, 4, 5, 4, 5, 6, 7, 6, 7};
        alignas(64) static constexpr int32_t kY[kLanes] = {0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 2, 2, 3, 3, 2, 2, 3, 3, 2, 2, 3, 3, 2, 2, 3, 3};
        const int32_t x = x0[0], y = y0[0], slice = c.layer[0];
        int32_t other = 0;
        LANES other |= (x0[i] - x - kX[i]) | (y0[i] - y - kY[i]) | (c.layer[i] - slice);
        rows = other == 0;
        if (rows) {
            const uint8_t* at = first + uint64_t(uint32_t(slice)) * t.sliceBytes + uint64_t(uint32_t(y)) * L.pitch + uint64_t(uint32_t(x)) * 4;
            for (uint32_t j = 0; j < 4; j++) {
                for (uint32_t q = 0; q < 4; q++) memcpy(&texel[0][(j >> 1) * 16 + 4 * q + (j & 1) * 2], at + j * L.pitch + 8 * q, 8);
            }
        }
    }
    if (!rows) {
        auto held = [](int32_t v, int32_t most) { return v < 0 ? 0 : v > most ? most : v; };
        int32_t edge = 0;        // (below 0: some lane's texels do not lie side by side)
        LANES edge |= x0[i] | (right - x1[i]);
        LANES x0[i] = held(x0[i], right), x1[i] = held(x1[i], right), y0[i] = held(y0[i], bottom), y1[i] = held(y1[i], bottom);
        if (!whole && size == 4 && edge >= 0) {
            uint64_t two[2][kLanes];
            for (uint32_t i = 0; i < kLanes; i++) {
                const uint8_t* at = first + uint64_t(uint32_t(c.layer[i])) * t.sliceBytes + uint64_t(uint32_t(x0[i])) * 4;
                memcpy(&two[0][i], at + uint64_t(uint32_t(y0[i])) * L.pitch, 8);
                memcpy(&two[1][i], at + uint64_t(uint32_t(y1[i])) * L.pitch, 8);
            }
            for (uint32_t j = 0; j < 2; j++) LANES texel[2 * j][i] = uint32_t(two[j][i]), texel[2 * j + 1][i] = uint32_t(two[j][i] >> 32);
            rows = true;
        }
        for (uint32_t i = 0; i < kLanes && !rows; i++) {
            const uint8_t* base = first + uint64_t(uint32_t(c.layer[i])) * t.sliceBytes;
            const uint8_t *a = base + uint64_t(uint32_t(y0[i])) * L.pitch, *b = base + uint64_t(uint32_t(y1[i])) * L.pitch;
            if (one) {
                texel[0][i] = a[x0[i]];
                if (!whole) texel[1][i] = a[x1[i]], texel[2][i] = b[x0[i]], texel[3][i] = b[x1[i]];
                continue;
            }
            memcpy(&texel[0][i], a + uint32_t(x0[i]) * size, 4);
            if (whole) continue;
            memcpy(&texel[1][i], a + uint32_t(x1[i]) * size, 4);
            memcpy(&texel[2][i], b + uint32_t(x0[i]) * size, 4);
            memcpy(&texel[3][i], b + uint32_t(x1[i]) * size, 4);
        }
    }
    if (one) {
        const uint32_t holds = t.format == P::kA8Unorm ? 3 : 0;
        for (uint32_t k = 0; k < 4; k++) {
            if (k == holds) continue;
            const uint32_t v = k == 3 ? kOne : 0;
            LANES out[k][i] = v;
        }
    }
    float w00[kLanes], w10[kLanes], w01[kLanes], w11[kLanes];   // (level()'s weights, and its sum in its order)
    if (!whole) LANES w00[i] = (1.0f - fx[i]) * (1.0f - fy[i]), w10[i] = fx[i] * (1.0f - fy[i]), w01[i] = (1.0f - fx[i]) * fy[i], w11[i] = fx[i] * fy[i];
    for (uint32_t k = 0; k < 4; k++) {
        if (one && k != (t.format == P::kA8Unorm ? 3u : 0u)) continue;
        const uint32_t shift = one ? 0 : k == 3 ? 24 : 8 * (bgra ? 2 - k : k);
        f32* __restrict o = reinterpret_cast<f32*>(out[k]);
        if (whole) {
            LANES o[i] = float(int32_t(texel[0][i] >> shift & 0xff)) * (1.0f / 255.0f);
            continue;
        }
        LANES {
            const float a = float(int32_t(texel[0][i] >> shift & 0xff)) * (1.0f / 255.0f), b = float(int32_t(texel[1][i] >> shift & 0xff)) * (1.0f / 255.0f);
            const float d = float(int32_t(texel[2][i] >> shift & 0xff)) * (1.0f / 255.0f), e = float(int32_t(texel[3][i] >> shift & 0xff)) * (1.0f / 255.0f);
            float v = a * w00[i];
            v = __builtin_fmaf(b, w10[i], v);
            v = __builtin_fmaf(d, w01[i], v);
            v = __builtin_fmaf(e, w11[i], v);
            o[i] = v;
        }
    }
    return true;
}
}  // namespace

void sample(const TextureView& t, const SamplerDesc& given, const TexCall& call, uint32_t mask, uint32_t out[4][kLanes]) {
    const uint32_t op = call.flags & kTexOpMask, dim = call.flags >> kTexDimShift & 7;
    SamplerDesc s = given;
    if (dim == kTexDimCube) s.sAddress = s.tAddress = 0;   // a face ends at its edge, whatever the address mode says
    if (t.data == nullptr) {
        memset(out, 0, 16 * kLanes);
        return;
    }
    if (op == kTexFetch || op == kTexFetchMs) {
        uint32_t moved[3][kLanes];
        const uint32_t* at[3] = {call.x, call.y, call.z};
        for (uint32_t k = 0; k < 3; k++) {
            if (call.offset[k] == nullptr || at[k] == nullptr) continue;
            LANES moved[k][i] = at[k][i] + call.offset[k][i];
            at[k] = moved[k];
        }
        return fetch(t, at[0], at[1], at[2], call.layer, op == kTexFetch ? call.lod : nullptr, op == kTexFetchMs ? call.sample : nullptr, mask, out);
    }
    if (t.format == PixelFormat::kYCbCr8_420_2P) {
        // each plane sampled as the texture it is, the second at half the size: the chroma reconstructed by the same filter
        TextureView luma = t, chroma = t;
        luma.format = PixelFormat::kR8Unorm;
        luma.chroma = nullptr;
        chroma.format = PixelFormat::kRG8Unorm;
        chroma.data = const_cast<uint8_t*>(t.chroma);
        chroma.chroma = nullptr;
        chroma.bytesPerPixel = 2;
        chroma.width = (t.width + 1) / 2, chroma.height = (t.height + 1) / 2;
        chroma.level[0] = {0, t.chromaPitch, chroma.width, chroma.height};
        const uint8_t plain[4] = {2, 3, 4, 5};
        memcpy(luma.swizzle, plain, 4);
        memcpy(chroma.swizzle, plain, 4);
        uint32_t c[4][kLanes];
        TexCall second = call;
        uint32_t half[2][kLanes];
        if (!s.normalizedCoordinates) {
            const f32 *x = reinterpret_cast<const f32*>(call.x), *y = reinterpret_cast<const f32*>(call.y);
            LANES half[0][i] = bitsOf(x[i] * 0.5f), half[1][i] = y ? bitsOf(y[i] * 0.5f) : 0;
            second.x = half[0], second.y = half[1];
        }
        sample(luma, s, call, mask, out);
        sample(chroma, s, second, mask, c);
        memcpy(out[1], c[0], sizeof c[0]);
        memcpy(out[2], c[1], sizeof c[1]);
        LANES out[3][i] = kOne;
        return applySwizzle(t, mask, false, out);
    }

    Coordinates c;
    coordinatesOf(t, call.x, call.y, dim == kTexDim3D || dim == kTexDimCube ? call.z : nullptr, call.layer, dim, &c);
    const bool shadow = (call.flags & kTexShadow) != 0 && call.reference != nullptr;
    if (op < kTexFetch && t.levels == 1 && s.minFilter == s.magFilter && s.minFilter < 2 && dim == kTexDim2D && !shadow && call.offset[0] == nullptr &&
        call.offset[1] == nullptr && shortWays() && sampleBytes(t, s, c, mask, out)) {
        return applySwizzle(t, mask, false, out);
    }
    Fetch f{t, s, {0, 0, 0, 0}, integerFormat(t.format), dim == kTexDimCube};
    if (s.borderColor != 0 && (s.sAddress == 5 || s.tAddress == 5 || s.rAddress == 5)) {
        const uint32_t one = f.integer ? 1 : kOne;
        if (s.borderColor == 2) f.border[0] = f.border[1] = f.border[2] = one;
        f.border[3] = one;
    } else if (!formatInfo(t.format)->hasAlpha) {
        f.border[3] = f.integer ? 1 : kOne;   // "opaque zero without" alpha (MTLSampler.h)
    }
    const f32* reference = shadow ? reinterpret_cast<const f32*>(call.reference) : nullptr;
    const uint32_t zero[kLanes] = {};

    if (op == kTexGather) {
        // the four texels a linear filter would read, one component of each: (0, 1), (1, 1), (1, 0), (0, 0)
        const uint32_t component = call.flags >> kTexComponentShift & 3;
        const TextureLevel& L = t.level[0];
        const float W = s.normalizedCoordinates ? float(L.width) : 1.0f, H = s.normalizedCoordinates ? float(L.height) : 1.0f;
        static const int32_t kAt[4][2] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
        for (uint32_t k = 0; k < 4; k++) {
            int32_t x[kLanes], y[kLanes];
            LANES {
                x[i] = int32_t(floorf(std::min(std::max(c.s[i] * W - 0.5f, -1.0e9f), 1.0e9f))) + kAt[k][0] + (call.offset[0] ? int32_t(call.offset[0][i]) : 0);
                y[i] = int32_t(floorf(std::min(std::max(c.t[i] * H - 0.5f, -1.0e9f), 1.0e9f))) + kAt[k][1] + (call.offset[1] ? int32_t(call.offset[1][i]) : 0);
            }
            uint64_t at[kLanes] = {};
            uint32_t outside, texels[4][kLanes];
            place(f, zero, x, y, c.layer, c.layer, mask, at, &outside);
            texelsAt(f, at, mask, outside, texels);
            if (reference != nullptr) compareWith(s, reference, texels);
            else applySwizzle(t, mask, f.integer, texels);
            memcpy(out[k], texels[reference != nullptr ? 0 : component], sizeof texels[0]);
        }
        return;
    }

    // Which levels, and whether the texture is being made larger or smaller: only where that can matter
    const bool mips = t.levels > 1 && s.mipFilter != 0;
    const bool levelsMatter = mips || s.minFilter != s.magFilter;
    float lod[kLanes] = {};
    if (levelsMatter) {
        if (op == kTexLevel) {
            if (call.lod != nullptr) memcpy(lod, call.lod, sizeof lod);
        } else {
            float d[6][kLanes];
            const uint32_t* const place[3] = {call.x, call.y, call.z};
            if (op == kTexGrad) {
                for (uint32_t k = 0; k < 3; k++) {
                    if (call.dx[k]) memcpy(d[k], call.dx[k], sizeof d[k]);
                    else memset(d[k], 0, sizeof d[k]);
                    if (call.dy[k]) memcpy(d[3 + k], call.dy[k], sizeof d[k]);
                    else memset(d[3 + k], 0, sizeof d[k]);
                }
                if (f.cube) slopesOnFace(place, d);
            } else {
                differencesOf(place, f.cube, c, d);
            }
            if (!s.normalizedCoordinates) {
                for (uint32_t k = 0; k < 6; k++) {
                    const float o = 1.0f / float(k % 3 == 0 ? t.width : k % 3 == 1 ? t.height : t.depth);
                    LANES d[k][i] *= o;
                }
            }
            const float* const p[6] = {d[0], d[1], d[2], d[3], d[4], d[5]};
            lodOf(t, p, lod);
            if (op == kTexBias && call.lod != nullptr) {
                const f32* b = reinterpret_cast<const f32*>(call.lod);
                LANES lod[i] += b[i];
            }
        }
        // (one that is no number is the first: as it was it went on to be made a whole one, which is nothing C++ defines)
        LANES lod[i] = __builtin_fminf(__builtin_fmaxf(lod[i], s.lodMinClamp), s.lodMaxClamp);
    }
    uint32_t smaller = 0;   // the lanes filtered by minFilter
    LANES smaller |= uint32_t(lod[i] > 0.0f) << i;
    smaller &= mask;
    const uint32_t larger = mask & ~smaller;

    auto filtered = [&](const uint32_t* lv, uint32_t lanes, uint32_t into[4][kLanes]) {
        const uint32_t mag = f.integer ? 0 : s.magFilter, min = f.integer ? 0 : s.minFilter;
        if (mag == min || (lanes & larger) == 0 || (lanes & smaller) == 0) {
            return level(f, c, lv, (lanes & smaller) != 0 ? min : mag, call.offset, reference, lanes, into);
        }
        uint32_t other[4][kLanes];
        level(f, c, lv, mag, call.offset, reference, lanes & larger, into);
        level(f, c, lv, min, call.offset, reference, lanes & smaller, other);
        for (uint32_t k = 0; k < 4; k++) LANES into[k][i] = smaller >> i & 1 ? other[k][i] : into[k][i];
    };

    if (!mips) {
        // one level: the first, or with no mip filter the one lodMinClamp names
        uint32_t lv[kLanes];
        const uint32_t base = t.levels > 1 && s.lodMinClamp >= 1.0f ? std::min(uint32_t(s.lodMinClamp), t.levels - 1) : 0;
        LANES lv[i] = base;
        filtered(lv, mask, out);
    } else {
        uint32_t lv[kLanes];
        const float most = float(t.levels - 1);
        if (s.mipFilter == 1) {
            LANES lv[i] = uint32_t(std::min(std::max(__builtin_ceilf(lod[i] - 0.5f), 0.0f), most));
            filtered(lv, mask, out);
        } else {
            float part[kLanes];
            uint32_t between = 0;
            LANES {
                const float l = std::min(std::max(lod[i], 0.0f), most), whole = __builtin_floorf(l);
                lv[i] = uint32_t(whole);
                part[i] = l - whole;
                between |= uint32_t(part[i] > 0.0f) << i;
            }
            filtered(lv, mask, out);
            between &= mask;
            if (between != 0 && !f.integer) {
                uint32_t next[kLanes], other[4][kLanes];
                LANES next[i] = std::min(lv[i] + 1, t.levels - 1);
                filtered(next, between, other);
                for (uint32_t k = 0; k < 4; k++) {
                    f32 *o = reinterpret_cast<f32*>(out[k]), *p = reinterpret_cast<f32*>(other[k]);
                    LANES if (between >> i & 1) o[i] += (p[i] - o[i]) * part[i];
                }
            }
        }
    }
    if (call.flags & kTexShadow) {
        LANES out[1][i] = out[0][i], out[2][i] = out[0][i], out[3][i] = out[0][i];
        return;
    }
    applySwizzle(t, mask, f.integer, out);
}

void imageLoad(const TextureView& t, const uint32_t* x, const uint32_t* y, const uint32_t* z, const uint32_t* smp, uint32_t mask, uint32_t out[4][kLanes]) {
    if (t.data == nullptr) {
        memset(out, 0, 16 * kLanes);
        return;
    }
    if (t.type == TextureType::k1DArray) return fetch(t, x, nullptr, nullptr, y, nullptr, smp, mask, out);
    const bool deep = t.type == TextureType::k3D, layers = t.depth > 1 && !deep;
    fetch(t, x, t.type == TextureType::k1D ? nullptr : y, deep ? z : nullptr, layers ? z : nullptr, nullptr, smp, mask, out);
}

void imageStore(const TextureView& t, const uint32_t* x, const uint32_t* y, const uint32_t* z, uint32_t mask, const uint32_t in[4][kLanes]) {
    if (t.data == nullptr) return;
    uint64_t at[kLanes] = {};
    uint32_t inside = 0;
    const TextureLevel& L = t.level[0];
    for (uint32_t m = mask; m != 0; m &= m - 1) {
        const uint32_t i = uint32_t(__builtin_ctz(m));
        uint32_t u = x[i], v = y ? y[i] : 0, w = z ? z[i] : 0;
        if (t.type == TextureType::k1DArray) w = v, v = 0;
        if (t.type == TextureType::k1D) v = 0, w = 0;
        if (t.depth == 1 && t.type != TextureType::k3D && t.type != TextureType::k2DArray) w = 0;
        if (u >= L.width || v >= L.height || w >= t.depth) continue;
        inside |= 1u << i;
        at[i] = L.offset + uint64_t(w) * t.sliceBytes + uint64_t(v) * L.pitch + uint64_t(u) * t.bytesPerPixel;
    }
    encodeTexels(t.format, t.data, at, inside, in);
}

bool decodeBlocks(PixelFormat, const uint8_t*, uint64_t, uint32_t, uint32_t, uint8_t*, uint64_t) { return false; }

}  // namespace arcturus::engine::cpu

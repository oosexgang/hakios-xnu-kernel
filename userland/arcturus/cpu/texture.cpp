// The formats of textures and targets in memory, as the processor reads and writes them: 32 texels at once, wherever each is,
// as four arrays (cpu.hpp). Which texels a program asks for is sample.cpp's.
//
// SPDX-License-Identifier: MIT
//
// The formats are the engine's (texture.hpp); one the processor does not read is refused by name where a texture of it is
// made, so nothing here meets it.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include "cpu/cpu.hpp"
#include "core/half.hpp"
#include "core/texel.hpp"

namespace arcturus::engine::cpu {

namespace {
using texel::bitsOf;

typedef float __attribute__((may_alias)) f32;

#define LANES for (uint32_t i = 0; i < kLanes; i++)

inline float floatOf(uint32_t u) {
    float f;
    memcpy(&f, &u, 4);
    return f;
}
constexpr uint32_t kOne = 0x3f800000u;

// the unsigned small floats of RG11B10Float: 5 bits of exponent and MANTISSA of fraction
float smallToFloat(uint32_t v, uint32_t mantissa) {
    const uint32_t e = v >> mantissa, m = v & ((1u << mantissa) - 1);
    if (e == 31) return m ? NAN : INFINITY;
    if (e == 0) return float(m) * (mantissa == 6 ? 9.5367431640625e-7f : 1.9073486328125e-6f);
    return floatOf((e + 112) << 23 | m << (23 - mantissa));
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
    const float c = __builtin_fminf(__builtin_fmaxf(v == v ? v : 0.0f, 0.0f), 1.0f);
    uint32_t i = t.guess[uint32_t(c * 4096.0f)];
    while (i < 255 && c >= t.edge[i]) i++;
    return i;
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
    case P::kR8Unorm: case P::kR8UnormSrgb: *c = {kUnorm, 1, 8, false}; return true;
    case P::kRG8Unorm: case P::kRG8UnormSrgb: *c = {kUnorm, 2, 8, false}; return true;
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
    constexpr uint32_t kMost = uint32_t(T(~T(0))), kMostSigned = kMost >> 1;
    for (uint32_t c = 0; c < N; c++) {
        uint32_t* __restrict d = out[c];
        f32* __restrict f = reinterpret_cast<f32*>(out[c]);
        const T* __restrict r = raw[c];
        switch (kind) {
        case kUnorm: LANES f[i] = texel::fraction<kMost>(float(r[i])); break;
        case kSnorm: LANES f[i] = __builtin_fmaxf(texel::fraction<kMostSigned>(float(S(r[i]))), -1.0f); break;
        case kUint: LANES d[i] = uint32_t(r[i]); break;
        case kSint: LANES d[i] = uint32_t(int32_t(S(r[i]))); break;
        default:
            if constexpr (sizeof(T) == 2) {
                LANES f[i] = half::toFloat(r[i]);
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
        case P::kA8Unorm: a = texel::fraction<255>(float(*p)); break;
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
    constexpr uint32_t kMost = uint32_t(T(~T(0))), kMostSigned = kMost >> 1;
    for (uint32_t c = 0; c < N; c++) {
        const uint32_t* __restrict s = in[c];
        const f32* __restrict f = reinterpret_cast<const f32*>(in[c]);
        T* __restrict r = raw[c];
        constexpr uint32_t kMax = sizeof(T) == 4 ? ~0u : (1u << (8 * sizeof(T) % 32)) - 1;
        switch (kind) {
        case kUnorm: LANES r[i] = T(texel::unorm(f[i], float(kMost))); break;
        case kSnorm: LANES r[i] = T(texel::snorm(f[i], float(kMostSigned))); break;
        case kUint: LANES r[i] = T(std::min(s[i], kMax)); break;
        case kSint: LANES r[i] = T(std::max(std::min(int32_t(s[i]), int32_t(kMax >> 1)), int32_t(~(kMax >> 1)))); break;
        default:
            if constexpr (sizeof(T) == 2) {
                LANES r[i] = T(texel::halfToward0(f[i]));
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

// rows of a block of eight by four RGBA16Float pixels PITCH apart, in the order of the lanes (cpu/render.cpp's kX and kY)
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
        LANES f[i] = half::toFloat(raw[c][i]);
    }
}
void storeHalves(uint8_t* at, uint64_t pitch, const uint32_t in[4][kLanes]) {
    uint16_t raw[4][kLanes];
    for (uint32_t c = 0; c < 4; c++) {
        const f32* __restrict f = reinterpret_cast<const f32*>(in[c]);
        LANES raw[c][i] = uint16_t(texel::halfToward0(f[i]));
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
    const bool curve = c.bits == 8 && c.kind == kUnorm && isSrgb(format);
    if (curve) {
        uint8_t raw[4][kLanes];
        if (c.channels == 1) gather<uint8_t, 1>(data, at, mask, raw);
        else if (c.channels == 2) gather<uint8_t, 2>(data, at, mask, raw);
        else gather<uint8_t, 4>(data, at, mask, raw);
        const float* t = srgb().toLinear;
        for (uint32_t k = 0; k < std::min<uint32_t>(c.channels, 3); k++) {
            f32* o = reinterpret_cast<f32*>(out[c.bgra ? 2 - k : k]);
            LANES o[i] = t[raw[k][i]];
        }
        if (c.channels == 4) {
            f32* a = reinterpret_cast<f32*>(out[3]);
            LANES a[i] = texel::fraction<255>(float(raw[3][i]));
        }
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
        const bool curve = c.bits == 8 && c.kind == kUnorm && isSrgb(format);
        if (c.bgra || curve || !hasAlpha(format)) {
            for (uint32_t k = 0; k < 4; k++) memcpy(turned[c.bgra && k < 3 ? 2 - k : k], in[k], sizeof turned[k]);
            if (c.bgra) channels = (channels & 10) | (channels >> 2 & 1) | (channels & 1) << 2;
            if (curve) {
                for (uint32_t k = 0; k < 3; k++) {
                    for (uint32_t m = mask; m != 0; m &= m - 1) {
                        const uint32_t i = uint32_t(__builtin_ctz(m));
                        turned[k][i] = bitsOf(texel::fraction<255>(float(toSrgb(floatOf(turned[k][i])))));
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
        case P::kA8Unorm: *p = uint8_t(texel::unorm(a, 255.0f)); break;
        case P::kB5G6R5Unorm: h = uint16_t(texel::unorm(b, 31) | texel::unorm(g, 63) << 5 | texel::unorm(r, 31) << 11); memcpy(p, &h, 2); break;
        case P::kBGR5A1Unorm: h = uint16_t(texel::unorm(b, 31) | texel::unorm(g, 31) << 5 | texel::unorm(r, 31) << 10 | texel::unorm(a, 1) << 15); memcpy(p, &h, 2); break;
        case P::kRG11B10Float: w = texel::smallToward0(r, 6) | texel::smallToward0(g, 6) << 11 | texel::smallToward0(b, 5) << 22; memcpy(p, &w, 4); break;
        default:
            if (format == P::kBGR10A2Unorm) std::swap(r, b);
            w = texel::unorm(r, 1023) | texel::unorm(g, 1023) << 10 | texel::unorm(b, 1023) << 20 | texel::unorm(a, 3) << 30;
            memcpy(p, &w, 4);
            break;
        }
    }
}

void describe(TextureView* v) {
    using P = PixelFormat;
    Codec c;
    v->integer = codecOf(v->format, &c) && (c.kind == kUint || c.kind == kSint);
    v->alpha = formatInfo(v->format)->hasAlpha;
    v->plain = v->format == P::kRGBA8Unorm ? Plain::kRgba : v->format == P::kBGRA8Unorm ? Plain::kBgra : v->format == P::kR8Unorm ? Plain::kRed : v->format == P::kA8Unorm ? Plain::kAlpha
             : v->format == P::kRGBA16Float ? Plain::kHalves : v->format == P::kYCbCr8_420_2P ? Plain::kPlanes : Plain::kNone;
    if (v->plain != Plain::kPlanes && !shortWays()) v->plain = Plain::kNone;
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
    describe(&v);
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

bool decodeBlocks(PixelFormat, const uint8_t*, uint64_t, uint32_t, uint32_t, uint8_t*, uint64_t) { return false; }

}  // namespace arcturus::engine::cpu

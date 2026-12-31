// The processor's texture unit (cpu/sample.cpp) by itself: which level of a texture is read, and what a comparison says.
//
// SPDX-License-Identifier: MIT
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

#include "cpu/cpu.hpp"
#include "core/texture.hpp"
#include "test.hpp"

using namespace arcturus::engine;
using cpu::kLanes;

namespace {

struct Lanes {
    uint32_t v[kLanes] = {};
    void set(uint32_t i, float f) { memcpy(&v[i], &f, 4); }
    float at(uint32_t i) const {
        float f;
        memcpy(&f, &v[i], 4);
        return f;
    }
    void all(float f) {
        for (uint32_t i = 0; i < kLanes; i++) set(i, f);
    }
};

// SIZE texels a side in R8, every level down to 1; each texel of a level holds the level's number
struct Levels {
    std::vector<uint8_t> bytes;
    cpu::TextureView view;
    Levels(TextureType type, uint32_t size, uint32_t slices) {
        view.format = PixelFormat::kR8Unorm, view.type = type, view.bytesPerPixel = 1;
        view.width = view.height = size, view.depth = slices, view.levels = 0;
        uint64_t at = 0;
        for (uint32_t s = size; s != 0; s /= 2) {
            view.level[view.levels].offset = at, view.level[view.levels].pitch = s;
            view.level[view.levels].width = view.level[view.levels].height = s;
            view.levels++;
            at += uint64_t(s) * s;
        }
        view.sliceBytes = at;
        for (uint32_t z = 0; z < slices; z++) {
            for (uint32_t l = 0; l < view.levels; l++) bytes.insert(bytes.end(), size_t(view.level[l].width) * view.level[l].width, uint8_t(l));
        }
        view.data = bytes.data();
        cpu::describe(&view);
    }
};
float levelRead(const uint32_t out[4][kLanes], uint32_t lane) {
    float f;
    memcpy(&f, &out[0][lane], 4);
    return std::rint(f * 255.0f);
}
uint32_t flagsOf(uint32_t op, uint32_t dim) { return op | dim << cpu::kTexDimShift; }

SamplerDesc nearestLevel() {
    SamplerDesc s;
    s.mipFilter = 1;
    return s;
}

}  // namespace

// A quad whose pixels look at two faces of a cube: they are a texel apart on it, though the places on the faces are not.
TEST(processor_reads_a_cube_at_its_edges_at_the_level_of_its_faces) {
    Levels cube(TextureType::kCube, 64, 6);
    // from the face of +X to that of +Z, to that of +Y, and in the middle of a face for comparison
    const float from[3][3] = {{1.0f, 0.1f, 1.0f}, {1.0f, 1.0f, 0.1f}, {1.0f, 0.1f, 0.2f}};
    for (const auto& d : from) {
        for (const uint32_t level : {0u, 2u}) {
            const float step = float(1u << level) / 32.0f;   // a face is two across and 64 texels
            Lanes x, y, z;
            for (uint32_t i = 0; i < kLanes; i++) {
                x.set(i, d[0]), y.set(i, d[1] + (float(i & 1) - 0.5f) * step), z.set(i, d[2] + (float(i >> 1 & 1) - 0.5f) * step);
            }
            cpu::TexCall c{};
            c.flags = flagsOf(cpu::kTexSample, kTexDimCube), c.x = x.v, c.y = y.v, c.z = z.v;
            uint32_t out[4][kLanes];
            cpu::sample(cube.view, nearestLevel(), c, ~0u, out);
            for (uint32_t i = 0; i < kLanes; i++) CHECK_EQ(levelRead(out, i), float(level));
            const uint32_t* const at[3] = {x.v, y.v, z.v};
            uint32_t lod[2][kLanes];
            cpu::sampleLod(cube.view, nearestLevel(), at, kTexDimCube << cpu::kTexDimShift, ~0u, lod);
            for (uint32_t i = 0; i < kLanes; i++) {
                float raw;
                memcpy(&raw, &lod[1][i], 4);
                CHECK(std::fabs(raw - float(level)) < 0.3f);
            }
        }
    }
}

// Gradients given for a cube are of the direction, which has no length of its own: twice as long and twice as steep is the same.
TEST(processor_takes_a_cubes_gradients_as_the_directions) {
    Levels cube(TextureType::kCube, 64, 6);
    for (const float length : {0.25f, 1.0f, 8.0f}) {
        for (uint32_t axis = 0; axis < 3; axis++) {
            for (const float sign : {1.0f, -1.0f}) {
                Lanes at[3], dx[3], dy[3];
                at[axis].all(sign * length);
                dx[(axis + 1) % 3].all(length * 4.0f / 32.0f);
                dy[(axis + 2) % 3].all(length * 4.0f / 32.0f);
                cpu::TexCall c{};
                c.flags = flagsOf(cpu::kTexGrad, kTexDimCube), c.x = at[0].v, c.y = at[1].v, c.z = at[2].v;
                for (uint32_t k = 0; k < 3; k++) c.dx[k] = dx[k].v, c.dy[k] = dy[k].v;
                uint32_t out[4][kLanes];
                cpu::sample(cube.view, nearestLevel(), c, ~0u, out);
                for (uint32_t i = 0; i < kLanes; i++) CHECK_EQ(levelRead(out, i), 2.0f);
            }
        }
    }
}

// A level that is no number, or past every level, is one of the texture's all the same.
TEST(processor_reads_a_level_that_is_no_number) {
    Levels t(TextureType::k2D, 16, 1);
    const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
    const float asked[4] = {nan, inf, -inf, 3.0f}, expected[4] = {0.0f, 4.0f, 0.0f, 3.0f};
    Lanes half, lod;
    half.all(0.5f);
    for (uint32_t i = 0; i < kLanes; i++) lod.set(i, asked[i & 3]);
    for (const uint32_t filter : {1u, 2u}) {
        SamplerDesc s;
        s.mipFilter = filter;
        cpu::TexCall c{};
        c.flags = flagsOf(cpu::kTexLevel, kTexDim2D), c.x = half.v, c.y = half.v, c.lod = lod.v;
        uint32_t out[4][kLanes];
        cpu::sample(t.view, s, c, ~0u, out);
        for (uint32_t i = 0; i < kLanes; i++) CHECK_EQ(levelRead(out, i), expected[i & 3]);
    }
}

// A program may read a texture as a kind it is not: what comes back is one of its texels, never memory past the last.
TEST(processor_reads_no_texel_past_a_textures_last) {
    using namespace cpu;
    uint8_t memory[4 + 8 * 4];
    memset(memory, 0xff, sizeof memory);
    memset(memory, 0, 4);
    TextureView t;
    t.data = memory, t.format = PixelFormat::kR8Unorm, t.bytesPerPixel = 1, t.sliceBytes = 4;
    t.width = t.height = 2, t.level[0].pitch = 2, t.level[0].width = t.level[0].height = 2;
    describe(&t);
    for (uint32_t face = 0; face < 6; face++) {
        Lanes d[3];
        for (uint32_t k = 0; k < 3; k++) d[k].all(k == face / 2 ? (face & 1 ? -1.0f : 1.0f) : 0.9f);
        for (const uint32_t op : {uint32_t(kTexSample), uint32_t(kTexGather)}) {
            for (const uint32_t filter : {0u, 1u}) {
                SamplerDesc s;
                s.minFilter = s.magFilter = filter;
                TexCall c{};
                c.flags = flagsOf(op, kTexDimCube), c.x = d[0].v, c.y = d[1].v, c.z = d[2].v;
                uint32_t out[4][kLanes];
                sample(t, s, c, ~0u, out);
                for (uint32_t i = 0; i < kLanes; i++) CHECK_EQ(levelRead(out, i), 0.0f);
            }
        }
    }
}

// Metal's sampler compares with Never unless it is told otherwise: nothing passes, and the depth itself is not the answer.
TEST(processor_compares_with_never) {
    float depth = 0.5f;
    cpu::TextureView t;
    t.data = reinterpret_cast<uint8_t*>(&depth), t.format = PixelFormat::kDepth32Float, t.sliceBytes = 4;
    t.level[0].pitch = 4, t.level[0].width = t.level[0].height = 1;
    cpu::describe(&t);
    Lanes half, reference;
    half.all(0.5f), reference.all(0.25f);
    for (uint32_t function = 0; function < 8; function++) {
        const float passes[8] = {0, 1, 0, 1, 0, 1, 0, 1};      // (0.25 against 0.5)
        SamplerDesc s;
        s.compareFunction = function;
        for (const uint32_t op : {uint32_t(cpu::kTexSample), uint32_t(cpu::kTexGather)}) {
            cpu::TexCall c{};
            c.flags = flagsOf(op, kTexDim2D) | cpu::kTexShadow, c.x = half.v, c.y = half.v, c.reference = reference.v;
            uint32_t out[4][kLanes];
            cpu::sample(t, s, c, ~0u, out);
            float f;
            memcpy(&f, &out[0][0], 4);
            CHECK_EQ(f, passes[function]);
        }
    }
}

// A slice past an array's last holds nothing, in an array of one slice as in one of two: a store there was dropped, and a
// load read slice 0.
TEST(processor_loads_nothing_past_an_arrays_last_slice) {
    for (const uint32_t slices : {1u, 2u}) {
        Levels t(TextureType::k2DArray, 2, slices);
        memset(t.bytes.data(), 0xff, t.bytes.size());
        Lanes x, y, z;
        for (uint32_t i = 0; i < kLanes; i++) z.v[i] = i;
        uint32_t out[4][kLanes];
        cpu::imageLoad(t.view, x.v, y.v, z.v, nullptr, ~0u, out);
        for (uint32_t i = 0; i < kLanes; i++) CHECK_EQ(levelRead(out, i), i < slices ? 255.0f : 0.0f);
    }
}

// What an M1 Pro's GPU leaves of these numbers in a half's texel, by a write and by a draw (tests/metal/texels.mm)
TEST(processor_cuts_halves_off_and_keeps_them_finite) {
    const struct {
        float value;
        uint16_t half;
    } known[] = {{0.5f, 0x3800}, {-0.0f, 0x8000}, {1.0f / 3, 0x3555}, {0.1f, 0x2e66}, {65504.0f, 0x7bff}, {65520.0f, 0x7bff}, {1e30f, 0x7bff}, {-1e30f, 0xfbff},
                 {INFINITY, 0x7c00}, {-INFINITY, 0xfc00}, {NAN, 0x7e00}, {6e-5f, 0x03ee}, {5.9604644775390625e-8f, 1}, {5.9e-8f, 0}, {1.7e-7f, 2}, {1e-40f, 0}};
    for (const auto& k : known) {
        uint32_t in[4][kLanes] = {}, bits;
        memcpy(&bits, &k.value, 4);
        for (auto& c : in) for (uint32_t& v : c) v = bits;
        uint16_t one = 0xaaaa, block[4 * 8 * 4] = {};
        const uint64_t at[kLanes] = {};
        cpu::encodeTexels(PixelFormat::kR16Float, reinterpret_cast<uint8_t*>(&one), at, 1, in);
        CHECK_EQ(one, k.half);
        cpu::storeHalves(reinterpret_cast<uint8_t*>(block), 64, in);   // (a drawn block's way)
        for (uint16_t h : block) CHECK_EQ(h, k.half);
    }
}

// A normalized texel is the float nearest to its fraction, so int(v * most) is what the texel holds, for every one there is;
// and written back it is itself. What is no number, a signalling one among them, is 0.
TEST(processor_normalizes_to_the_nearest_float) {
    const struct {
        PixelFormat format;
        int32_t most;
    } formats[] = {{PixelFormat::kR8Unorm, 255}, {PixelFormat::kR8Snorm, 127}, {PixelFormat::kR16Unorm, 65535}, {PixelFormat::kR16Snorm, 32767}};
    for (const auto& f : formats) {
        const bool wide = f.most > 255;
        uint32_t wrong = 0;
        for (uint32_t first = 0; first < (wide ? 65536u : 256u); first += kLanes) {
            uint16_t texels[kLanes] = {}, back[kLanes] = {};
            uint64_t at[kLanes];
            uint32_t v[4][kLanes];
            for (uint32_t i = 0; i < kLanes; i++) texels[i] = uint16_t(first + i), at[i] = 2 * i;
            cpu::decodeTexels(f.format, reinterpret_cast<const uint8_t*>(texels), at, ~0u, v);
            cpu::encodeTexels(f.format, reinterpret_cast<uint8_t*>(back), at, ~0u, v);
            for (uint32_t i = 0; i < kLanes; i++) {
                const int32_t held = f.most == 127 ? int8_t(texels[i]) : f.most == 32767 ? int16_t(texels[i]) : texels[i], n = std::max(held, -f.most);
                float got;
                memcpy(&got, &v[0][i], 4);
                wrong += got != float(double(n) / f.most) || int32_t(got * float(f.most)) != n;
                wrong += back[i] != (wide ? uint16_t(n) : uint8_t(n));
            }
        }
        CHECK_EQ(wrong, 0u);
        for (const uint32_t none : {0x7fc00000u, 0x7f800001u, 0xffc12345u}) {
            uint32_t in[4][kLanes];
            for (auto& c : in) for (uint32_t& x : c) x = none;
            uint16_t texel = 0xffff;
            const uint64_t at[kLanes] = {};
            cpu::encodeTexels(f.format, reinterpret_cast<uint8_t*>(&texel), at, 1, in);
            CHECK_EQ(texel, wide ? 0u : 0xff00u);
        }
    }
}

// The sRGB formats of one and of two channels hold what RGBA8Unorm_sRGB's first ones do, there and back, and read 0, 0, 1 after them.
TEST(processor_curves_one_and_two_channels_as_four) {
    uint32_t wrong = 0;
    for (uint32_t first = 0; first < 256; first += kLanes) {
        uint8_t four[kLanes][4], two[kLanes][2], one[kLanes];
        uint64_t at4[kLanes], at2[kLanes], at1[kLanes];
        for (uint32_t i = 0; i < kLanes; i++) {
            const uint8_t r = uint8_t(first + i), g = uint8_t(255 - r);
            four[i][0] = two[i][0] = one[i] = r, four[i][1] = two[i][1] = g, four[i][2] = 0, four[i][3] = 255;
            at4[i] = 4 * i, at2[i] = 2 * i, at1[i] = i;
        }
        uint32_t a[4][kLanes], b[4][kLanes], c[4][kLanes];
        cpu::decodeTexels(PixelFormat::kRGBA8UnormSrgb, four[0], at4, ~0u, a);
        cpu::decodeTexels(PixelFormat::kRG8UnormSrgb, two[0], at2, ~0u, b);
        cpu::decodeTexels(PixelFormat::kR8UnormSrgb, one, at1, ~0u, c);
        wrong += memcmp(a, b, sizeof a) != 0 || memcmp(a[0], c[0], sizeof a[0]) != 0 || memcmp(a[2], c[1], sizeof a[2]) != 0 || memcmp(a[2], c[2], sizeof a[2]) != 0 ||
                 memcmp(a[3], c[3], sizeof a[3]) != 0;
        uint8_t back2[kLanes][2] = {}, back1[kLanes] = {};
        cpu::encodeTexels(PixelFormat::kRG8UnormSrgb, back2[0], at2, ~0u, b);
        cpu::encodeTexels(PixelFormat::kR8UnormSrgb, back1, at1, ~0u, c);
        wrong += memcmp(two, back2, sizeof two) != 0 || memcmp(one, back1, sizeof one) != 0;
    }
    CHECK_EQ(wrong, 0u);
}

// RG11B10Float's components are cut off towards 0, as an Apple GPU cuts them (tests/metal/texels.mm): on either side of
// every value there is, by the smallest step a float has.
TEST(processor_cuts_the_short_floats_off) {
    const auto stored = [](float v) {
        uint32_t in[4][kLanes] = {}, word = 0;
        const uint64_t at[kLanes] = {};
        for (uint32_t c = 0; c < 4; c++) memcpy(&in[c][0], &v, 4);
        cpu::encodeTexels(PixelFormat::kRG11B10Float, reinterpret_cast<uint8_t*>(&word), at, 1, in);
        return word;
    };
    uint32_t wrong = 0;
    for (const uint32_t mantissa : {6u, 5u}) {
        const auto value = [mantissa](uint32_t v) {
            const int e = int(v >> mantissa), m = int(v & ((1u << mantissa) - 1)), one = 1 << mantissa;
            return e == 0 ? std::ldexp(float(m), -14 - int(mantissa)) : std::ldexp(float(one + m), e - 15 - int(mantissa));
        };
        const auto kept = [&](float v) { return mantissa == 6 ? stored(v) & 0x7ff : stored(v) >> 22; };
        const uint32_t last = (31u << mantissa) - 1;
        for (uint32_t v = 0; v < last; v++) {
            const float middle = (value(v) + value(v + 1)) / 2;     // (exact: a bit more than either has)
            wrong += kept(value(v)) != v;
            wrong += kept(std::nextafter(middle, 0.0f)) != v;
            wrong += kept(middle) != v;
            wrong += kept(std::nextafter(middle, INFINITY)) != v;
            wrong += kept(std::nextafter(value(v + 1), 0.0f)) != v;
        }
        CHECK_EQ(kept(value(last)), last);
        CHECK_EQ(kept(3.0e38f), last);
        CHECK_EQ(kept(INFINITY), last + 1);
        CHECK_EQ(kept(-1.0f), 0u);
        CHECK(kept(NAN) > last + 1);
    }
    CHECK_EQ(wrong, 0u);
}

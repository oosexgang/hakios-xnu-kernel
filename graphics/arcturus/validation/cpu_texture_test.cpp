// The processor's texture unit (cpu_texture.cpp) by itself: which level of a texture is read, and what a comparison says.
//
// SPDX-License-Identifier: MIT
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

#include "arcturus-engine/cpu.hpp"
#include "arcturus-engine/texture.hpp"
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

// The processor's own executor (cpu.hpp): programs written here by hand, so that none of it needs a compiler, drawn and
// dispatched through the same command buffers as a GPU's, and every pixel compared with what geometry says it must be.
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "adreno/a6xx.hpp"
#include "arcturus-engine/arcturus_engine.h"
#include "core/command.hpp"
#include "core/core_rs.hpp"
#include "cpu/cpu.hpp"
#include "core/gpu.hpp"
#include "core/render.hpp"
#include "core/texture.hpp"
#include "test.hpp"

using namespace arcturus::engine;

namespace {

uint32_t bits(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

// what may run, by the interpreter's rules -- and by those of what writes a program down as SPIR-V, which are the same
bool verified(const std::vector<uint32_t>& w, size_t count, std::string* why) {
    const bool taken = cpu::verify(w.data(), count, why);
#ifdef ARCTURUS_ENGINE_RUST
    uint32_t at = 0;
    CHECK_EQ(arcturus_rs_program_fault(w.data(), count, &at) == 0, taken);
#endif
    return taken;
}

// a program, an instruction a call: op(kFadd, {d, a, b})
struct Asm {
    std::vector<uint32_t> w = std::vector<uint32_t>(cpu::kHeaderWords);
    uint32_t slots = 1, count = 0, flags = 0, scratch = 0, mainAt = 0;
    Asm() { begin(); }
    // the part run once a draw ends here (an empty one)
    void begin() {
        op(cpu::kEnd);
        mainAt = uint32_t(w.size());
    }
    uint32_t op(cpu::Op o, const std::vector<uint32_t>& v = {}) {
        const uint32_t at = uint32_t(w.size());
        w.push_back(uint32_t(o) | uint32_t(v.size() + 1) << 16);
        const char* s = cpu::opSignature(o);
        for (size_t i = 0; i < v.size(); i++) {
            w.push_back(v[i]);
            if (strchr("dsoe", s[i]) != nullptr && v[i] != cpu::kNoSlot) slots = std::max(slots, v[i] + 1);
        }
        count++;
        return at;
    }
    const std::vector<uint32_t>& done() {
        op(cpu::kEnd);
        cpu::ProgramHeader h{};
        h.magic = cpu::kMagic, h.version = cpu::kVersion;
        h.words = uint32_t(w.size()), h.slots = slots, h.constantAt = h.words, h.flags = flags, h.instructions = count, h.scratchBytes = scratch;
        h.mainAt = mainAt;
        memcpy(w.data(), &h, sizeof h);
        return w;
    }
};

struct Device {
    Gpu gpu{cpu::openProcessor()};
    std::shared_ptr<CommandQueue> queue;
    Device() {
        std::string why;
        queue = CommandQueue::make(gpu, &why);
    }
    std::shared_ptr<Buffer> buffer(const void* bytes, size_t size) {
        std::string why;
        auto b = newBuffer(gpu, size, &why);
        if (bytes != nullptr) memcpy(b->contents(), bytes, size);
        return b;
    }
    std::shared_ptr<Texture> texture(PixelFormat f, uint32_t w, uint32_t h, uint32_t samples = 1, TextureType type = TextureType::k2D, uint32_t levels = 1) {
        TextureDesc d;
        d.format = f, d.width = w, d.height = h, d.samples = samples, d.mipLevels = levels;
        d.type = samples > 1 ? TextureType::k2DMultisample : type;
        const bool depth = f == PixelFormat::kDepth32Float || f == PixelFormat::kDepth32FloatStencil8;
        d.usage = depth ? kTextureUsageRenderTarget : kTextureUsageRead | kTextureUsageRenderTarget;
        std::string why;
        auto t = Texture::make(gpu, d, &why);
        if (t == nullptr) std::fprintf(stderr, "  texture: %s\n", why.c_str());
        return t;
    }
};
void finished(const std::shared_ptr<CommandBuffer>& cb) {
    cb->commit();
    cb->waitUntilCompleted();
    if (cb->status() != CommandBuffer::kCompleted) std::fprintf(stderr, "  %s\n", cb->error().c_str());
    CHECK(cb->status() == CommandBuffer::kCompleted);
}

struct Vertex {
    float p[4], v[4];
};

// a vertex stage that hands on its position and one varying, and a fragment stage that answers with COLOR of it
enum class Paint { kVarying, kPosition, kFragCoord, kDepthOut, kKillHalf, kFlat, kTarget, kTexture };
struct Pipeline {
    Asm vsCode, fsCode;
    Program p{};
    Pipeline(Paint paint = Paint::kVarying, bool pointSize = false) {
        using namespace cpu;
        for (uint32_t c = 0; c < 8; c++) vsCode.op(kAttribute, {c, c});
        for (uint32_t c = 0; c < 4; c++) vsCode.op(kOutput, {kOutPosition + c, c}), vsCode.op(kOutput, {kOutVaryings + c, 4 + c});
        if (pointSize) vsCode.op(kOutput, {kOutPointSize, 4});
        const uint32_t how = paint == Paint::kFlat ? kFlat : kPerspective;
        for (uint32_t c = 0; c < 4; c++) fsCode.op(kVarying, {c, c, how});
        if (paint == Paint::kFragCoord) {
            for (uint32_t c = 0; c < 4; c++) fsCode.op(kSystem, {c, kSysFragX + c});
        }
        if (paint == Paint::kTarget) {
            // what is there, and the varying on top: a blend the shader does itself
            for (uint32_t c = 0; c < 4; c++) fsCode.op(kTarget, {4 + c, 0, c}), fsCode.op(kFadd, {c, c, 4 + c});
            fsCode.flags |= kReadsTarget;
        }
        if (paint == Paint::kTexture) {
            // texture 0 at the varying's first two, tinted by its fourth
            fsCode.op(kTex, {4, 5, 6, 7, 0, 0, kTexSample | uint32_t(kTexDim2D) << kTexDimShift, 0, 1, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot,
                             kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot});
            fsCode.op(kMov, {8, 3});
            for (uint32_t c = 0; c < 4; c++) fsCode.op(kFmul, {c, 4 + c, 8});
        }
        if (paint == Paint::kKillHalf) {
            fsCode.op(kConst, {4, bits(0.5f)});
            fsCode.op(kFlt, {5, 0, 4});
            fsCode.op(kKillIf, {5});
            fsCode.flags |= kHasKill;
        }
        if (paint == Paint::kDepthOut) {
            fsCode.op(kOutput, {kOutDepth, 0});
            fsCode.flags |= kWritesDepth;
        }
        for (uint32_t c = 0; c < 4; c++) fsCode.op(kOutput, {kOutColors + c, c});
        for (Stage* s : {&p.vs, &p.fs}) {
            const std::vector<uint32_t>& w = s == &p.vs ? vsCode.done() : fsCode.done();
            s->k.words = w.data(), s->k.numWords = uint32_t(w.size());
            s->k.name = s == &p.vs ? "test_vs" : "test_fs";
            s->kind = s == &p.vs ? kStageVertex : kStageFragment;
            s->positionRegid = s->pointSizeRegid = a6xx::kRegidNone;
            for (uint32_t& r : s->colorRegid) r = a6xx::kRegidNone;
            s->depthRegid = s->sampleMaskRegid = s->stencilRefRegid = a6xx::kRegidNone;
        }
        p.vs.numInputs = 2;
        for (uint8_t i = 0; i < 2; i++) p.vs.inputs[i] = StageInput{uint8_t(15 + i), uint8_t(4 * i), 0xf, 0, 0, 0, 0, 0};
        p.vs.positionRegid = 0;
        if (pointSize) p.vs.pointSizeRegid = 4;
        p.fs.numInputs = 1;
        p.fs.inputs[0] = StageInput{32, 0, 0xf, 0, 0, 1, 0, 0};
        p.fs.colorRegid[0] = 0;
        if (paint == Paint::kTexture) {
            p.fs.k.textures[0].kind = kTexSampled, p.fs.k.textures[0].dim = kTexDim2D, p.fs.k.textures[0].element = kElemFloat, p.fs.k.textures[0].read = 1;
            p.fs.k.samplerMask = 1;
        }
        p.name = "test";
        for (uint32_t i = 0; i < 2; i++) p.vertexDescriptor.attributes[i] = VertexAttribute{VertexFormat::kFloat4, 16 * i, 0};
        p.vertexDescriptor.layouts[0].stride = sizeof(Vertex);
    }
};

struct Scene {
    Device& dev;
    std::shared_ptr<Texture> color, depth;
    RenderPass pass;
    Draw draw;
    std::shared_ptr<CommandBuffer> cb;
    std::vector<std::shared_ptr<Buffer>> kept;
    const Texture* image = nullptr;
    const Sampler* sampler = nullptr;
    Scene(Device& d, PixelFormat f, uint32_t w, uint32_t h, uint32_t samples = 1, PixelFormat z = PixelFormat(0)) : dev(d) {
        color = d.texture(f, w, h, samples);
        pass.color0 = color.get();
        pass.load = LoadAction::kClear;
        if (z != PixelFormat(0)) {
            depth = d.texture(z, w, h, samples);
            pass.depth = depth.get();
            pass.depthLoad = LoadAction::kClear;
            pass.depthStore = StoreAction::kStore;
            if (z == PixelFormat::kDepth32FloatStencil8) pass.stencil = depth.get(), pass.stencilLoad = LoadAction::kClear, pass.stencilStore = StoreAction::kStore;
        }
        draw.viewport = Viewport{0, 0, double(w), double(h), 0, 1};
        cb = d.queue->commandBuffer();
    }
    bool add(Pipeline& p, const std::vector<Vertex>& v, const std::vector<uint32_t>& index = {}) {
        p.p.samples = color->samples();
        kept.push_back(dev.buffer(v.data(), v.size() * sizeof(Vertex)));
        Bindings vs, fs;
        vs.buffers.push_back(Binding{kept.back().get(), 0});
        if (image != nullptr) fs.textures.push_back(image), fs.samplers.push_back(sampler);
        draw.vertexCount = uint32_t(v.size());
        draw.indexBuffer = nullptr;
        if (!index.empty()) {
            kept.push_back(dev.buffer(index.data(), index.size() * 4));
            draw.indexBuffer = kept.back().get(), draw.indexType = 1, draw.vertexCount = uint32_t(index.size());
        }
        const bool ok = cb->draw(p.p, pass, draw, vs, fs);
        if (!ok) std::fprintf(stderr, "  draw: %s\n", cb->error().c_str());
        CHECK(ok);
        pass.load = pass.depthLoad = pass.stencilLoad = LoadAction::kLoad;
        return ok;
    }
    template <typename T>
    std::vector<T> pixels(const std::shared_ptr<Texture>& t = nullptr) {
        const Texture& x = t != nullptr ? *t : *color;
        std::vector<T> out(size_t(x.width()) * x.height() * x.info().bytesPerPixel / sizeof(T));
        std::string why;
        CHECK(x.read(0, 0, x.width(), x.height(), out.data(), uint64_t(x.width()) * x.info().bytesPerPixel, &why));
        return out;
    }
};

// a point of the window in clip space, at depth Z and with W in the fourth place
Vertex at(float x, float y, float width, float height, float z = 0, float w = 1) {
    return Vertex{{(2 * x / width - 1) * w, (1 - 2 * y / height) * w, z * w, w}, {0, 0, 0, 0}};
}
void color(Vertex& v, float r, float g, float b, float a) { v.v[0] = r, v.v[1] = g, v.v[2] = b, v.v[3] = a; }

// ARCTURUS_ENGINE_ROUNDS=N: the scenes at random of the test below, for a longer look than a run of all the tests takes
uint32_t rounds() {
    const char* e = getenv("ARCTURUS_ENGINE_ROUNDS");
    return e != nullptr ? uint32_t(atoi(e)) : 260;
}

ColorBlend adding() {
    ColorBlend b;
    b.enabled = true, b.srcRgb = b.dstRgb = b.srcAlpha = b.dstAlpha = 1;
    return b;
}

}  // namespace

TEST(processor_copies_fills_and_orders_its_command_buffers) {
    Device d;
    CHECK(d.gpu.isProcessor());
    auto a = d.buffer(nullptr, 1 << 20), b = d.buffer(nullptr, 1 << 20);
    memset(a->contents(), 0x5a, a->length());
    std::vector<std::shared_ptr<CommandBuffer>> all;
    // each adds to what the one before left: in order or the end is wrong
    for (uint32_t i = 0; i < 100; i++) {
        auto cb = d.queue->commandBuffer();
        CHECK(cb->copy(*a, 0, *b, 4 * i, a->length() - 4 * i));
        CHECK(cb->fill(*a, 4 * i, 4, uint8_t(i)));
        cb->commit();
        all.push_back(cb);
    }
    for (const auto& cb : all) {
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
    }
    const auto* x = static_cast<const uint8_t*>(a->contents());
    const auto* y = static_cast<const uint8_t*>(b->contents());
    for (uint32_t i = 0; i < 100; i++) CHECK_EQ(x[4 * i], uint8_t(i));
    CHECK_EQ(y[4 * 99 + 4 * 50], 50);
    CHECK_EQ(y[4 * 98], 0);
}

// triangles that share their edges cover each pixel once, however thin and wherever their corners lie
TEST(processor_covers_a_mesh_once) {
    Device d;
    std::mt19937 rng(7);
    for (uint32_t round = 0; round < 12; round++) {
        const uint32_t W = 200, H = 150, N = 4 + round * 3;
        Scene s(d, PixelFormat::kRGBA8Unorm, W, H);
        std::uniform_real_distribution<float> jitter(-0.24f, 0.24f);   // (further, and a triangle turns over onto its neighbour)
        std::vector<Vertex> v;
        for (uint32_t y = 0; y <= N; y++) {
            for (uint32_t x = 0; x <= N; x++) {
                const float jx = x % N ? jitter(rng) : 0, jy = y % N ? jitter(rng) : 0;
                // (whole and half pixels too: corners and edges right on the samples)
                float px = (float(x) + jx) * float(W) / float(N), py = (float(y) + jy) * float(H) / float(N);
                if (round % 3 == 0) px = std::round(2 * px) / 2, py = std::round(2 * py) / 2;
                v.push_back(at(px, py, W, H, 0, round % 2 ? 1 + float((x * 7 + y * 3) % 5) : 1));
                color(v.back(), 1.0f / 255, 1.0f / 255, 1.0f / 255, 1.0f / 255);
            }
        }
        std::vector<uint32_t> index;
        for (uint32_t y = 0; y < N; y++) {
            for (uint32_t x = 0; x < N; x++) {
                const uint32_t a = y * (N + 1) + x, b = a + 1, c = a + N + 1, e = c + 1;
                for (uint32_t i : (x + y) % 2 ? std::vector<uint32_t>{a, b, c, b, e, c} : std::vector<uint32_t>{a, b, e, a, e, c}) index.push_back(i);
            }
        }
        Pipeline p;
        p.p.blend = adding();
        s.add(p, v, index);
        finished(s.cb);
        uint32_t wrong = 0;
        for (uint8_t x : s.pixels<uint8_t>()) wrong += x != 1;
        CHECK_EQ(wrong, 0u);
    }
}

// one triangle against its own three edges, sample by sample: random ones, thin ones, ones far larger than the window
TEST(processor_covers_what_the_edges_say) {
    Device d;
    std::mt19937 rng(11);
    uint32_t wrong = 0;
    for (uint32_t round = 0; round < 300; round++) {
        const uint32_t W = 97, H = 61;
        const float reach = round % 3 == 0 ? 20000.0f : round % 3 == 1 ? 120.0f : 12.0f;
        std::uniform_real_distribution<float> place(-reach, reach);
        Scene s(d, PixelFormat::kRGBA8Unorm, W, H);
        std::vector<Vertex> v;
        double x[3], y[3];
        for (uint32_t k = 0; k < 3; k++) {
            x[k] = std::round((48 + place(rng)) * 256) / 256, y[k] = std::round((30 + place(rng)) * 256) / 256;
            v.push_back(at(float(x[k]), float(y[k]), W, H));
            color(v.back(), 1, 1, 1, 1);
        }
        Pipeline p;
        s.add(p, v);
        finished(s.cb);
        const auto out = s.pixels<uint8_t>();
        const double area = (x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0]), side = area < 0 ? -1 : 1;
        for (uint32_t py = 0; py < H; py++) {
            for (uint32_t px = 0; px < W; px++) {
                double least = 1e30;
                for (uint32_t e = 0; e < 3; e++) {
                    const uint32_t a = e, b = (e + 1) % 3;
                    const double length = std::hypot(x[b] - x[a], y[b] - y[a]);
                    if (length == 0) { least = 0; continue; }
                    least = std::min(least, side * ((x[b] - x[a]) * (py + 0.5 - y[a]) - (y[b] - y[a]) * (px + 0.5 - x[a])) / length);
                }
                if (std::fabs(least) < 0.02) continue;   // (within the rounding of a large triangle's corners)
                wrong += (out[4 * (py * W + px)] == 255) != (least > 0);
            }
        }
    }
    CHECK_EQ(wrong, 0u);
}

// a varying that is the position in clip space comes out, at every pixel, as a point of the pixel's own ray: perspective,
// clipping at the near and far planes and behind the eye, and the depth, all held to the same arithmetic
TEST(processor_interpolates_in_perspective_and_clips) {
    Device d;
    std::mt19937 rng(5);
    std::uniform_real_distribution<float> u(-1, 1);
    uint32_t seen = 0, wrong = 0, outside = 0, badDepth = 0;
    for (uint32_t round = 0; round < 200; round++) {
        const uint32_t W = 128, H = 96;
        Scene s(d, PixelFormat::kRGBA32Float, W, H, 1, PixelFormat::kDepth32Float);
        s.draw.depth = DepthState{7, true};
        std::vector<Vertex> v;
        for (uint32_t k = 0; k < 3; k++) {
            Vertex x;
            x.p[0] = 3 * u(rng), x.p[1] = 3 * u(rng), x.p[2] = 1.5f * u(rng), x.p[3] = 1 + (round % 2 ? 2.5f : 0.5f) * u(rng);
            memcpy(x.v, x.p, sizeof x.p);
            v.push_back(x);
        }
        Pipeline p;
        s.add(p, v);
        finished(s.cb);
        const auto out = s.pixels<float>();
        const auto depth = s.pixels<float>(s.depth);
        for (uint32_t y = 0; y < H; y++) {
            for (uint32_t x = 0; x < W; x++) {
                const float* c = &out[4 * (y * W + x)];
                if (c[3] == 0) continue;
                seen++;
                const float nx = 2 * (float(x) + 0.5f) / float(W) - 1, ny = 1 - 2 * (float(y) + 0.5f) / float(H);
                wrong += std::fabs(c[0] / c[3] - nx) > 0.01f || std::fabs(c[1] / c[3] - ny) > 0.01f;
                outside += c[3] <= 0 || c[2] < -0.002f * std::fabs(c[3]) - 0.002f || c[2] > c[3] * 1.002f + 0.002f;
                badDepth += std::fabs(c[2] / c[3] - depth[y * W + x]) > 0.01f;
            }
        }
    }
    CHECK(seen > 100000);
    CHECK_EQ(outside, 0u);
    CHECK(wrong < seen / 2000);      // (slivers near the eye, where a 1/256 of a pixel is a long way)
    CHECK(badDepth < seen / 2000);
}

// triangles through each other: the picture is the nearest at each pixel, whichever is drawn first
TEST(processor_tests_depth) {
    Device d;
    std::mt19937 rng(3);
    std::uniform_real_distribution<float> u(0, 1);
    const uint32_t W = 160, H = 160;
    std::vector<std::vector<Vertex>> triangles;
    for (uint32_t i = 0; i < 60; i++) {
        std::vector<Vertex> v;
        const float r = u(rng), g = u(rng), b = u(rng);
        for (uint32_t k = 0; k < 3; k++) v.push_back(at(200 * u(rng) - 20, 200 * u(rng) - 20, W, H, u(rng))), color(v.back(), r, g, b, 1);
        triangles.push_back(v);
    }
    std::vector<uint8_t> first;
    std::vector<float> depths;
    for (uint32_t round = 0; round < 3; round++) {
        Scene s(d, PixelFormat::kBGRA8Unorm, W, H, 1, PixelFormat::kDepth32Float);
        s.draw.depth = DepthState{1, true};
        std::shuffle(triangles.begin(), triangles.end(), rng);
        Pipeline plain, killing(Paint::kKillHalf);
        for (const auto& v : triangles) s.add(plain, v);
        finished(s.cb);
        const auto out = s.pixels<uint8_t>();
        const auto z = s.pixels<float>(s.depth);
        if (round == 0) first = out, depths = z;
        CHECK(out == first);
        CHECK(z == depths);
        CHECK(*std::min_element(z.begin(), z.end()) < 0.5f);
    }
}

TEST(processor_biases_depth) {
    Device d;
    const uint32_t W = 16, H = 16;
    // the depth at the middle of pixel (4, 4) of a triangle from depth A at the left to depth B at x = 32, drawn with BIAS
    auto depth = [&](float a, float b, DepthBias bias, Primitive primitive = Primitive::kTriangle) {
        Scene s(d, PixelFormat::kRGBA8Unorm, W, H, 1, PixelFormat::kDepth32Float);
        s.draw.depth = DepthState{7, true};
        s.draw.bias = bias;
        s.draw.primitive = primitive;
        Pipeline p;
        const std::vector<Vertex> v = primitive == Primitive::kTriangle ? std::vector<Vertex>{at(0, 0, W, H, a), at(32, 0, W, H, b), at(0, 32, W, H, a)}
                                                                        : std::vector<Vertex>{at(0, 4.5f, W, H, a), at(16, 4.5f, W, H, a)};
        s.add(p, v);
        finished(s.cb);
        return s.pixels<float>(s.depth)[4 * W + 4];
    };
    const float ulp = std::ldexp(1.0f, -24);                    // a step of a float from a half up to 1
    CHECK(depth(0.5f, 0.5f, {}) == 0.5f);
    CHECK(depth(0.5f, 0.5f, {4, 0, 0}) == 0.5f + 4 * ulp);
    CHECK(depth(0.5f, 0.5f, {4, 9, 0}) == 0.5f + 4 * ulp);      // (flat: no slope)
    CHECK(depth(0.125f, 0.125f, {-4, 0, 0}) == 0.125f - ulp);   // (steps of a quarter's size)
    const float plain = depth(0.25f, 0.75f, {}), slope = 0.5f / 32;
    CHECK(std::fabs(depth(0.25f, 0.75f, {0, 2, 0}) - (plain + 2 * slope)) < 1e-6f);
    CHECK(std::fabs(depth(0.25f, 0.75f, {0, 2, 0.01f}) - (plain + 0.01f)) < 1e-6f);
    CHECK(std::fabs(depth(0.25f, 0.75f, {0, -2, -0.01f}) - (plain - 0.01f)) < 1e-6f);
    CHECK(depth(1, 1, {0, 0, 0}) == 1 && depth(1, 1, {1000, 0, 0}) == 1);   // (never past the viewport's far end)
    CHECK(depth(0.5f, 0.5f, {4000, 0, 0}, Primitive::kLine) == 0.5f);
}

TEST(processor_clamps_depth_when_asked) {
    Device d;
    const uint32_t W = 16, H = 16;
    // from in front of the near plane at the left to beyond the far one at the right: cut, or flat past each
    for (bool clamp : {false, true}) {
        for (Primitive primitive : {Primitive::kTriangle, Primitive::kLine, Primitive::kPoint}) {
            Scene s(d, PixelFormat::kRGBA8Unorm, W, H, 1, PixelFormat::kDepth32Float);
            s.pass.clearDepth = 0.5;
            s.draw.depth = DepthState{7, true};
            s.draw.depthClamp = clamp;
            s.draw.primitive = primitive;
            Pipeline p;
            std::vector<Vertex> v = {at(0, 0, W, H, -1), at(32, 0, W, H, 7), at(0, 32, W, H, -1)};
            if (primitive == Primitive::kLine) v = {at(0, 4.5f, W, H, -1), at(32, 4.5f, W, H, 7)};
            if (primitive == Primitive::kPoint) v = {at(1.5f, 4.5f, W, H, -1), at(14.5f, 4.5f, W, H, 7)};
            for (Vertex& x : v) color(x, 1, 1, 1, 1);
            s.add(p, v);
            finished(s.cb);
            const auto out = s.pixels<uint8_t>();
            const auto z = s.pixels<float>(s.depth);
            const uint32_t row = 4 * W;
            CHECK_EQ(out[4 * (row + 1)], clamp ? 255 : 0);
            CHECK_EQ(out[4 * (row + 14)], clamp ? 255 : 0);
            CHECK(z[row + 1] == (clamp ? 0.0f : 0.5f) && z[row + 14] == (clamp ? 1.0f : 0.5f));
            if (primitive != Primitive::kPoint) CHECK(out[4 * (row + 6)] == 255 && std::fabs(z[row + 6] - (6.5f / 4 - 1)) < 1e-5f);
        }
    }
}

TEST(processor_discards_and_writes_depth) {
    Device d;
    const uint32_t W = 64, H = 64;
    auto quad = [&](float z) {
        std::vector<Vertex> v = {at(0, 0, W, H, z), at(64, 0, W, H, z), at(0, 64, W, H, z), at(64, 0, W, H, z), at(64, 64, W, H, z), at(0, 64, W, H, z)};
        for (Vertex& x : v) color(x, (x.p[0] + 1) / 2, 0, 0, 1);   // red from 0 at the left to 1 at the right
        return v;
    };
    Scene s(d, PixelFormat::kRGBA32Float, W, H, 1, PixelFormat::kDepth32Float);
    s.draw.depth = DepthState{1, true};
    Pipeline kill(Paint::kKillHalf);
    s.add(kill, quad(0.25f));
    finished(s.cb);
    auto out = s.pixels<float>();
    auto z = s.pixels<float>(s.depth);
    for (uint32_t i = 0; i < W * H; i++) {
        const bool gone = i % W < 32;
        CHECK_EQ(z[i], gone ? 1.0f : 0.25f);
        CHECK_EQ(out[4 * i + 3], gone ? 0.0f : 1.0f);
    }
    Scene t(d, PixelFormat::kRGBA32Float, W, H, 1, PixelFormat::kDepth32Float);
    t.draw.depth = DepthState{1, true};
    Pipeline write(Paint::kDepthOut);
    t.add(write, quad(0.9f));
    finished(t.cb);
    out = t.pixels<float>();
    z = t.pixels<float>(t.depth);
    for (uint32_t i = 0; i < W * H; i++) CHECK_EQ(z[i], out[4 * i]);
    CHECK(std::fabs(z[10] - 10.5f / 64) < 1e-5f);
}

TEST(processor_blends_as_metal_says) {
    Device d;
    const uint32_t W = 16, H = 8;
    std::mt19937 rng(9);
    uint32_t wrong = 0;
    for (uint32_t round = 0; round < 250; round++) {
        Scene s(d, PixelFormat::kRGBA32Float, W, H);
        ColorBlend b;
        b.enabled = true;
        b.srcRgb = rng() % 15, b.dstRgb = rng() % 15, b.srcAlpha = rng() % 15, b.dstAlpha = rng() % 15, b.rgbOp = rng() % 5, b.alphaOp = rng() % 5;
        b.writeMask = round % 4 == 0 ? rng() % 16 : 15;
        auto u = [&] { return float(rng() % 1000) / 999.0f; };
        float S[4], D[4], K[4];
        for (uint32_t c = 0; c < 4; c++) S[c] = u(), D[c] = u(), K[c] = u(), s.pass.clearColor[c] = D[c], s.draw.blendColor[c] = K[c];
        std::vector<Vertex> v = {at(-20, -20, W, H), at(60, -20, W, H), at(-20, 60, W, H)};
        for (Vertex& x : v) color(x, S[0], S[1], S[2], S[3]);
        Pipeline p(Paint::kFlat);
        p.p.blend = b;
        s.add(p, v);
        finished(s.cb);
        auto factor = [&](uint32_t f, uint32_t c) -> float {
            switch (f) {
            case 0: return 0;
            case 1: return 1;
            case 2: return S[c];
            case 3: return 1 - S[c];
            case 4: return S[3];
            case 5: return 1 - S[3];
            case 6: return D[c];
            case 7: return 1 - D[c];
            case 8: return D[3];
            case 9: return 1 - D[3];
            case 10: return c == 3 ? 1 : std::min(S[3], 1 - D[3]);
            case 11: return K[c];
            case 12: return 1 - K[c];
            case 13: return K[3];
            default: return 1 - K[3];
            }
        };
        const auto out = s.pixels<float>();
        for (uint32_t c = 0; c < 4; c++) {
            const uint32_t op = c < 3 ? b.rgbOp : b.alphaOp;
            const float x = S[c] * factor(c < 3 ? b.srcRgb : b.srcAlpha, c), y = D[c] * factor(c < 3 ? b.dstRgb : b.dstAlpha, c);
            float want = op == 0 ? x + y : op == 1 ? x - y : op == 2 ? y - x : op == 3 ? std::min(S[c], D[c]) : std::max(S[c], D[c]);
            if ((b.writeMask & (8u >> c)) == 0) want = D[c];
            for (uint32_t i = 0; i < W * H; i++) wrong += std::fabs(out[4 * i + c] - want) > 1e-5f;
        }
    }
    CHECK_EQ(wrong, 0u);
}

// a blend the fragment stage does itself, reading what is there: each draw sees the one before
TEST(processor_reads_the_target_in_order) {
    Device d;
    const uint32_t W = 70, H = 50;
    Scene s(d, PixelFormat::kRGBA32Float, W, H);
    Pipeline p(Paint::kTarget);
    std::vector<Vertex> v;
    for (uint32_t i = 0; i < 40; i++) {   // (one draw of forty triangles on top of one another)
        v.push_back(at(0, 0, W, H)), v.push_back(at(140, 0, W, H)), v.push_back(at(0, 100, W, H));
        for (uint32_t k = 0; k < 3; k++) color(v[v.size() - 1 - k], 1, 2, 0.5f, 0);
    }
    s.add(p, v);
    s.add(p, v);
    finished(s.cb);
    const auto out = s.pixels<float>();
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < W * H; i++) wrong += out[4 * i] != 80 || out[4 * i + 1] != 160 || out[4 * i + 2] != 40;
    CHECK_EQ(wrong, 0u);
}

TEST(processor_keeps_stencil_and_counts_samples) {
    Device d;
    const uint32_t W = 64, H = 64;
    Scene s(d, PixelFormat::kRGBA8Unorm, W, H, 1, PixelFormat::kDepth32FloatStencil8);
    auto counter = d.buffer(nullptr, 16);
    memset(counter->contents(), 0xff, 16);
    std::vector<Vertex> left = {at(0, 0, W, H), at(32, 0, W, H), at(0, 64, W, H), at(32, 0, W, H), at(32, 64, W, H), at(0, 64, W, H)};
    std::vector<Vertex> all = {at(0, 0, W, H), at(128, 0, W, H), at(0, 128, W, H)};
    for (Vertex& x : all) color(x, 1, 1, 1, 1);
    s.draw.stencil.enabled = true;
    s.draw.stencil.front = s.draw.stencil.back = StencilFace{7, 0, 0, 2, 0xff, 0x0f};   // always, replace, the low four bits
    s.draw.stencil.frontReference = s.draw.stencil.backReference = 0x35;
    Pipeline p;
    p.p.blend.writeMask = 0;
    s.add(p, left);
    p.p.blend.writeMask = 15;
    s.draw.stencil.front = s.draw.stencil.back = StencilFace{2, 3, 0, 6, 0x0f, 0xff};    // equal in the low four: wrap up, else clamp up
    s.draw.visibility = counter.get(), s.draw.visibilityMode = 2, s.draw.visibilityOffset = 8, s.draw.visibilityReset = true;
    s.add(p, all);
    finished(s.cb);
    const auto out = s.pixels<uint8_t>();
    const auto* stencil = static_cast<const uint8_t*>(s.depth->contents()) + s.depth->stencilOffset();
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            CHECK_EQ(out[4 * (y * W + x)], x < 32 ? 255 : 0);
            CHECK_EQ(stencil[y * s.depth->stencilPitch() + x], x < 32 ? 6 : 1);
        }
    }
    CHECK_EQ(static_cast<const uint64_t*>(counter->contents())[1], 32ull * 64);
    CHECK_EQ(static_cast<const uint64_t*>(counter->contents())[0], ~0ull);
}

TEST(processor_resolves_samples) {
    Device d;
    for (uint32_t samples : {2u, 4u}) {
        const uint32_t W = 96, H = 80;
        Scene s(d, PixelFormat::kRGBA32Float, W, H, samples);
        auto flat = d.texture(PixelFormat::kRGBA32Float, W, H);
        s.pass.resolve = flat.get();
        std::vector<Vertex> v = {at(3.25f, 5.5f, W, H), at(90.5f, 20.75f, W, H), at(30.125f, 77.5f, W, H)};
        for (Vertex& x : v) color(x, 1, 1, 1, 1);
        Pipeline p;
        p.p.blend = adding();
        s.add(p, v);
        finished(s.cb);
        const auto out = s.pixels<float>(flat);
        double covered = 0;
        uint32_t odd = 0, whole = 0;
        for (uint32_t i = 0; i < W * H; i++) {
            covered += out[4 * i];
            const float share = out[4 * i] * float(samples);
            odd += share != std::floor(share);
            whole += out[4 * i] > 0 && out[4 * i] < 1;
        }
        const double area = 0.5 * std::fabs((90.5 - 3.25) * (77.5 - 5.5) - (20.75 - 5.5) * (30.125 - 3.25));
        CHECK_EQ(odd, 0u);
        CHECK(whole > 50);            // (edges between nothing and all)
        CHECK(std::fabs(covered - area) < 6);
    }
}

// alphaToCoverageEnabled: of a pixel's samples as many as the alpha says, and those alone reach the depth and the counter;
// alphaToOneEnabled: what is written has an alpha of 1, which the coverage has not seen
TEST(processor_takes_alpha_as_coverage) {
    Device d;
    const uint32_t W = 32, H = 16;
    for (uint32_t samples : {1u, 2u, 4u}) {
        for (uint32_t quarter = 0; quarter <= 4; quarter++) {
            for (bool one : {false, true}) {
                Scene s(d, PixelFormat::kRGBA32Float, W, H, samples, PixelFormat::kDepth32Float);
                auto flat = d.texture(PixelFormat::kRGBA32Float, W, H);
                auto counter = d.buffer(nullptr, 8);
                if (samples > 1) s.pass.resolve = flat.get();
                s.pass.clearDepth = 1;
                s.draw.depth.compare = 1, s.draw.depth.write = true;   // Less
                s.draw.visibility = counter.get(), s.draw.visibilityMode = 2, s.draw.visibilityReset = true;
                std::vector<Vertex> v = {at(0, 0, W, H, 0.5f), at(2.0f * W, 0, W, H, 0.5f), at(0, 2.0f * H, W, H, 0.5f)};
                for (Vertex& x : v) color(x, 1, 1, 1, float(quarter) / 4);
                Pipeline p;
                p.p.alphaToCoverage = true, p.p.alphaToOne = one;
                s.add(p, v);
                // behind it: what the samples left out still let through
                s.draw.visibilityMode = 0;
                std::vector<Vertex> behind = v;
                for (Vertex& x : behind) x.p[2] = 0.75f, color(x, 0, 4, 0, 0);
                Pipeline plain;
                s.add(plain, behind);
                finished(s.cb);
                const uint32_t drawn = (quarter * samples + 2) / 4;   // round(alpha x samples)
                const float share = float(drawn) / float(samples), alpha = one ? 1.0f : float(quarter) / 4;
                const auto out = s.pixels<float>(samples > 1 ? flat : s.color);
                uint32_t wrong = 0;
                for (uint32_t i = 0; i < W * H; i++) wrong += out[4 * i] != share || out[4 * i + 1] != share + 4 * (1 - share) || out[4 * i + 3] != share * alpha;
                CHECK_EQ(wrong, 0u);
                CHECK_EQ(*static_cast<const uint64_t*>(counter->contents()), uint64_t(W) * H * drawn);
            }
        }
    }
}

// rasterizationEnabled NO: every vertex is shaded, for what its stage stores, and no pixel is drawn
TEST(processor_shades_vertices_of_a_draw_that_rasterizes_nothing) {
    using namespace cpu;
    Device d;
    const uint32_t W = 16, H = 16;
    Scene s(d, PixelFormat::kRGBA8Unorm, W, H);
    auto stored = d.buffer(nullptr, 64);
    memset(stored->contents(), 0, 64);
    Pipeline p;
    // (the attribute's fifth word, kept at four times the vertex's number)
    p.vsCode.w.pop_back();   // (its end)
    p.vsCode.op(kSystem, {8, kSysVertexId}), p.vsCode.op(kIshlI, {8, 8, 2}), p.vsCode.op(kStoreSsbo, {0, 8, 0, 4, 4});
    p.vsCode.flags |= kHasStores;
    const auto& w = p.vsCode.done();
    p.p.vs.k.words = w.data(), p.p.vs.k.numWords = uint32_t(w.size()), p.p.vs.k.numSsbos = 1;
    p.p.rasterizes = false;
    std::vector<Vertex> v = {at(0, 0, W, H), at(32, 0, W, H), at(0, 32, W, H), at(1, 1, W, H)};   // (one more than a triangle)
    for (uint32_t i = 0; i < 4; i++) color(v[i], float(i + 1), 1, 1, 1);
    auto vertices = d.buffer(v.data(), v.size() * sizeof(Vertex));
    Bindings vs, fs;
    vs.buffers = {Binding{stored.get(), 0}, Binding{vertices.get(), 0}};
    for (VertexAttribute& a : p.p.vertexDescriptor.attributes) a.bufferIndex = 1;
    p.p.vertexDescriptor.layouts[1] = p.p.vertexDescriptor.layouts[0];
    s.draw.vertexCount = 4;
    CHECK(s.cb->draw(p.p, s.pass, s.draw, vs, fs));
    finished(s.cb);
    const float* f = static_cast<const float*>(stored->contents());
    for (uint32_t i = 0; i < 4; i++) CHECK_EQ(f[i], float(i + 1));
    for (uint8_t b : s.pixels<uint8_t>()) CHECK_EQ(b, 0);
}

// a barrier between two draws of one pass: the second's vertices are what the first's pixels stored
TEST(processor_draws_what_a_draw_before_a_barrier_stored) {
    using namespace cpu;
    Device d;
    const uint32_t W = 16, H = 16;
    Scene s(d, PixelFormat::kRGBA32Float, W, H);
    std::vector<Vertex> v = {at(0, 0, W, H), at(32, 0, W, H), at(0, 32, W, H)};
    for (Vertex& x : v) color(x, 0, 0, 0, 1);
    auto vertices = d.buffer(v.data(), v.size() * sizeof(Vertex));
    Pipeline stores, plain;
    stores.fsCode.w.pop_back();   // (its end)
    stores.fsCode.op(kConst, {8, bits(0.5f)});
    for (uint32_t i = 0; i < 3; i++) stores.fsCode.op(kConst, {9, uint32_t(i * sizeof(Vertex) + offsetof(Vertex, v))}), stores.fsCode.op(kStoreSsbo, {0, 9, 0, 4, 8});
    stores.fsCode.flags |= kHasStores;
    const auto& w = stores.fsCode.done();
    stores.p.fs.k.words = w.data(), stores.p.fs.k.numWords = uint32_t(w.size()), stores.p.fs.k.numSsbos = 1;
    Bindings vs, fs;
    vs.buffers = {Binding{vertices.get(), 0}}, fs.buffers = {Binding{vertices.get(), 0}};
    s.draw.vertexCount = 3;
    CHECK(s.cb->draw(stores.p, s.pass, s.draw, vs, fs));
    s.cb->barrier();
    s.pass.load = LoadAction::kLoad;
    CHECK(s.cb->draw(plain.p, s.pass, s.draw, vs, Bindings{}));
    finished(s.cb);
    uint32_t wrong = 0;
    const auto out = s.pixels<float>();
    for (uint32_t i = 0; i < W * H; i++) wrong += out[4 * i] != 0.5f;
    CHECK_EQ(wrong, 0u);
}

TEST(processor_culls_by_winding) {
    Device d;
    const uint32_t W = 32, H = 32;
    // clockwise as the eye sees it: right along the top, then down to the left
    const std::vector<Vertex> clockwise = {at(0, 0, W, H), at(32, 0, W, H), at(0, 32, W, H)};
    for (uint32_t turned = 0; turned < 2; turned++) {
        for (uint32_t cull = 0; cull < 3; cull++) {
            for (uint32_t winding = 0; winding < 2; winding++) {
                Scene s(d, PixelFormat::kRGBA8Unorm, W, H);
                std::vector<Vertex> v = clockwise;
                if (turned) std::swap(v[1], v[2]);
                for (Vertex& x : v) color(x, 1, 1, 1, 1);
                s.draw.cullMode = cull, s.draw.winding = winding;
                Pipeline p;
                s.add(p, v);
                finished(s.cb);
                const bool front = turned == winding;   // (winding 0: clockwise is the front)
                const bool drawn = cull == 0 || (cull == 1 ? !front : front);
                CHECK_EQ(s.pixels<uint8_t>()[0], drawn ? 255 : 0);
            }
        }
    }
}

TEST(processor_draws_points_lines_and_strips) {
    Device d;
    const uint32_t W = 64, H = 64;
    auto painted = [&](Primitive primitive, std::vector<Vertex> v, const std::vector<uint32_t>& index, bool sized) {
        Scene s(d, PixelFormat::kRGBA8Unorm, W, H);
        for (Vertex& x : v) if (!sized) color(x, 1.0f / 255, 1, 1, 1);
        s.draw.primitive = primitive;
        Pipeline p(Paint::kVarying, sized);
        p.p.blend = adding();
        s.add(p, v, index);
        finished(s.cb);
        uint32_t count = 0;
        const auto out = s.pixels<uint8_t>();
        for (size_t i = 0; i < out.size(); i += 4) count += out[i];
        return count;
    };
    // a point of seven pixels a side round a pixel's centre; its size is its varying
    Vertex big = at(20.5f, 20.5f, W, H);
    color(big, 7, 0, 0, 0);
    CHECK_EQ(painted(Primitive::kPoint, {big}, {}, true) / 255, 49u);
    CHECK_EQ(painted(Primitive::kPoint, {at(3.5f, 3.5f, W, H), at(9.5f, 60.5f, W, H)}, {}, false), 2u);
    // a pixel a column, then a pixel a row
    CHECK_EQ(painted(Primitive::kLine, {at(4, 10.3f, W, H), at(44, 21.7f, W, H)}, {}, false), 40u);
    CHECK_EQ(painted(Primitive::kLine, {at(4.2f, 10, W, H), at(9.9f, 60, W, H)}, {}, false), 50u);
    CHECK_EQ(painted(Primitive::kLineStrip, {at(0, 5.5f, W, H), at(30, 5.5f, W, H), at(64, 5.5f, W, H)}, {}, false), 64u);
    // a strip of two triangles is a square, each pixel once; a restart cuts one in two
    const std::vector<Vertex> strip = {at(0, 0, W, H), at(0, 64, W, H), at(32, 0, W, H), at(32, 64, W, H), at(64, 0, W, H), at(64, 64, W, H)};
    CHECK_EQ(painted(Primitive::kTriangleStrip, strip, {}, false), W * H);
    CHECK_EQ(painted(Primitive::kTriangleStrip, strip, {0, 1, 2, 3, ~0u, 2, 3, 4, 5}, false), W * H);
    CHECK_EQ(painted(Primitive::kTriangleStrip, strip, {0, 1, ~0u, 2, 3, 4, 5}, false), W * H / 2);
}

TEST(processor_outlines_triangles_when_asked) {
    Device d;
    const uint32_t W = 32, H = 32;
    auto drawn = [&](std::vector<Vertex> v, uint32_t cull, DepthBias bias, std::vector<float>* depths) {
        Scene s(d, PixelFormat::kRGBA8Unorm, W, H, 1, PixelFormat::kDepth32Float);
        for (Vertex& x : v) color(x, 1, 1, 1, 1);
        s.draw.outlined = true;
        s.draw.cullMode = cull;
        s.draw.bias = bias;
        s.draw.depth = DepthState{7, true};
        Pipeline p;
        s.add(p, v);
        finished(s.cb);
        if (depths != nullptr) *depths = s.pixels<float>(s.depth);
        const auto out = s.pixels<uint8_t>();
        std::vector<bool> on(W * H);
        for (uint32_t i = 0; i < W * H; i++) on[i] = out[4 * i] != 0;
        return on;
    };
    // clockwise, its two short sides through the pixels' middles
    const std::vector<Vertex> v = {at(2.5f, 2.5f, W, H, 0.5f), at(26.5f, 2.5f, W, H, 0.5f), at(2.5f, 26.5f, W, H, 0.5f)};
    std::vector<float> z;
    const auto on = drawn(v, 0, {}, nullptr);
    CHECK(on[2 * W + 10] && on[10 * W + 2] && on[14 * W + 14]);     // the three sides
    CHECK(!on[6 * W + 6] && !on[10 * W + 10] && !on[20 * W + 20]);  // not the inside, nor beyond
    uint32_t count = 0;
    for (bool b : on) count += b;
    CHECK(count >= 66 && count <= 75);
    CHECK(drawn(v, 2, {}, nullptr) == on);                          // culled by the triangle's own facing
    CHECK(drawn(v, 1, {}, nullptr) == std::vector<bool>(W * H));
    drawn(v, 0, {64, 0, 0}, &z);
    CHECK(z[2 * W + 10] == 0.5f + std::ldexp(64.0f, -24));          // and biased as the triangle is
    // one that reaches behind the eye: the part before it, outlined, and nothing outside its two sides
    const auto far = drawn({at(16, 2.5f, W, H, 0.5f), at(200, 400, W, H, 0.5f, -1), at(-200, 400, W, H, 0.5f, -1)}, 0, {}, nullptr);
    CHECK(!far[20 * W + 16]);
}

TEST(processor_draws_instances_and_indirect) {
    Device d;
    const uint32_t W = 64, H = 8;
    // a square an instance: the corner comes by vertex, its colour by instance, every second one
    struct Corner { float p[4]; };
    struct Tint { float v[4]; };
    std::vector<Corner> corners;
    for (const auto& c : {std::pair<float, float>{0, 0}, {64, 0}, {0, 8}, {64, 0}, {64, 8}, {0, 8}}) {
        const Vertex v = at(c.first, c.second, W, H);
        corners.push_back(Corner{{v.p[0], v.p[1], v.p[2], v.p[3]}});
    }
    std::vector<Tint> tints;
    for (uint32_t i = 0; i < 8; i++) tints.push_back(Tint{{float(1u << i), 0, 0, 1}});
    Pipeline p;
    p.p.blend = adding();
    p.p.vertexDescriptor.attributes[1] = VertexAttribute{VertexFormat::kFloat4, 0, 1};
    p.p.vertexDescriptor.layouts[0].stride = 16;
    p.p.vertexDescriptor.layouts[1] = VertexLayout{16, VertexStep::kPerInstance, 2};
    auto a = d.buffer(corners.data(), corners.size() * sizeof(Corner)), b = d.buffer(tints.data(), tints.size() * sizeof(Tint));
    const uint32_t words[4] = {6, 5, 0, 1};   // vertices, instances, the first vertex, the first instance
    auto args = d.buffer(words, sizeof words);
    for (uint32_t indirect = 0; indirect < 2; indirect++) {
        Scene s(d, PixelFormat::kRGBA32Float, W, H);
        Bindings vs, fs;
        vs.buffers = {Binding{a.get(), 0}, Binding{b.get(), 0}};
        s.draw.vertexCount = 6, s.draw.instanceCount = 5, s.draw.baseInstance = 1;
        if (indirect) s.draw.vertexCount = 0, s.draw.instanceCount = 0, s.draw.indirect = args.get();
        CHECK(s.cb->draw(p.p, s.pass, s.draw, vs, fs));
        finished(s.cb);
        // instances 0 to 4 at a step of two from base 1: 1 1 2 2 3
        CHECK_EQ(s.pixels<float>()[0], 2.0f + 2 + 4 + 4 + 8);
    }
    // the tint one for all: every vertex of every instance reads the first, whatever the stride says
    p.p.vertexDescriptor.layouts[1] = VertexLayout{16, VertexStep::kConstant, 0};
    Scene s(d, PixelFormat::kRGBA32Float, W, H);
    Bindings vs, fs;
    vs.buffers = {Binding{a.get(), 0}, Binding{b.get(), 0}};
    s.draw.vertexCount = 6, s.draw.instanceCount = 3, s.draw.baseInstance = 1;
    CHECK(s.cb->draw(p.p, s.pass, s.draw, vs, fs));
    finished(s.cb);
    for (uint32_t x : {0u, W - 1}) CHECK_EQ(s.pixels<float>()[4 * x], 3.0f);
}

TEST(processor_keeps_to_the_viewport_and_the_scissor) {
    Device d;
    const uint32_t W = 100, H = 80;
    Scene s(d, PixelFormat::kRGBA8Unorm, W, H);
    s.draw.viewport = Viewport{10, 20, 60, 40, 0, 1};
    s.draw.scissor = Scissor{0, 30, 50, 50};
    Pipeline p;
    std::vector<Vertex> v = {at(-100, -100, W, H), at(500, -100, W, H), at(-100, 500, W, H)};
    for (Vertex& x : v) color(x, 1, 1, 1, 1);
    s.add(p, v);
    finished(s.cb);
    const auto out = s.pixels<uint8_t>();
    uint32_t wrong = 0;
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) wrong += (out[4 * (y * W + x)] != 0) != (x >= 10 && x < 50 && y >= 30 && y < 60);
    }
    CHECK_EQ(wrong, 0u);
}

TEST(processor_copies_between_slices) {
    Device d;
    std::string why;
    // a rectangle of layer 2 level 1 of an array into a 3D texture's plane 3, that plane into a cube's face 5, and that
    // face shifted within itself: what lies in the slices beside them stays
    const auto make = [&](TextureType type, uint32_t depth, uint32_t levels) {
        TextureDesc t;
        t.type = type;
        t.format = PixelFormat::kRGBA8Unorm;
        t.width = t.height = 16 * levels;
        t.depth = depth;
        t.mipLevels = levels;
        t.usage = kTextureUsageRead | kTextureUsageRenderTarget;
        return Texture::make(d.gpu, t, &why);
    };
    auto array = make(TextureType::k2DArray, 4, 2), planes = make(TextureType::k3D, 5, 1), cube = make(TextureType::kCube, 6, 1);
    CHECK(array != nullptr && planes != nullptr && cube != nullptr);
    if (array == nullptr || planes == nullptr || cube == nullptr) return;
    CHECK_EQ(array->slices(), 4u);
    std::vector<uint32_t> in(16 * 16), out(16 * 16);
    for (uint32_t i = 0; i < 256; i++) in[i] = 0x01000000u + i;
    CHECK(array->replaceSlices(1, 0, 0, 2, 16, 16, 1, in.data(), 64, 1024, &why));
    auto cb = d.queue->commandBuffer();
    using R = render::BlitRect;
    CHECK(cb->blit(*array, 1, R{4, 5, 8, 7, 2}, *planes, 0, R{1, 2, 8, 7, 3}, false));
    CHECK(cb->blit(*planes, 0, R{0, 0, 16, 16, 3}, *cube, 0, R{0, 0, 16, 16, 5}, false));
    CHECK(cb->blit(*cube, 0, R{1, 2, 8, 7, 5}, *cube, 0, R{2, 3, 8, 7, 5}, false));
    CHECK(cb->blit(*cube, 0, R{0, 0, 16, 16, 5}, *cube, 0, R{0, 0, 16, 16, 1}, false));   // (one rectangle in two faces: a copy)
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    for (uint32_t face = 0; face < 6; face++) {
        CHECK(cube->readSlices(0, 0, 0, face, 16, 16, 1, out.data(), 64, 1024, &why));
        uint32_t wrong = 0;
        for (uint32_t y = 0; y < 16; y++) {
            for (uint32_t x = 0; x < 16; x++) {
                const bool second = x >= 2 && x < 10 && y >= 3 && y < 10, first = x >= 1 && x < 9 && y >= 2 && y < 9;
                uint32_t want = second ? in[(y - 3 + 5) * 16 + x - 2 + 4] : first ? in[(y - 2 + 5) * 16 + x - 1 + 4] : 0;
                if (face != 1 && face != 5) want = 0;
                wrong += out[y * 16 + x] != want;
            }
        }
        CHECK_EQ(wrong, 0u);
    }
    // past the last of them
    auto bad = d.queue->commandBuffer();
    CHECK(!bad->blit(*cube, 0, R{0, 0, 16, 16, 6}, *cube, 0, R{0, 0, 16, 16, 0}, false));
    CHECK(bad->error().find("a copy from slice 6 of 6 into slice 0 of 6") != std::string::npos);
}

TEST(processor_copies_rows_between_a_buffer_and_a_texture) {
    Device d_;
    std::string why;
    // each: a texture, and where a picture of it goes in and comes out again. The strides are what a caller has: rows of
    // 64, of one pixel more than the picture, and at an address that is no whole number of pixels
    static const struct {
        const char* what;
        TextureType type;
        PixelFormat format;
        uint32_t side, depth, levels, level, x, y, z, w, h, d;
        uint64_t offset, bytesPerRow, bytesPerImage;
    } kCases[] = {
        {"aligned", TextureType::k2D, PixelFormat::kRGBA8Unorm, 32, 1, 1, 0, 3, 5, 0, 16, 9, 1, 64, 128, 0},
        {"rows of any length", TextureType::k2D, PixelFormat::kRGBA8Unorm, 32, 1, 2, 1, 1, 2, 0, 13, 7, 1, 20, 56, 0},
        {"an odd address", TextureType::k2D, PixelFormat::kRGBA8Unorm, 32, 1, 1, 0, 30, 0, 0, 2, 32, 1, 3, 9, 0},
        {"one row", TextureType::k2D, PixelFormat::kR8Unorm, 32, 1, 1, 0, 1, 31, 0, 31, 1, 1, 1, 0, 0},
        {"two layers", TextureType::k2DArray, PixelFormat::kRGBA8Unorm, 32, 4, 2, 1, 0, 0, 1, 16, 16, 2, 0, 64, 1024},
        {"a cube's face", TextureType::kCube, PixelFormat::kRGBA8Unorm, 16, 6, 1, 0, 4, 4, 5, 8, 8, 1, 128, 36, 0},
        {"planes", TextureType::k3D, PixelFormat::kRGBA32Float, 16, 5, 1, 0, 2, 3, 2, 11, 6, 3, 16, 192, 1200},
        {"blocks", TextureType::k2D, PixelFormat::kETC2_RGB8, 30, 1, 1, 0, 8, 4, 0, 22, 26, 1, 8, 56, 0},
    };
    for (const auto& c : kCases) {
        TextureDesc desc;
        desc.type = c.type;
        desc.format = c.format;
        desc.width = desc.height = c.side;
        desc.depth = c.depth;
        desc.mipLevels = c.levels;
        desc.usage = kTextureUsageRead;
        auto t = Texture::make(d_.gpu, desc, &why);
        CHECK(t != nullptr);
        if (t == nullptr) {
            std::printf("       %s: %s\n", c.what, why.c_str());
            continue;
        }
        const FormatInfo& f = t->info();
        const uint64_t row = uint64_t(blocksAcross(f, c.w)) * f.bytesPerPixel, rows = blocksDown(f, c.h);
        const uint64_t last = c.offset + (c.d - 1) * c.bytesPerImage + (rows - 1) * c.bytesPerRow + row;   // the last byte there is
        // the source holds rubbish when the copy is recorded, and what is to be copied when it runs
        auto now = newBuffer(d_.gpu, last, &why), from = newBuffer(d_.gpu, last, &why), out = newBuffer(d_.gpu, last + 64, &why);
        CHECK(now != nullptr && from != nullptr && out != nullptr);
        if (now == nullptr || from == nullptr || out == nullptr) return;
        auto *in = static_cast<uint8_t*>(now->contents()), *got = static_cast<uint8_t*>(out->contents());
        for (uint64_t i = 0; i < last; i++) in[i] = uint8_t(1 + (i * 7 + i / 251) % 200);
        memset(from->contents(), 0xee, last);
        memset(got, 0xaa, last + 64);
        CommandBuffer::RowsCopy r;
        r.buffer = from.get();
        r.offset = c.offset, r.bytesPerRow = c.bytesPerRow, r.bytesPerImage = c.bytesPerImage;
        r.texture = t.get();
        r.level = c.level, r.depth = c.d;
        r.at = render::BlitRect{c.x, c.y, c.w, c.h, c.z};
        auto cb = d_.queue->commandBuffer();
        CHECK(cb->copy(*now, 0, *from, 0, last));
        CHECK(cb->copyRows(r, true));
        r.buffer = out.get();
        CHECK(cb->copyRows(r, false));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s: %s\n", c.what, cb->error().c_str());
        // out again: the picture's bytes, and the caller's own between the rows untouched
        uint64_t wrong = 0;
        std::vector<uint8_t> want(last + 64, 0xaa);
        for (uint32_t z = 0; z < c.d; z++)
            for (uint64_t y = 0; y < rows; y++) memcpy(&want[c.offset + z * c.bytesPerImage + y * c.bytesPerRow], in + c.offset + z * c.bytesPerImage + y * c.bytesPerRow, row);
        for (uint64_t i = 0; i < last + 64; i++) wrong += want[i] != got[i];
        CHECK_EQ(wrong, 0u);
        // and in the texture itself: there, and nowhere else (a new texture is zeros, which the picture has none of)
        const auto* all = static_cast<const uint8_t*>(t->contents());
        uint64_t set = 0;
        for (uint64_t i = 0; i < t->buffer()->length(); i++) set += all[i] != 0;
        CHECK_EQ(set, row * rows * c.d);
        const uint64_t corner = t->levelAddress(c.level) - t->gpuAddress() + c.z * t->sliceBytes() + c.y / f.blockH * t->level(c.level).pitch + c.x / f.blockW * f.bytesPerPixel;
        CHECK(memcmp(all + corner, in + c.offset, row) == 0);
        if (wrong != 0) std::printf("       %s\n", c.what);
        // one byte less than it takes, or a slice too far: refused, nothing recorded
        auto bad = d_.queue->commandBuffer();
        r.buffer = from.get();
        r.offset++;
        CHECK(!bad->copyRows(r, true));
        CHECK(bad->error().find("byte buffer") != std::string::npos);
        auto far = d_.queue->commandBuffer();
        r.offset--;
        r.at.slice = c.depth - c.d + 1;
        CHECK(!far->copyRows(r, true));
    }
}

TEST(processor_copies_whole_blocks) {
    Device d;
    std::string why;
    TextureDesc desc;
    desc.format = PixelFormat::kASTC_6x6_LDR;
    desc.width = desc.height = 32;   // (6 blocks a side, the last of them 2 texels wide)
    desc.usage = kTextureUsageRead;
    auto a = Texture::make(d.gpu, desc, &why), b = Texture::make(d.gpu, desc, &why);
    CHECK(a != nullptr && b != nullptr);
    if (a == nullptr || b == nullptr) return;
    std::vector<uint8_t> in(6 * 6 * 16), out(6 * 6 * 16);
    for (size_t i = 0; i < in.size(); i++) in[i] = uint8_t(1 + i * 7 % 200);
    CHECK(a->replace(0, 0, 0, 32, 32, in.data(), 96, &why));
    auto cb = d.queue->commandBuffer();
    using R = render::BlitRect;
    CHECK(cb->blit(*a, 0, R{6, 12, 26, 12}, *b, 0, R{6, 0, 26, 12}, false));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK(b->read(0, 0, 0, 32, 32, out.data(), 96, &why));
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < 6 * 6 * 16; i++) wrong += out[i] != (i / 96 < 2 && i % 96 >= 16 ? in[i + 2 * 96] : 0);
    CHECK_EQ(wrong, 0u);
    // blocks whole, or none
    auto bad = d.queue->commandBuffer();
    CHECK(!bad->blit(*a, 0, R{3, 0, 6, 6}, *b, 0, R{0, 0, 6, 6}, false));
    CHECK(bad->error().find("whole 6 x 6 blocks") != std::string::npos);
}

TEST(processor_copies_textures) {
    Device d;
    const uint32_t W = 37, H = 23;
    auto a = d.texture(PixelFormat::kBGRA8Unorm, W, H), b = d.texture(PixelFormat::kBGRA8Unorm, H, W), c = d.texture(PixelFormat::kBGRA8Unorm, W, H);
    std::vector<uint32_t> in(W * H);
    std::mt19937 rng(1);
    for (uint32_t& x : in) x = uint32_t(rng());
    std::string why;
    CHECK(a->replace(0, 0, W, H, in.data(), 4 * W, &why));
    // a quarter turn and three more are where it began; so are two mirrors
    auto cb = d.queue->commandBuffer();
    render::Options turn;
    turn.rotate2d = 1;
    const render::BlitRect wide{0, 0, W, H}, tall{0, 0, H, W};
    CHECK(cb->blit(*a, 0, wide, *b, 0, tall, false, turn));
    turn.rotate2d = 3;
    CHECK(cb->blit(*b, 0, tall, *c, 0, wide, false, turn));
    finished(cb);
    std::vector<uint32_t> out(W * H), turned(W * H);
    CHECK(c->read(0, 0, W, H, out.data(), 4 * W, &why));
    CHECK(out == in);
    CHECK(b->read(0, 0, H, W, turned.data(), 4 * H, &why));
    CHECK(turned[0] == in[(H - 1) * W]);          // (turned right: the top left comes from the bottom left)
    cb = d.queue->commandBuffer();
    turn.rotate2d = 4;
    CHECK(cb->blit(*a, 0, wide, *c, 0, wide, false, turn));
    turn.rotate2d = 5;
    CHECK(cb->blit(*c, 0, render::BlitRect{1, 2, 10, 9}, *a, 0, render::BlitRect{5, 6, 10, 9}, false, turn));
    finished(cb);
    CHECK(a->read(0, 0, W, H, out.data(), 4 * W, &why));
    for (uint32_t y = 0; y < 9; y++) {
        for (uint32_t x = 0; x < 10; x++) CHECK_EQ(out[(6 + y) * W + 5 + x], in[(2 + 8 - y) * W + W - 1 - (1 + x)]);
    }
    // turned where it lies, whole and a part of it: as turned into another
    auto e = d.texture(PixelFormat::kBGRA8Unorm, W, W), f = d.texture(PixelFormat::kBGRA8Unorm, W, W);
    std::vector<uint32_t> square(W * W), there(W * W), here(W * W);
    for (uint32_t& x : square) x = uint32_t(rng());
    for (const render::BlitRect& part : {render::BlitRect{0, 0, W, W}, {3, 4, 20, 20}}) {
        for (const uint8_t rotation : {uint8_t(1), uint8_t(2), uint8_t(4)}) {
            CHECK(e->replace(0, 0, W, W, square.data(), 4 * W, &why) && f->replace(0, 0, W, W, square.data(), 4 * W, &why));
            cb = d.queue->commandBuffer();
            turn.rotate2d = rotation;
            CHECK(cb->blit(*e, 0, part, *f, 0, part, false, turn));
            CHECK(cb->blit(*e, 0, part, *e, 0, part, false, turn));
            finished(cb);
            CHECK(e->read(0, 0, W, W, here.data(), 4 * W, &why) && f->read(0, 0, W, W, there.data(), 4 * W, &why));
            CHECK(here == there && here != square);
        }
    }
    // a ramp halved is the mean of each four, and doubled stays between its neighbours
    auto ramp = d.texture(PixelFormat::kRGBA32Float, 16, 16), half = d.texture(PixelFormat::kRGBA32Float, 8, 8);
    std::vector<float> slope(16 * 16 * 4), g(8 * 8 * 4);
    for (uint32_t i = 0; i < 256; i++) slope[4 * i] = float(i % 16), slope[4 * i + 1] = float(i / 16), slope[4 * i + 3] = 1;
    CHECK(ramp->replace(0, 0, 16, 16, slope.data(), 256, &why));
    cb = d.queue->commandBuffer();
    CHECK(cb->blit(*ramp, 0, render::BlitRect{0, 0, 16, 16}, *half, 0, render::BlitRect{0, 0, 8, 8}, true));
    finished(cb);
    CHECK(half->read(0, 0, 8, 8, g.data(), 128, &why));
    for (uint32_t i = 0; i < 64; i++) {
        CHECK_EQ(g[4 * i], float(2 * (i % 8)) + 0.5f);
        CHECK_EQ(g[4 * i + 1], float(2 * (i / 8)) + 0.5f);
    }
}

// every thread of every group runs once and knows where it is; a barrier makes a group's threads wait for each other
TEST(processor_dispatches_and_waits_at_barriers) {
    using namespace cpu;
    Device d;
    Asm a;
    for (uint32_t c = 0; c < 3; c++) {
        // the thread's place in the grid: group * size + local
        a.op(kSystem, {0, kSysGroupX + c}), a.op(kSystem, {1, kSysSizeX + c}), a.op(kSystem, {2, kSysLocalX + c});
        a.op(kImul, {0, 0, 1}), a.op(kIadd, {3 + c, 0, 2});
        a.op(kSystem, {6 + c, kSysGroupsX + c}), a.op(kImul, {6 + c, 6 + c, 1});
    }
    a.op(kImul, {9, 5, 7}), a.op(kIadd, {9, 9, 4}), a.op(kImul, {9, 9, 6}), a.op(kIadd, {9, 9, 3});   // (z * height + y) * width + x
    // each writes its number into the group's memory; past the barrier it reads its neighbour's
    a.op(kSystem, {10, kSysLocalIndex}), a.op(kIshlI, {11, 10, 2});
    a.op(kStoreShared, {11, 0, 4, 9});
    a.op(kBarrier);
    a.op(kConst, {12, 4}), a.op(kIadd, {12, 12, 11}), a.op(kConst, {13, 60 * 4 - 1});
    a.op(kConst, {14, 60 * 4}), a.op(kUmod, {12, 12, 14});
    a.op(kLoadShared, {15, 12, 0, 4});
    a.op(kIshlI, {16, 9, 2});
    a.op(kConst, {17, 1});
    a.op(kSsboAtomic, {kNoSlot, kAtomicAdd, 0, 16, 0, 17, kNoSlot});
    a.op(kStoreSsbo, {1, 16, 0, 4, 15});
    a.flags = kHasBarrier;
    const auto& w = a.done();
    std::string why;
    CHECK(verified(w, w.size(), &why));
    if (!why.empty()) std::fprintf(stderr, "  %s\n", why.c_str());
    Kernel k{};
    k.words = w.data(), k.numWords = uint32_t(w.size()), k.name = "neighbour";
    k.localSizeVariable = true, k.numSsbos = 2, k.sharedSize = 60 * 4;
    const uint32_t groups[3] = {7, 5, 3}, local[3] = {5, 4, 3}, total = 7 * 5 * 3 * 60;
    auto counts = d.buffer(nullptr, total * 4), next = d.buffer(nullptr, total * 4);
    auto cb = d.queue->commandBuffer();
    CHECK(cb->dispatch(k, groups, local, std::vector<Binding>{Binding{counts.get(), 0}, Binding{next.get(), 0}}));
    finished(cb);
    const auto* n = static_cast<const uint32_t*>(counts->contents());
    const auto* m = static_cast<const uint32_t*>(next->contents());
    uint32_t wrong = 0, lost = 0;
    const uint32_t width = 35, height = 20;
    for (uint32_t i = 0; i < total; i++) {
        wrong += n[i] != 1;
        const uint32_t x = i % width, y = i / width % height, z = i / width / height;
        uint32_t index = (z % 3 * 4 + y % 4) * 5 + x % 5;
        index = (index + 1) % 60;
        const uint32_t nx = x / 5 * 5 + index % 5, ny = y / 4 * 4 + index / 5 % 4, nz = z / 3 * 3 + index / 20;
        lost += m[i] != (nz * height + ny) * width + nx;
    }
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(lost, 0u);
}

// Two targets over one memory and of different sizes are two passes: the second is drawn in its own window.
TEST(processor_tells_targets_of_one_memory_apart) {
    Device d;
    Pipeline p;
    constexpr uint32_t kSide = 512;
    auto memory = d.buffer(nullptr, kSide * kSide * 4);
    auto over = [&](uint32_t side) {
        TextureDesc t;
        t.format = PixelFormat::kRGBA8Unorm, t.width = t.height = side, t.usage = kTextureUsageRead | kTextureUsageRenderTarget;
        std::string why;
        auto x = Texture::overBuffer(memory, 0, kSide * 4, t, &why);
        if (x == nullptr) std::fprintf(stderr, "  %s\n", why.c_str());
        return x;
    };
    const auto small = over(64), large = over(kSide);
    CHECK(small != nullptr && large != nullptr);
    if (small == nullptr || large == nullptr) return;
    Scene s(d, PixelFormat::kRGBA8Unorm, 64, 64);
    s.pass.load = LoadAction::kLoad;
    for (const auto& t : {small, large}) {
        const float side = float(t->width());
        std::vector<Vertex> v = {at(0, 0, side, side), at(2 * side, 0, side, side), at(0, 2 * side, side, side)};
        for (Vertex& x : v) color(x, t == small ? 1 : 0, 0, 1, 1);
        s.pass.color0 = t.get();
        s.draw.viewport = Viewport{0, 0, side, side, 0, 1};
        s.add(p, v);
    }
    finished(s.cb);
    const auto* q = static_cast<const uint32_t*>(memory->contents());
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < kSide * kSide; i++) wrong += q[i] != 0xffff0000u;
    CHECK_EQ(wrong, 0u);
}

// Counts nobody can have meant, read from a buffer as the work runs: it is left undone, and the device is not held for years.
TEST(processor_leaves_a_dispatch_without_end) {
    using namespace cpu;
    Device d;
    Asm a;
    a.op(kConst, {0, 0}), a.op(kConst, {1, 1});
    a.op(kSsboAtomic, {kNoSlot, kAtomicAdd, 0, 0, 0, 1, kNoSlot});
    const auto& w = a.done();
    Kernel k{};
    k.words = w.data(), k.numWords = uint32_t(w.size()), k.name = "endless";
    k.localSizeVariable = true, k.numSsbos = 1;
    const uint32_t most = ~0u, counts[4][3] = {{most, most, most}, {1u << 31, 2, 1}, {65536, 65536, 65536}, {3, 2, 1}}, local[3] = {4, 1, 1};
    auto args = d.buffer(counts, sizeof counts), sum = d.buffer(nullptr, 4);
    for (uint32_t i = 0; i < 4; i++) {
        auto cb = d.queue->commandBuffer();
        Bindings b;
        b.buffers.push_back(Binding{sum.get(), 0});
        CHECK(cb->dispatchIndirect(k, *args, i * sizeof counts[0], local, b));
        finished(cb);
        CHECK_EQ(*static_cast<const uint32_t*>(sum->contents()), i == 3 ? 24u : 0u);
    }
}

// More triangles than a picture can have: an index buffer of one vertex, many times over
TEST(processor_leaves_a_draw_without_end) {
    Device d;
    Pipeline p;
    Scene s(d, PixelFormat::kRGBA8Unorm, 16, 16);
    s.draw.instanceCount = 1u << 14;
    s.add(p, {at(0, 0, 16, 16)}, std::vector<uint32_t>(3 << 18, 0));
    finished(s.cb);
    CHECK_EQ(s.pixels<uint32_t>()[0], 0u);
}

TEST(processor_believes_no_program_it_has_not_checked) {
    using namespace cpu;
    Asm a;
    a.op(kConst, {0, 1});
    a.op(kMov, {1, 0});
    std::vector<uint32_t> good = a.done();
    std::string why;
    CHECK(verified(good, good.size(), &why));
    std::mt19937 rng(2);
    uint32_t taken = 0;
    // any word of it changed: refused, or still inside its bounds (which is what running it relies on)
    for (uint32_t i = 0; i < 20000; i++) {
        std::vector<uint32_t> bad = good;
        bad[rng() % bad.size()] = i % 2 ? uint32_t(rng()) : uint32_t(rng() % 64);
        taken += verified(bad, bad.size(), &why);
    }
    CHECK(taken < 20000);
    for (size_t cut = 0; cut < good.size(); cut++) CHECK(!verified(good, cut, &why));
    // and a GPU's machine code is no program of this kind
    Device d;
    Kernel k{};
    const uint32_t words[64] = {0x03000000};
    k.words = words, k.numWords = 64, k.localSizeVariable = true, k.name = "adreno";
    const uint32_t one[3] = {1, 1, 1};
    auto cb = d.queue->commandBuffer();
    CHECK(!cb->dispatch(k, one, one, std::vector<Binding>{}));
    CHECK(cb->error().find("compiled for a GPU") != std::string::npos);
}

// A jump of a program goes to the end of its own side of a branch, or it is refused: anywhere else the interpreter would come to
// the end of a branch it is not in, or go round without a count of the turns.
TEST(processor_believes_no_jump_out_of_its_branch) {
    using namespace cpu;
    std::string why;
    struct Jump {
        uint32_t word, right;
    };
    std::vector<Jump> jumps;
    std::vector<uint32_t> starts;
    Asm a;
    auto op = [&](Op o, const std::vector<uint32_t>& v = {}) { starts.push_back(a.op(o, v)); return starts.back(); };
    op(kConst, {0, 1});
    const uint32_t loop = op(kLoop), first = op(kIf, {0, 0}), inner = op(kIf, {0, 0});
    op(kBreak);
    const uint32_t innerEnd = op(kEndIf, {0}), other = op(kElse, {0});
    op(kMov, {1, 0});
    const uint32_t end = op(kEndIf, {0}), again = op(kEndLoop, {loop + 1});
    a.w[inner + 2] = innerEnd, a.w[innerEnd + 1] = other, a.w[first + 2] = other, a.w[other + 1] = end, a.w[end + 1] = again;
    jumps = {{inner + 2, innerEnd}, {innerEnd + 1, other}, {first + 2, other}, {other + 1, end}, {end + 1, again}, {again + 1, loop + 1}};
    std::vector<uint32_t> w = a.done();
    CHECK(verified(w, w.size(), &why));
    for (const Jump& j : jumps) {
        CHECK_EQ(w[j.word], j.right);
        for (uint32_t to : starts) {
            // (the end of a branch may also name itself: no jump)
            const bool own = to + 1 == j.word && (w[to] & 0xffff) == kEndIf;
            std::vector<uint32_t> bad = w;
            bad[j.word] = to;
            CHECK_EQ(verified(bad, bad.size(), &why), to == j.right || own);
        }
    }
    // a second other side
    Asm b;
    b.op(kConst, {0, 1});
    const uint32_t from = b.op(kIf, {0, 0}), one = b.op(kElse, {0}), two = b.op(kElse, {0}), last = b.op(kEndIf, {0});
    b.w[from + 2] = one, b.w[one + 1] = two, b.w[two + 1] = b.w[last + 1] = last;
    const std::vector<uint32_t>& twice = b.done();
    CHECK(!verified(twice, twice.size(), &why));
}

// A program that is whole may still be another stage's: one that reads a varying where there is no triangle, or writes an output
// a fragment stage has no room for, is refused where it is to run.
TEST(processor_runs_no_program_as_another_stage) {
    using namespace cpu;
    auto runs = [](const std::vector<std::pair<Op, std::vector<uint32_t>>>& first, const std::vector<std::pair<Op, std::vector<uint32_t>>>& main) {
        Asm a;
        a.w.resize(kHeaderWords);
        for (const auto& [o, v] : first) a.op(o, v);
        a.begin();
        for (const auto& [o, v] : main) a.op(o, v);
        const std::vector<uint32_t>& w = a.done();
        std::string why;
        CHECK(verified(w, w.size(), &why));
        return runsAs(w.data());
    };
    constexpr uint32_t all = kRunsAsKernel | kRunsAsVertex | kRunsAsFragment;
    CHECK_EQ(runs({{kConst, {0, 1}}}, {{kMov, {1, 0}}}), all);
    CHECK_EQ(runs({}, {{kAttribute, {0, 0}}}), uint32_t(kRunsAsVertex));
    CHECK_EQ(runs({}, {{kVarying, {0, 0, kFlat}}}), uint32_t(kRunsAsFragment));
    CHECK_EQ(runs({}, {{kVaryingAt, {0, 0, kLinear, 0, 0}}}), uint32_t(kRunsAsFragment));
    CHECK_EQ(runs({}, {{kTarget, {0, 0, 0}}}), uint32_t(kRunsAsFragment));
    CHECK_EQ(runs({}, {{kOutput, {kOutSampleMask, 0}}}), uint32_t(kRunsAsVertex | kRunsAsFragment));
    CHECK_EQ(runs({}, {{kOutput, {kMaxFragmentOutputs, 0}}}), uint32_t(kRunsAsVertex));
    CHECK_EQ(runs({}, {{kAttribute, {0, 0}}, {kVarying, {0, 0, kFlat}}}), 0u);
    for (const auto& [o, v] : std::vector<std::pair<Op, std::vector<uint32_t>>>{{kVarying, {0, 0, kFlat}}, {kAttribute, {0, 0}}, {kTarget, {0, 0, 0}}, {kOutput, {0, 0}}, {kBarrier, {}}}) {
        CHECK_EQ(runs({{o, v}}, {}), 0u);
    }
    // a pipeline whose stages are the wrong way round, and one of them dispatched
    Device d;
    Pipeline p;
    Scene s(d, PixelFormat::kRGBA8Unorm, 16, 16);
    std::swap(p.p.vs.k, p.p.fs.k);
    Bindings vs, fs;
    auto v = d.buffer(nullptr, 3 * sizeof(Vertex));
    vs.buffers.push_back(Binding{v.get(), 0});
    s.draw.vertexCount = 3;
    CHECK(!s.cb->draw(p.p, s.pass, s.draw, vs, fs));
    CHECK(s.cb->error().find("cannot run as a vertex stage") != std::string::npos);
    auto cb = d.queue->commandBuffer();
    const uint32_t one[3] = {1, 1, 1};
    p.p.vs.k.localSizeVariable = true;
    CHECK(!cb->dispatch(p.p.vs.k, one, one, std::vector<Binding>{}));
    CHECK(cb->error().find("cannot run as a kernel") != std::string::npos);
}

// Numbers at the edge of what an instruction is asked for
TEST(processor_keeps_numbers_in_their_range) {
    using namespace cpu;
    const float inf = INFINITY;
    const struct { Op op; float a, r; } cases[] = {
        {kFfract, -1e-10f, 0x1.fffffep-1f}, {kFfract, -0.25f, 0.75f}, {kFfract, 8388607.5f, 0.5f}, {kFfract, 3.0f, 0.0f},
        {kFexp2, 128.0f, inf}, {kFexp2, -200.0f, 0.0f}, {kFexp2, 10.0f, 1024.0f}, {kFlog2, 0.0f, -inf}, {kFlog2, inf, inf}, {kFlog2, 1024.0f, 10.0f},
        {kFsign, -3.0f, -1.0f}, {kFround, 2.5f, 2.0f}, {kFsat, -1.0f, 0.0f}, {kFsat, 2.0f, 1.0f},
    };
    for (const auto& x : cases) {
        Asm a;
        a.op(kConst, {0, bits(x.a)}), a.op(x.op, {1, 0});
        const std::vector<uint32_t>& w = a.done();
        std::vector<uint32_t> slots(2 * kLanes);
        const Environment none;
        Batch b;
        b.words = w.data(), b.slots = slots.data(), b.env = &none, b.active = ~0u;
        start(b);
        CHECK(!run(b));
        for (uint32_t i = 0; i < kLanes; i++) CHECK_EQ(slots[kLanes + i], bits(x.r));
    }
}

// The short ways (cpu.hpp) against the long one: layers, triangles, colours, pictures and blends at random, into each of the
// formats, drawn twice; not a byte may differ.
TEST(processor_takes_short_ways_to_the_same_bytes) {
    Device d;
    const bool was = cpu::shortWays();
    uint32_t drawn = 0;
    for (uint32_t round = 0; round < rounds(); round++) {
        static const PixelFormat kTargets[] = {PixelFormat::kBGRA8Unorm, PixelFormat::kRGBA8Unorm, PixelFormat::kBGRA8UnormSrgb, PixelFormat::kRGBA8UnormSrgb,
                                               PixelFormat::kRGBA16Float, PixelFormat::kR8Unorm, PixelFormat::kRGB10A2Unorm, PixelFormat::kRGBA32Float};
        static const PixelFormat kImages[] = {PixelFormat::kBGRA8Unorm, PixelFormat::kRGBA8Unorm, PixelFormat::kR8Unorm, PixelFormat::kA8Unorm, PixelFormat::kBGRA8UnormSrgb, PixelFormat::kRGBA16Float};
        std::vector<uint8_t> first;
        std::vector<float> firstDepth;
        for (uint32_t pass = 0; pass < 2; pass++) {
            cpu::setShortWays(pass == 0);
            std::mt19937 rng(1000 + round);
            auto u = [&] { return float(rng() % 4096) / 4095.0f; };
            const uint32_t W = 60 + rng() % 200, H = 40 + rng() % 180, samples = round % 11 == 10 ? 4 : 1;
            const bool depth = round % 5 == 4;
            Scene s(d, kTargets[round % 8], W, H, samples, depth ? PixelFormat::kDepth32Float : PixelFormat(0));
            for (uint32_t c = 0; c < 4; c++) s.pass.clearColor[c] = u(), s.draw.blendColor[c] = u();
            std::vector<std::shared_ptr<Texture>> images;
            std::vector<std::unique_ptr<Sampler>> samplers;
            std::vector<std::unique_ptr<Pipeline>> pipelines;
            for (uint32_t i = 0; i < 14; i++) {
                const uint32_t kind = rng() % 8;
                const bool picture = kind >= 5;
                pipelines.push_back(std::make_unique<Pipeline>(picture ? Paint::kTexture : kind == 4 ? Paint::kFlat : kind == 3 && samples == 1 ? Paint::kKillHalf : Paint::kVarying));
                Pipeline& p = *pipelines.back();
                ColorBlend& b = p.p.blend;
                if (rng() % 3 != 0) {
                    b.enabled = true;
                    if (rng() % 2 != 0) b.srcRgb = b.srcAlpha = rng() % 2 ? 1 : 4, b.dstRgb = b.dstAlpha = 5;
                    else b.srcRgb = rng() % 15, b.dstRgb = rng() % 15, b.srcAlpha = rng() % 15, b.dstAlpha = rng() % 15, b.rgbOp = rng() % 5, b.alphaOp = rng() % 5;
                }
                if (rng() % 4 == 0) b.writeMask = rng() % 16;
                if (depth) s.draw.depth = DepthState{rng() % 8, rng() % 2 != 0};
                s.image = nullptr;
                // a layer on whole pixels or between them, one colour or four; or a triangle anywhere, its corners near and far
                const bool layer = rng() % 4 != 0, steady = rng() % 2 != 0 && !picture;
                const float z = u(), w = rng() % 4 == 0 ? 1.0f + 2 * u() : 1.0f;
                float x0 = float(rng() % W) - 20, y0 = float(rng() % H) - 20, x1 = x0 + float(1 + rng() % W), y1 = y0 + float(1 + rng() % H);
                if (rng() % 8 == 0) x0 = y0 = 0, x1 = float(W), y1 = float(H);
                if (rng() % 3 == 0) x0 += u(), y0 += u(), x1 += u(), y1 += u();
                std::vector<Vertex> v;
                if (layer) {
                    v = {at(x0, y0, W, H, z, w), at(x1, y0, W, H, z, w), at(x0, y1, W, H, z, w), at(x1, y1, W, H, z, w)};
                } else {
                    for (uint32_t k = 0; k < 4; k++) v.push_back(at(u() * 2 * W - W / 2, u() * 2 * H - H / 2, W, H, u(), 0.5f + 3 * u()));
                }
                float one[4] = {u() * 1.2f - 0.1f, u(), u(), rng() % 4 ? u() : 1.0f};
                for (uint32_t k = 0; k < 4; k++) {
                    if (steady) color(v[k], one[0], one[1], one[2], one[3]);
                    else color(v[k], u() * 1.4f - 0.2f, u(), u(), u());
                }
                if (picture) {
                    const uint32_t tw = rng() % 2 ? std::max(1u, uint32_t(x1 - x0)) : 1 + rng() % 90, th = rng() % 2 ? std::max(1u, uint32_t(y1 - y0)) : 1 + rng() % 90;
                    images.push_back(d.texture(kImages[rng() % 6], tw, th));
                    auto* bytes = static_cast<uint8_t*>(images.back()->contents());
                    const TextureLevel l = images.back()->level(0);
                    for (uint32_t y = 0; y < th; y++) {
                        for (uint32_t x = 0; x < tw * images.back()->info().bytesPerPixel; x++) bytes[l.offset + y * l.pitch + x] = uint8_t(rng());
                    }
                    if (images.back()->info().format == PixelFormat::kRGBA16Float) {
                        // (numbers, none of them endless or none at all: a share of nothing of those is no nothing, and where a
                        // picture lies on its pixels the short way does not ask the neighbours)
                        for (uint32_t y = 0; y < th; y++) {
                            for (uint32_t x = 0; x < tw * 4; x++) {
                                uint16_t h;
                                memcpy(&h, bytes + l.offset + y * l.pitch + 2 * x, 2);
                                h &= 0xbfff;
                                if (h == 0x8000) h = 0;      // (nor is -0 and a share of nothing of its neighbours -0)
                                memcpy(bytes + l.offset + y * l.pitch + 2 * x, &h, 2);
                            }
                        }
                    }
                    samplers.push_back(std::make_unique<Sampler>());
                    samplers.back()->desc.minFilter = samplers.back()->desc.magFilter = rng() % 3 != 0;
                    samplers.back()->desc.sAddress = rng() % 6, samplers.back()->desc.tAddress = rng() % 6;
                    s.image = images.back().get(), s.sampler = samplers.back().get();
                    const float reach = rng() % 4 == 0 ? 2.5f : 1.0f, from = reach > 1 ? -0.7f : 0.0f, tint = u();
                    for (uint32_t k = 0; k < 4; k++) color(v[k], from + (k & 1 ? reach : 0), from + (k & 2 ? reach : 0), 0, tint);
                }
                s.add(p, v, {0, 1, 2, 1, 3, 2});
                drawn++;
            }
            finished(s.cb);
            std::vector<uint8_t> out;
            if (samples == 1) {
                out = s.pixels<uint8_t>();
            } else {
                const auto* at = static_cast<const uint8_t*>(s.color->contents());
                out.assign(at, at + s.color->bytesPerRow() * H);
            }
            const std::vector<float> z = depth && samples == 1 ? s.pixels<float>(s.depth) : std::vector<float>();
            if (pass == 0) {
                first = out, firstDepth = z;
                continue;
            }
            uint32_t differ = 0;
            for (size_t k = 0; k < out.size(); k++) differ += out[k] != first[k];
            if (differ != 0) std::fprintf(stderr, "  round %u, %s %u x %u, %u samples: %u bytes of %zu differ\n", round, s.color->info().name, W, H, samples, differ, out.size());
            CHECK_EQ(differ, 0u);
            CHECK(z.size() == firstDepth.size() && memcmp(z.data(), firstDepth.data(), 4 * z.size()) == 0);
        }
    }
    cpu::setShortWays(was);
    CHECK_EQ(drawn, 28 * rounds());
}

TEST(processor_draws_where_no_gpu_is_driven) {
    // what the kernel's boot arguments ask for
    CHECK_EQ(arcturus_engine_processor_choice(nullptr), -1);
    CHECK_EQ(arcturus_engine_processor_choice(""), -1);
    CHECK_EQ(arcturus_engine_processor_choice("gpu=1 metal=1 fb_hz=120"), -1);
    CHECK_EQ(arcturus_engine_processor_choice("metal_cpu=1"), 1);
    CHECK_EQ(arcturus_engine_processor_choice("metal=1 metal_cpu=1 x=2"), 1);
    CHECK_EQ(arcturus_engine_processor_choice("metal=1 metal_cpu=0"), 0);
    CHECK_EQ(arcturus_engine_processor_choice("not_metal_cpu=1 metal=1"), -1);
    CHECK_EQ(arcturus_engine_processor_choice("not_metal_cpu=1 metal_cpu=0"), 0);
    CHECK_EQ(arcturus_engine_processor_choice("metal_cpu=10"), -1);
    CHECK_EQ(arcturus_engine_processor_choice("metal_cpu="), -1);
    // ...and with how many threads
    CHECK_EQ(arcturus_engine_processor_threads("metal=1 metal_threads=1 x=2"), 1u);
    CHECK_EQ(cpu::threadsNow(), 1u);
    CHECK_EQ(arcturus_engine_processor_threads("metal_threads=16"), 16u);
    CHECK_EQ(cpu::threadsNow(), cpu::workers());    // (never more than there are)
    for (const char* none : {"", "metal_threads=", "metal_threads=0", "metal_threads=17", "metal_threads=3x", "metal_threads=-1", "not_metal_threads=2",
                             "metal_threads=99999999999999999999999"}) {
        CHECK_EQ(arcturus_engine_processor_threads(none), 0u);
        CHECK_EQ(cpu::threadsNow(), cpu::workers());
    }
    CHECK_EQ(arcturus_engine_processor_threads(nullptr), 0u);
    CHECK_EQ(cpu::usualThreads(1), 1u);
    CHECK_EQ(cpu::usualThreads(2), 1u);
    CHECK_EQ(cpu::usualThreads(7), 4u);              // (the POCO X5 Pro: eight, and one is the loader's)
    CHECK_EQ(cpu::usualThreads(8), 4u);
}

TEST(processor_gives_threads_back_to_a_hot_phone) {
    using cpu::Heat;
    auto at = [](int32_t t) { return Heat{true, t, 700, 620, 950}; };
    CHECK_EQ(cpu::threadsFor(at(400), 8, 8), 8u);
    CHECK_EQ(cpu::threadsFor(at(650), 5, 8), 5u);    // (between the two marks: as it was)
    CHECK_EQ(cpu::threadsFor(at(700), 8, 8), 7u);
    CHECK_EQ(cpu::threadsFor(at(800), 1, 8), 1u);
    CHECK_EQ(cpu::threadsFor(at(950), 8, 8), 1u);
    CHECK_EQ(cpu::threadsFor(at(620), 3, 8), 4u);
    CHECK_EQ(cpu::threadsFor(Heat{}, 8, 8), 4u);     // (no thermometer)
    CHECK_EQ(cpu::threadsFor(Heat{}, 2, 8), 2u);
    CHECK_EQ(cpu::threadsFor(Heat{}, 1, 1), 1u);
    // a kernel that slows the cores itself: no threads given up too, until it can do no more
    auto held = [](int32_t t, int32_t step) { return Heat{true, t, 700, 620, 950, step, 9}; };
    CHECK_EQ(cpu::threadsFor(held(710, 1), 8, 8), 8u);
    CHECK_EQ(cpu::threadsFor(held(650, 3), 2, 8), 3u);
    CHECK_EQ(cpu::threadsFor(held(710, 9), 8, 8), 7u);
    CHECK_EQ(cpu::threadsFor(held(960, 3), 8, 8), 1u);

    // a phone that warms, boils and cools: every job done once whoever does it, and never by more threads than allowed
    static int32_t degrees;
    degrees = 400;
    cpu::setThermometer([](Heat* h) {
        *h = Heat{true, degrees, 700, 620, 950};
        return true;
    });
    const uint32_t most = cpu::workers();
    CHECK_EQ(cpu::threadsNow(), most);
    uint32_t before = most;
    for (uint32_t round = 0; round < 120; round++) {
        degrees = round < 40 ? 600 + int32_t(round) * 5 : round < 50 ? 960 : 500;
        std::vector<std::atomic<uint32_t>> done(200);
        std::atomic<uint32_t> seen{0};
        cpu::parallel(200, [&](uint32_t i, uint32_t worker) { done[i]++, seen |= 1u << worker; });
        const uint32_t may = round >= 40 && round < 50 ? 1 : degrees >= 700 ? std::max(before - 1, 1u) : degrees <= 620 ? std::min(before + 1, most) : before;
        CHECK_EQ(seen.load() >> may, 0u);
        for (auto& d : done) CHECK_EQ(d.load(), 1u);
        before = may;
    }
    CHECK_EQ(before, most);
    cpu::setThermometer(nullptr);
}

// A program that commits faster than the processor draws is held to a few command buffers, not to as many as it likes: what
// it shows is then never far behind what it was asked.
TEST(processor_is_not_left_behind_by_who_commits) {
    Device d;
    std::vector<std::shared_ptr<CommandBuffer>> all;
    auto memory = d.buffer(nullptr, 32 << 20);
    uint32_t most = 0;
    for (uint32_t i = 0; i < 40; i++) {
        auto cb = d.queue->commandBuffer();
        for (uint32_t k = 0; k < 4; k++) cb->fill(*memory, 0, 32 << 20, uint8_t(i));
        const auto before = std::chrono::steady_clock::now();
        cb->commit();
        // (a commit waits a second at most, Transport::catchUp, and a machine with other work may take longer to draw)
        const bool held = std::chrono::steady_clock::now() - before < std::chrono::seconds(1);
        all.push_back(cb);
        // the jobs' own fences: a command buffer's status is told by another thread, which may come late to it
        uint32_t waiting = 0;
        for (auto& c : all) waiting += d.gpu.wait(0, c->fenceNumber(), 0) != 0;
        if (held) most = std::max(most, waiting);
    }
    for (auto& c : all) {
        c->waitUntilCompleted();
        CHECK(c->status() == CommandBuffer::kCompleted);
    }
    CHECK(most <= Transport::kJobsAhead);
    CHECK_EQ(static_cast<const uint8_t*>(memory->contents())[123], 39u);
}

TEST(processor_is_left_alone_by_a_server_that_keeps_dying) {
    char dir[] = "/tmp/arcturus-starts-XXXXXX";
    CHECK(mkdtemp(dir) != nullptr);
    const std::string file = std::string(dir) + "/processor-starts-backboardd";
    auto start = [&](uint64_t now, const char* boot = "A") { return cpu::startAllowed(dir, "backboardd", boot, now); };
    // now and then is no loop
    for (uint64_t t = 10; t < 2000; t += 70) CHECK(start(t));
    // one after another is
    CHECK(start(5000));
    CHECK(start(5010));
    CHECK(start(5020));
    CHECK(start(5030));
    CHECK(!start(5040));
    CHECK(!start(90000));           // (for the rest of this boot)
    CHECK(cpu::startAllowed(dir, "SpringBoard", "A", 5040));
    CHECK(start(20, "B"));          // another boot starts afresh
    // a file of nonsense, and no directory, stand in nobody's way
    FILE* f = fopen(file.c_str(), "w");
    for (int i = 0; i < 2000; i++) fputc(i % 7 ? 'x' : '\n', f);
    fclose(f);
    CHECK(start(30, "B"));
    CHECK(cpu::startAllowed(nullptr, "backboardd", "B", 1));
    CHECK(cpu::startAllowed("/nowhere/at/all", "backboardd", "B", 1));
    unlink(file.c_str());
    unlink((std::string(dir) + "/processor-starts-SpringBoard").c_str());
    CHECK_EQ(rmdir(dir), 0);
}

// What the tests of whoever runs the engine's programs are made of: programs written by hand, so that none of it needs a
// compiler, and a device, a pipeline and a scene to draw them in.
#pragma once

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "adreno/a6xx.hpp"
#include "core/command.hpp"
#include "core/core_rs.hpp"
#include "core/gpu.hpp"
#include "core/render.hpp"
#include "core/texture.hpp"
#include "cpu/cpu.hpp"
#include "test.hpp"
#include "tests/vulkan/driver.hpp"

namespace programs {

using namespace arcturus::engine;

inline uint32_t bits(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

// what may run, by the interpreter's rules -- and by those of what writes a program down as SPIR-V, which are the same
inline bool verified(const std::vector<uint32_t>& w, size_t count, std::string* why) {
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

// (ARCTURUS_ENGINE_THROUGH_VULKAN=1: the same by way of vulkan/ and the test driver)
inline std::unique_ptr<Transport> openOne() {
#if defined(ARCTURUS_ENGINE_MESA) && defined(ARCTURUS_ENGINE_RUST)
    std::string why;
    if (vulkan::test::asked()) return vulkan::test::openDevice(&why);
#endif
    return cpu::openProcessor();
}
struct Device {
    Gpu gpu;
    std::shared_ptr<CommandQueue> queue;
    explicit Device(std::unique_ptr<Transport> on = openOne()) : gpu(std::move(on)) {
        std::string why;
        queue = CommandQueue::make(gpu, &why);
    }
    std::shared_ptr<Buffer> buffer(const void* bytes, size_t size) {
        std::string why;
        auto b = newBuffer(gpu, size, &why);
        if (bytes != nullptr) memcpy(b->contents(), bytes, size);
        return b;
    }
    // a texture's rows as they lie in memory, once the GPU's copy of them is there
    const uint8_t* rows(const Texture& t) {
        for (uint32_t l = 0; l < t.levels(); l++) gpu.transport().textureRead(t.root(), l, 0, t.slices());
        return static_cast<const uint8_t*>(t.contents());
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
inline void finished(const std::shared_ptr<CommandBuffer>& cb) {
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
inline Vertex at(float x, float y, float width, float height, float z = 0, float w = 1) {
    return Vertex{{(2 * x / width - 1) * w, (1 - 2 * y / height) * w, z * w, w}, {0, 0, 0, 0}};
}
inline void color(Vertex& v, float r, float g, float b, float a) { v.v[0] = r, v.v[1] = g, v.v[2] = b, v.v[3] = a; }

// ARCTURUS_ENGINE_ROUNDS=N: the scenes at random of the test below, for a longer look than a run of all the tests takes
inline uint32_t rounds() {
    const char* e = getenv("ARCTURUS_ENGINE_ROUNDS");
    return e != nullptr ? uint32_t(atoi(e)) : 260;
}

inline ColorBlend adding() {
    ColorBlend b;
    b.enabled = true, b.srcRgb = b.dstRgb = b.srcAlpha = b.dstAlpha = 1;
    return b;
}

}  // namespace programs

// The road from Metal to Vulkan (vulkan/) where no comparison of pictures goes: devices that can do less, streams that are
// not what they should be, and what waits for what. The driver is tests/vulkan's, which holds each call to the specification.
#if defined(ARCTURUS_ENGINE_MESA) && defined(ARCTURUS_ENGINE_RUST)
#include <random>

#include "tests/programs.hpp"
#include "vulkan/device.hpp"
#include "vulkan/stream.hpp"

using namespace arcturus::engine;
using namespace programs;
using vulkan::test::complaints;

namespace {

// a device of this kind, and the driver's own again when it goes
struct As {
    explicit As(const vulkan::test::Device& d) { vulkan::test::setDevice(d); }
    ~As() { vulkan::test::setDevice({}); }
};

// a driver, and what it was told
struct Told {
    std::vector<std::vector<uint64_t>> plays;
    std::vector<uint64_t> memory;   // the sizes of the pieces given, in order; the first is numbered 1
};
class Listening final : public vulkan::Link {
public:
    Listening(std::unique_ptr<Link> to, Told* told) : to_(std::move(to)), told_(told) {}
    const vulkan::Caps& caps() const override { return to_->caps(); }
    const char* device() const override { return to_->device(); }
    void* allocate(uint64_t bytes, uint32_t* memory) override {
        void* at = to_->allocate(bytes, memory);
        told_->memory.push_back(bytes);
        return at;
    }
    void release(uint32_t memory) override { to_->release(memory); }
    bool play(const std::vector<const vulkan::Stream*>& streams, std::string* why) override {
        told_->plays.emplace_back();
        for (const vulkan::Stream* s : streams) told_->plays.back().insert(told_->plays.back().end(), s->words().begin(), s->words().end());
        return to_->play(streams, why);
    }

private:
    std::unique_ptr<Link> to_;
    Told* told_;
};

std::unique_ptr<vulkan::Link> openLink(bool foreign) {
    std::string why;
    auto l = vulkan::openDriver(vulkan::test::driver(), foreign, &why);
    if (l == nullptr) std::fprintf(stderr, "  %s\n", why.c_str());
    CHECK(l != nullptr);
    return l;
}

// one of everything: a triangle over a cleared target, tested by depth, textured, counted, and copied about
void drawAll(const Device& dev) {
    Device& d = const_cast<Device&>(dev);
    const uint32_t W = 64, H = 48;
    const std::vector<Vertex> corner = {at(0, 0, W, H), at(2 * W, 0, W, H), at(0, 2 * H, W, H)};
    std::vector<Vertex> v = corner;
    for (Vertex& x : v) color(x, 0.25f, 0.5f, 0.75f, 1);
    Scene s(d, PixelFormat::kRGBA8Unorm, W, H, 1, PixelFormat::kDepth32FloatStencil8);
    auto counter = d.buffer(nullptr, 16);
    s.draw.visibility = counter.get(), s.draw.visibilityMode = 2, s.draw.visibilityReset = true;
    s.draw.depth.compare = 3, s.draw.depth.write = true;
    Pipeline plain, reading(Paint::kTexture), fetching(Paint::kTarget);
    s.add(plain, v, {0, 1, 2});
    s.add(fetching, v);
    s.draw.visibilityMode = 0;
    Scene t(d, PixelFormat::kRGBA8Unorm, W, H);
    t.cb = s.cb;
    SamplerDesc how;
    Sampler sampler;
    std::string why;
    CHECK(makeSampler(how, &sampler, &why));
    t.image = s.color.get(), t.sampler = &sampler;
    t.add(reading, v);
    render::Options turn;
    turn.rotate2d = 1;
    auto turned = d.texture(PixelFormat::kRGBA8Unorm, H, W);
    CHECK(t.cb->blit(*t.color, 0, render::BlitRect{0, 0, W, H}, *turned, 0, render::BlitRect{0, 0, H, W}, false, turn));
    auto rows = d.buffer(nullptr, 4 * W * H + 3);
    CommandBuffer::RowsCopy c;
    c.buffer = rows.get(), c.offset = 3, c.bytesPerRow = 4 * W, c.texture = t.color.get(), c.depth = 1, c.at = render::BlitRect{0, 0, W, H};
    CHECK(t.cb->copyRows(c, false));
    CHECK(t.cb->fill(*rows, 1, 9, 7));
    finished(t.cb);
    CHECK_EQ(static_cast<const uint64_t*>(counter->contents())[0], uint64_t(W) * H);
    // half over itself, then through the texture and its tint of 1
    const auto got = t.pixels<uint8_t>();
    CHECK(got[0] >= 127 && got[0] <= 128 && got[1] == 255 && got[2] == 255);
}

// a kernel that puts the red of texture 0's first texel into buffer 0
struct Looks {
    Asm code;
    Kernel k{};
    Looks() {
        using namespace cpu;
        code.op(kConst, {0, 0}), code.op(kConst, {1, 0});
        code.op(kTex, {4, 5, 6, 7, 0, 0, kTexSample | uint32_t(kTexDim2D) << kTexDimShift, 0, 1, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot,
                       kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot});
        code.op(kStoreSsbo, {0, 0, 0, 4, 4});
        const std::vector<uint32_t>& w = code.done();
        k.words = w.data(), k.numWords = uint32_t(w.size()), k.name = "looks";
        k.localSizeVariable = true, k.numSsbos = 1, k.samplerMask = 1;
        k.textures[0].kind = kTexSampled, k.textures[0].dim = kTexDim2D, k.textures[0].element = kElemFloat, k.textures[0].read = 1;
    }
};

}  // namespace

TEST(vulkan_asks_for_nothing_it_may_not) {
    complaints(true);
    for (const vulkan::test::Device& kind : {vulkan::test::Device{}, vulkan::test::Device{256, 256}, vulkan::test::Device{4, 4}, vulkan::test::Device{64, 16, false, false, false}}) {
        As as(kind);
        std::string why;
        Device d(vulkan::test::openDevice(&why));
        drawAll(d);
    }
    // (closed with nothing of its own left behind)
    CHECK_EQ(complaints(true), 0u);
}

// What is read is waited for by who writes next, in the same image, buffer and pass or in another
TEST(vulkan_waits_for_who_reads) {
    complaints(true);
    std::string why;
    {
        Device d(vulkan::test::openDevice(&why));
        const uint32_t W = 32, H = 32;
        std::vector<Vertex> v = {at(0, 0, W, H), at(2 * W, 0, W, H), at(0, 2 * H, W, H)};
        for (Vertex& x : v) color(x, 0.5f, 0.5f, 0.5f, 1);
        Pipeline plain, reading(Paint::kTexture);
        SamplerDesc how;
        Sampler sampler;
        CHECK(makeSampler(how, &sampler, &why));
        Looks looks;
        Scene a(d, PixelFormat::kRGBA8Unorm, W, H), b(d, PixelFormat::kRGBA8Unorm, W, H);
        b.cb = a.cb;
        b.image = a.color.get(), b.sampler = &sampler;
        for (uint32_t round = 0; round < 3; round++) {
            a.pass.load = b.pass.load = LoadAction::kClear;
            a.add(plain, v);     // written, then sampled, then written again
            b.add(reading, v);
        }
        // copied into, sampled by a draw and then by a kernel, and copied into again: that waits for the kernel too
        auto grey = d.buffer(nullptr, 4 * W * H);
        memset(grey->contents(), 128, grey->length());
        CommandBuffer::RowsCopy c;
        c.buffer = grey.get(), c.bytesPerRow = 4 * W, c.texture = a.color.get(), c.depth = 1, c.at = render::BlitRect{0, 0, W, H};
        for (Vertex& x : v) color(x, 0.5f, 0.5f, 0.5f, 1);
        CHECK(a.cb->copyRows(c, true));
        b.pass.load = LoadAction::kClear;
        b.add(reading, v);
        auto seen = d.buffer(nullptr, 4);
        Bindings given;
        given.buffers.push_back(Binding{seen.get(), 0});
        given.textures.push_back(a.color.get()), given.samplers.push_back(&sampler);
        const uint32_t one[3] = {1, 1, 1};
        CHECK(a.cb->dispatch(looks.k, one, one, given));
        // (from another image: a buffer's own wait for the kernel would hide that this one's is missing)
        CHECK(a.cb->blit(*b.color, 0, render::BlitRect{0, 0, W, H}, *a.color, 0, render::BlitRect{0, 0, W, H}, false));
        CHECK(a.cb->blit(*a.color, 0, render::BlitRect{0, 0, 16, 16}, *a.color, 0, render::BlitRect{8, 8, 16, 16}, false));   // onto itself
        finished(a.cb);
        CHECK_EQ(b.pixels<uint8_t>()[0], 128);
        CHECK_EQ(*static_cast<const uint32_t*>(seen->contents()), bits(128 / 255.0f));
    }
    CHECK_EQ(complaints(true), 0u);
}

// A stream comes out of another process's memory (stream.hpp): whatever is in it, the driver is asked for nothing it may
// not be, and what is wrong is refused
TEST(vulkan_believes_no_stream) {
    complaints(true);
    Told told;
    {
        Device d(vulkan::openDevice(std::make_unique<Listening>(openLink(false), &told)));
        drawAll(d);
    }
    CHECK_EQ(complaints(true), 0u);
    CHECK(!told.plays.empty());
    const char* e = getenv("ARCTURUS_ENGINE_ROUNDS");
    const uint32_t rounds = e != nullptr ? uint32_t(atoi(e)) : 300;
    std::mt19937 rng(20);
    vulkan::test::Device strange;
    strange.strange = true;
    As as(strange);
    uint32_t refused = 0;
    for (uint32_t round = 0; round < rounds; round++) {
        auto link = openLink(true);
        if (link == nullptr) return;
        for (const uint64_t bytes : told.memory) {
            uint32_t id;
            CHECK(link->allocate(bytes, &id) != nullptr);
        }
        // (rows at an address are a stream's of the same process: here they get memory)
        uint32_t rows = 0;
        CHECK(link->allocate(1 << 20, &rows) != nullptr);
        bool ok = true;
        std::string why;
        for (const std::vector<uint64_t>& play : told.plays) {
            std::vector<uint32_t> w(2 * play.size());
            memcpy(w.data(), play.data(), 8 * play.size());
            // (but a shader's record: its SPIR-V, and what is said of it, a driver has to take at its word)
            std::vector<size_t> places;
            for (size_t at = 0; at < w.size();) {
                const size_t length = w[at + 1] / 4;
                if (w[at] == uint32_t(vulkan::Op::kUpload) || w[at] == uint32_t(vulkan::Op::kDownload)) {
                    auto* r = reinterpret_cast<vulkan::RowsRecord*>(&w[at + 2]);
                    if (r->memory.memory == 0) r->memory = {rows, 0, 0};
                }
                if (w[at] == uint32_t(vulkan::Op::kShader)) places.push_back(at);
                else for (size_t i = 0; i < length; i++) places.push_back(at + i);
                at += length;
            }
            for (uint32_t n = rng() % 3; n != 0 && !places.empty(); n--) {
                uint32_t& x = w[places[rng() % places.size()]];
                switch (rng() % 5) {
                case 0: x = uint32_t(rng()); break;
                case 1: x ^= 1u << rng() % 32; break;
                case 2: x = 0; break;
                case 3: x = uint32_t(rng() % 80); break;
                default: x += uint32_t(rng() % 9) - 4; break;
                }
            }
            vulkan::Stream s;
            s.take(w.data(), w.size() / 2);
            ok = link->play({&s}, &why) && ok;
        }
        refused += !ok;
        if (const unsigned wrong = complaints(true)) {
            std::fprintf(stderr, "  round %u: %u calls that Vulkan does not allow (%s)\n", round, wrong, why.c_str());
            CHECK_EQ(wrong, 0u);
        }
    }
    CHECK(refused > rounds / 10 && refused < rounds);
    complaints(true);
}
#endif

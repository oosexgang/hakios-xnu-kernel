// The road from Metal to Vulkan (vulkan/) where no comparison of pictures goes: devices that can do less, streams that are
// not what they should be, and what waits for what. The driver is tests/vulkan's, which holds each call to the specification.
#if defined(ARCTURUS_ENGINE_MESA) && defined(ARCTURUS_ENGINE_RUST)
#include <random>
#include <unistd.h>
#ifdef __APPLE__
#include <IOSurface/IOSurfaceRef.h>
#endif

#include "tests/programs.hpp"
#include "tests/vulkan/far.hpp"
#include "vulkan/device.hpp"
#include "vulkan/driver/replay.hpp"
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
    bool sharesAddresses() const override { return to_->sharesAddresses(); }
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
    for (const vulkan::test::Device& kind : {vulkan::test::Device{}, vulkan::test::Device{256, 256}, vulkan::test::Device{4, 4}, vulkan::test::Device{64, 16, false, false, false, false}}) {
        As as(kind);
        std::string why;
        Device d(vulkan::test::openDevice(&why));
        drawAll(d);
    }
    // (closed with nothing of its own left behind)
    CHECK_EQ(complaints(true), 0u);
}

// A GPU's SIMD-groups have the lanes they have: every operation across them, on groups of 32 that were asked for and of
// what a phone has where none may be, the last group with only some of its lanes
TEST(vulkan_groups_are_as_wide_as_the_gpus) {
    using namespace cpu;
    constexpr uint32_t kThreads = 40, kResults = 20;
    struct Groups {
        Asm code;
        Kernel k{};
        uint32_t next = 0;
        uint32_t slot() { return next++; }
        uint32_t number(uint32_t v) { const uint32_t s = slot(); return code.op(kConst, {s, v}), s; }
        uint32_t system(uint32_t which) { const uint32_t s = slot(); return code.op(kSystem, {s, which}), s; }
        uint32_t of(Op op, std::vector<uint32_t> a) { const uint32_t s = slot(); a.insert(a.begin(), s); return code.op(op, a), s; }
        explicit Groups(bool ballots, bool shuffles) {
            const uint32_t i = system(kSysLocalIndex), v = of(kIadd, {of(kImul, {i, i}), number(3)}), none = number(0);
            const uint32_t third = of(kIeq, {of(kUmod, {i, number(3)}), none}), all = of(kIeq, {none, none}), few = of(kIlt, {i, number(8)});
            uint32_t one = number(1);
            const uint32_t results[kResults] = {
                system(kSysLane), system(kSysSubgroupId), system(kSysNumSubgroups), system(kSysLanes),
                of(kReduce, {v, kReduceAll, kRedIadd, 0}), of(kReduce, {v, kScanInclusive, kRedIadd, 0}), of(kReduce, {v, kScanExclusive, kRedIadd, 0}),
                of(kReduce, {v, kReduceAll, kRedUmax, 0}), of(kReduce, {v, kReduceAll, kRedIadd, 4}), of(kReduce, {v, kScanExclusive, kRedUmin, 0}),
                of(kIand, {of(kVoteAny, {few}), one}), of(kIand, {of(kVoteAll, {few}), one}), of(kIand, {of(kElect, {}), one}), of(kReadFirst, {v}),
                of(kQuadSwap, {v, 1}), of(kQuadSwap, {v, 2}), of(kQuadSwap, {v, 3}), of(kQuadRead, {v, number(2)}),
                ballots ? of(kIadd, {of(kBallot, {third}), of(kBitCount, {of(kBallot, {all})})}) : none, shuffles ? of(kShuffle, {v, number(37)}) : none,
            };
            const uint32_t to = of(kImul, {i, number(4 * kResults)});
            for (uint32_t n = 0; n < kResults; n++) code.op(kStoreSsbo, {0, to, 4 * n, 4, results[n]});
            const std::vector<uint32_t>& w = code.done();
            k.words = w.data(), k.numWords = uint32_t(w.size()), k.name = "groups";
            k.localSizeVariable = true, k.numSsbos = 1;
        }
    };
    auto run = [&](const vulkan::test::Device& kind, const Groups& g, uint32_t expected, std::vector<uint32_t>* out, std::string* said) {
        As as(kind);
        std::string why;
        Device d(vulkan::test::openDevice(&why));
        CHECK_EQ(d.gpu.transport().lanes(), expected);
        auto to = d.buffer(nullptr, 4 * kThreads * kResults);
        Bindings b;
        b.buffers.push_back(Binding{to.get(), 0});
        auto cb = d.queue->commandBuffer();
        const uint32_t one[3] = {1, 1, 1}, local[3] = {kThreads, 1, 1};
        const bool ok = cb->dispatch(g.k, one, local, b);
        *said = cb->error();
        if (!ok) return false;
        finished(cb);
        const auto* w = static_cast<const uint32_t*>(to->contents());
        out->assign(w, w + kThreads * kResults);
        return true;
    };
    complaints(true);
    std::vector<uint32_t> got;
    std::string said;
    const Groups whole(true, true);
    for (uint32_t lanes : {32u, 16u, 8u, 4u}) {
        vulkan::test::Device kind;
        kind.subgroups = lanes == 32;
        if (lanes != 32) kind.lanes = lanes;
        CHECK(run(kind, whole, lanes, &got, &said));
        if (!said.empty()) std::fprintf(stderr, "  %u lanes: %s\n", lanes, said.c_str());
        if (got.size() != kThreads * kResults) continue;
        auto v = [](uint32_t t) { return t * t + 3; };
        for (uint32_t t = 0; t < kThreads; t++) {
            const uint32_t own = t % lanes, first = t - own, end = std::min(kThreads, first + lanes), quad = t & ~3u;
            uint32_t sum = 0, upTo = 0, before = 0, most = 0, least = ~0u, thirds = 0;
            for (uint32_t o = first; o < end; o++) {
                if (o < t) before += v(o), least = std::min(least, v(o));
                if (o <= t) upTo += v(o);
                sum += v(o), most = std::max(most, v(o)), thirds |= uint32_t(o % 3 == 0) << (o - first);
            }
            const uint32_t expected[kResults] = {
                own, t / lanes, (kThreads + lanes - 1) / lanes, lanes, sum, upTo, before, most, v(quad) + v(quad + 1) + v(quad + 2) + v(quad + 3), least,
                first < 8, end <= 8, own == 0, v(first), v(t ^ 1), v(t ^ 2), v(t ^ 3), v(quad + 2), thirds + (end - first), v(first + (37 & (lanes - 1))),
            };
            for (uint32_t n = 0; n < kResults; n++) {
                if (got[t * kResults + n] != expected[n]) std::fprintf(stderr, "  %u lanes, thread %u, result %u: %u, not %u\n", lanes, t, n, got[t * kResults + n], expected[n]);
                CHECK_EQ(got[t * kResults + n], expected[n]);
            }
        }
    }
    // what a GPU has not is refused, and only that
    vulkan::test::Device wide, still;
    wide.subgroups = false, wide.lanes = 64;
    still.subgroups = false, still.lanes = 16, still.operations = 0xff & ~0x30u;
    CHECK(!run(wide, whole, 64, &got, &said) && said.find("32 lanes or fewer") != std::string::npos);
    CHECK(!run(still, whole, 16, &got, &said) && said.find("shuffles") != std::string::npos);
    CHECK(run(still, Groups(true, false), 16, &got, &said));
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

namespace {
// the engine's end of a wire to FAR, and what went over it
class Over final : public vulkan::Wire {
public:
    explicit Over(vulkan::test::Far& far) : to(far) {}
    bool ask(vulkan::Ask what, const uint64_t* in, uint32_t count, const void* data, size_t bytes, uint64_t out[2], void* answer, size_t* answered) override {
        there += what == vulkan::Ask::kPlayThere, along += what == vulkan::Ask::kPlay;
        if (what == vulkan::Ask::kPlay || what == vulkan::Ask::kPlayThere) told += "p";
        CHECK(bytes <= vulkan::kWireMost);
        return to.ask(what, in, count, data, bytes, out, answer, answered);
    }
    bool drawing(const std::vector<uint32_t>& surfaces, uint32_t) override { return shown.insert(shown.end(), surfaces.begin(), surfaces.end()), told += "<", true; }
    void drawn(uint32_t) override { told += ">"; }

    vulkan::test::Far& to;
    uint32_t there = 0, along = 0;
    std::vector<uint32_t> shown;
    std::string told;   // in order: a surface being drawn, streams played, drawn
};
}  // namespace

// The driver on the far side of a wire (vulkan/wire.hpp): the same work, short streams and long ones, and all given back
TEST(vulkan_draws_from_afar) {
    complaints(true);
    for (const bool hardware : {false, true}) {
        std::string why;
        auto far = std::make_unique<vulkan::test::Far>(64 << 20, hardware);
        const uint64_t all = far->region->left();
        {
            auto wire = std::make_unique<Over>(*far);
            Over& w = *wire;
            Device d(vulkan::openDevice(vulkan::openRemote(std::move(wire), &why)));
            CHECK(d.gpu.transport().driverName() != nullptr && strcmp(d.gpu.transport().driverName(), "a driver for tests") == 0);
            drawAll(d);
            CHECK(w.along != 0 && w.there == 0);
            // (the same triangle until a stream does not go with a call)
            const uint32_t W = 32, H = 32;
            std::vector<Vertex> v = {at(0, 0, W, H), at(2 * W, 0, W, H), at(0, 2 * H, W, H)};
            for (Vertex& x : v) color(x, 1, 0.5f, 0, 1);
            Pipeline plain;
            Scene s(d, PixelFormat::kRGBA8Unorm, W, H);
            for (uint32_t i = 0; i < 400; i++) s.add(plain, v);
            finished(s.cb);
            CHECK(w.there != 0);
            CHECK_EQ(s.pixels<uint8_t>()[0], 255);
        }
        CHECK_EQ(far->mapped, 0);
        far->served = nullptr;
        CHECK_EQ(far->region->left(), all);
    }
    CHECK_EQ(complaints(true), 0u);
}

#ifdef __APPLE__
// An IOSurface's rows are where another process may not look: what is drawn over them keeps the rest, and what lies beside the
// picture in each row is nobody's to write
TEST(vulkan_draws_into_a_surface) {
    complaints(true);
    const int32_t W = 64, H = 40, bpp = 4, code = 'BGRA', pitch = 64 * 4 + 64;
    const void* keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfacePixelFormat, kIOSurfaceBytesPerRow};
    const int32_t values[] = {W, H, bpp, code, pitch};
    const void* numbers[5];
    for (uint32_t i = 0; i < 5; i++) numbers[i] = CFNumberCreate(nullptr, kCFNumberSInt32Type, &values[i]);
    CFDictionaryRef how = CFDictionaryCreate(nullptr, keys, numbers, 5, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    IOSurfaceRef surface = IOSurfaceCreate(how);
    CHECK(surface != nullptr);
    if (surface == nullptr) return;
    const size_t row = IOSurfaceGetBytesPerRow(surface);
    CHECK(row >= size_t(pitch));
    std::vector<uint8_t> seen[2];
    for (const bool distant : {false, true}) {
        IOSurfaceLock(surface, 0, nullptr);
        auto* rows = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(surface));
        for (size_t i = 0; i < row * H; i++) rows[i] = uint8_t(i * 7);
        IOSurfaceUnlock(surface, 0, nullptr);
        std::string why;
        vulkan::test::Far far(32 << 20, true);
        auto wire = std::make_unique<Over>(far);
        Over& w = *wire;
        {
            Device d(vulkan::openDevice(distant ? vulkan::openRemote(std::move(wire), &why) : openLink(false)));
            TextureDesc is;
            is.format = PixelFormat::kBGRA8Unorm, is.width = W, is.height = H;
            is.usage = kTextureUsageRenderTarget | kTextureUsageRead;
            Scene s(d, PixelFormat::kBGRA8Unorm, W, H);
            s.color = Texture::wrapSurface(d.gpu, IOSurfaceGetID(surface), is, &why);
            if (s.color == nullptr) std::fprintf(stderr, "  %s\n", why.c_str());
            CHECK(s.color != nullptr);
            if (s.color == nullptr) return;
            s.pass.color0 = s.color.get();
            s.pass.load = LoadAction::kLoad;
            std::vector<Vertex> v = {at(0, 0, W, H), at(W, 0, W, H), at(0, H, W, H)};   // half of it
            for (Vertex& x : v) color(x, 1, 0.5f, 0, 1);
            Pipeline plain;
            s.add(plain, v);
            finished(s.cb);
            // (whoever shows the surface knew before the drawing began, and that it was done after it)
            if (distant) CHECK(w.told == "<p>" && w.shown == std::vector<uint32_t>{IOSurfaceGetID(surface)});
        }
        IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr);
        rows = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(surface));
        seen[distant].assign(rows, rows + row * H);
        CHECK(rows[0] == 0 && (rows[1] == 127 || rows[1] == 128) && rows[2] == 255 && rows[3] == 255);
        const size_t last = row * (H - 1) + 4 * (W - 1), beside = row * 3 + 4 * W;
        CHECK(rows[last] == uint8_t(last * 7) && rows[beside] == uint8_t(beside * 7));
        IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
    }
    CHECK(seen[0] == seen[1]);
    CFRelease(surface), CFRelease(how);
    for (const void* x : numbers) CFRelease(x);
    CHECK_EQ(complaints(true), 0u);
}
#endif

// Who asks is another program: a call that is not what it should be is refused, and nothing of another's is had by one
TEST(vulkan_serves_nobody_more_than_his_own) {
    using vulkan::Ask;
    complaints(true);
    {
        vulkan::test::Far far(4 << 20, true);
        uint64_t out[2];
        uint8_t answer[256];
        size_t length = sizeof answer;
        auto ask = [&](Ask what, std::vector<uint64_t> in, const std::vector<uint64_t>& data = {}) {
            length = sizeof answer;
            return far.ask(what, in.data(), uint32_t(in.size()), data.data(), 8 * data.size(), out, answer, &length);
        };
        CHECK(!ask(Ask::kAllocate, {65536}));             // (nothing before it is opened)
        CHECK(!ask(Ask::kOpen, {vulkan::kWireVersion + 1}));
        CHECK(ask(Ask::kOpen, {vulkan::kWireVersion}));
        CHECK_EQ(length, sizeof(vulkan::Hello));
        CHECK(!ask(Ask::kOpen, {vulkan::kWireVersion}));
        CHECK(!ask(Ask::kAllocate, {}) && !ask(Ask::kAllocate, {0}) && !ask(Ask::kAllocate, {~0ull}) && !ask(Ask::kAllocate, {(2 << 20) + 1}));
        CHECK(ask(Ask::kAllocate, {100}));
        const uint64_t first = out[0];
        auto* at = reinterpret_cast<uint8_t*>(uintptr_t(out[1]));
        memset(at, 0xee, 100);
        CHECK(ask(Ask::kAllocate, {2 << 20 >> 1}));
        const uint64_t second = out[0];
        CHECK(!ask(Ask::kAllocate, {(1 << 20) + 65536}));  // (half of the region is the most)
        // past the 100 bytes that are its own there is room that is not
        auto copy = [&](uint64_t from, uint64_t offset, uint64_t to, uint64_t bytes) {
            vulkan::Stream s;
            s.add(vulkan::Op::kCopy, vulkan::CopyRecord{vulkan::Place{uint32_t(from), 0, offset}, vulkan::Place{uint32_t(to), 0, 0}, bytes});
            return ask(Ask::kPlay, {}, s.words()) && out[0] == 1;
        };
        CHECK(copy(first, 0, second, 96));
        CHECK(!copy(first, 4, second, 100) && length != 0);
        CHECK(!copy(first, 104, second, 4) && !copy(77, 0, second, 4) && !copy(first, 0, 0, 4));
        CHECK(!ask(Ask::kPlay, {}) && !ask(Ask::kPlayThere, {second, 0}) && !ask(Ask::kPlayThere, {second, 4, 1}) && !ask(Ask::kPlayThere, {second, 0, 0}));
        CHECK(!ask(Ask::kPlayThere, {second, 0, ~0ull}) && !ask(Ask::kPlayThere, {second, 1 << 20, 1}) && !ask(Ask::kPlayThere, {99, 0, 1}));
        CHECK(!ask(Ask(9), {1}));
        CHECK(!ask(Ask::kRelease, {99}) && ask(Ask::kRelease, {first}) && !ask(Ask::kRelease, {first}));
        CHECK(!copy(first, 0, second, 4));
        // what comes after it holds nothing of what was there
        CHECK(ask(Ask::kAllocate, {65536}));
        CHECK_EQ(reinterpret_cast<uint8_t*>(uintptr_t(out[1])), at);
        CHECK(std::all_of(at, at + 65536, [](uint8_t b) { return b == 0; }));
    }
    CHECK_EQ(complaints(true), 0u);
}

// What one program's driver compiled the next one's need not, nor the next start's; and a file that is not whole is no use
TEST(vulkan_compiles_once) {
    complaints(true);
    std::string why;
    auto draw = [&](vulkan::test::Far& far) {
        vulkan::test::compiledAnew();
        {
            Device d(vulkan::openDevice(vulkan::openRemote(std::make_unique<Over>(far), &why)));
            drawAll(d);
        }
        far.served = std::make_unique<vulkan::Served>(vulkan::test::driver(), *far.region);
        return vulkan::test::compiledAnew();
    };
    std::vector<uint8_t> file;
    {
        vulkan::test::Far far(64 << 20, true);
        CHECK(draw(far) != 0);
        CHECK_EQ(draw(far), 0u);
        file = far.compiled.file();
    }
    vulkan::test::Far next(64 << 20, true);
    std::vector<uint8_t> spoiled = file;
    spoiled.back() ^= 1;
    CHECK(!next.compiled.take(spoiled) && !next.compiled.take({file.begin(), file.end() - 1}) && !next.compiled.take({}) && next.compiled.have().empty());
    CHECK(next.compiled.take(file));
    CHECK_EQ(draw(next), 0u);
    CHECK_EQ(complaints(true), 0u);
}

// Scenes written down and done again elsewhere come out the same, and a picture that does not is told of. With
// ARCTURUS_ENGINE_TRY=FILE, that file's scenes (compare's, ARCTURUS_ENGINE_CAPTURE)
TEST(vulkan_does_it_again) {
    complaints(true);
    auto read = [](const char* path) {
        std::vector<uint8_t> all;
        FILE* f = std::fopen(path, "rb");
        CHECK(f != nullptr);
        uint8_t part[4096];
        for (size_t n; f != nullptr && (n = std::fread(part, 1, sizeof part, f)) != 0;) all.insert(all.end(), part, part + n);
        if (f != nullptr) std::fclose(f);
        return all;
    };
    auto again = [](const std::vector<uint8_t>& file, std::vector<vulkan::Verdict>* all, std::string* why) {
        vulkan::test::Far far(512 << 20, true);
        auto link = vulkan::openOverRegion(vulkan::test::driver(), *far.region, why);
        return link != nullptr && vulkan::replay(file, *link, [&](const vulkan::Verdict& v) { all->push_back(v); }, why);
    };
    As as(vulkan::test::Device{});
    std::string why;
    std::vector<vulkan::Verdict> all;
    char path[] = "/tmp/arcturus-scenes-XXXXXX";
    const int fd = mkstemp(path);
    CHECK(fd >= 0);
    close(fd);
    for (const char* name : {"one", "two"}) {
        // (a file has what one device was given)
        Device d(vulkan::test::openCapture(path, &why));
        vulkan::test::scene(name);
        drawAll(d);
    }
    std::vector<uint8_t> file = read(path);
    unlink(path);
    CHECK(again(file, &all, &why));
    CHECK(all.size() == 1 && all[0].scene == "two" && all[0].refused.empty() && all[0].words != 0 && all[0].near == 0 && all[0].far == 0);
    all.clear();
    CHECK(!again({file.begin(), file.end() - 8}, &all, &why) && !again({}, &all, &why));
    // the last thing expected, another
    size_t last = 0;
    for (size_t at = 8; at < file.size();) {
        vulkan::Item i;
        memcpy(&i, &file[at], sizeof i);
        at += sizeof i;
        if (i.what == vulkan::Item::kExpect) last = at;
        if (i.what != vulkan::Item::kAllocate && i.what != vulkan::Item::kRelease) at += size_t((i.bytes + 7) / 8 * 8);
    }
    CHECK(last != 0);
    file[last] ^= 0x80;
    all.clear();
    CHECK(again(file, &all, &why) && all.size() == 1 && all[0].far == 1 && !all[0].first.empty());
    if (const char* given = getenv("ARCTURUS_ENGINE_TRY")) {
        all.clear();
        why.clear();
        CHECK(again(read(given), &all, &why));
        uint32_t same = 0;
        for (const vulkan::Verdict& v : all) {
            same += v.far + v.near == 0 && v.refused.empty();
            if (v.far + v.near != 0 || !v.refused.empty()) std::fprintf(stderr, "  %s: %llu of %llu far, %llu near %s %s\n", v.scene.c_str(), (unsigned long long)v.far, (unsigned long long)v.words, (unsigned long long)v.near, v.refused.c_str(), v.first.c_str());
        }
        std::fprintf(stderr, "  %zu scenes, %u the same %s\n", all.size(), same, why.c_str());
        CHECK(same == all.size());
    }
    CHECK_EQ(complaints(true), 0u);
}

// A GPU that never answers is left alone, with the memory it may still write; whoever drew with it is told so and goes on
TEST(vulkan_gives_up_a_gpu_that_hangs) {
    complaints(true);
    vulkan::test::Far far(4 << 20, true);
    const uint64_t all = far.region->left();
    auto ask = [&](vulkan::Ask what, std::vector<uint64_t> in, const std::vector<uint64_t>& data, std::string* said) {
        uint64_t out[2];
        char answer[256];
        size_t length = sizeof answer;
        const bool ok = far.ask(what, in.data(), uint32_t(in.size()), data.data(), 8 * data.size(), out, answer, &length);
        return said->assign(answer, ok ? length : 0), ok ? out[0] : 0;
    };
    std::string said;
    ask(vulkan::Ask::kOpen, {vulkan::kWireVersion}, {}, &said);
    const uint64_t memory = ask(vulkan::Ask::kAllocate, {65536}, {}, &said);
    CHECK(memory != 0);
    vulkan::Stream s;
    s.add(vulkan::Op::kCopy, vulkan::CopyRecord{vulkan::Place{uint32_t(memory), 0, 0}, vulkan::Place{uint32_t(memory), 0, 4096}, 4096});
    CHECK_EQ(ask(vulkan::Ask::kPlay, {}, s.words(), &said), 1u);
    {
        vulkan::test::Device hung;
        hung.hangs = true;
        As as(hung);
        CHECK(ask(vulkan::Ask::kPlay, {}, s.words(), &said) == 0 && said.find("has not answered") != std::string::npos);
        CHECK(ask(vulkan::Ask::kPlay, {}, s.words(), &said) == 0 && said.find("stopped answering") != std::string::npos);
    }
    far.served = nullptr;
    CHECK_EQ(far.region->left(), all - 65536);   // (what the GPU may still write is nobody's)
    CHECK_EQ(complaints(true), 0u);
    vulkan::test::forget();
}

// A GPU that does not see the processor's writes is found out before anybody draws with it
TEST(vulkan_tries_the_region_first) {
    complaints(true);
    for (const bool hardware : {false, true}) {
        std::string why, name;
        vulkan::test::Far far(1 << 20, hardware);
        CHECK(vulkan::regionWorks(vulkan::test::driver(), far.given, &name, &why));
        CHECK(name == "a driver for tests" && far.given.at[0] == 0);
        vulkan::test::Device old;
        old.stale = true;
        As as(old);
        CHECK(!vulkan::regionWorks(vulkan::test::driver(), far.given, &name, &why));
        CHECK(why.find("do not see") != std::string::npos);
    }
    CHECK_EQ(complaints(true), 0u);
}
#endif

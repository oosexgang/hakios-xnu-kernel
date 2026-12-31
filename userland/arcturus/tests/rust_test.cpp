// The parts of the core that are in Rust (rust/), held to the C++ they came from: the same bytes to both, and the same
// answer from both, the refusals' words with them. Nothing in a build without RUST=1.
//
//   ARCTURUS_ENGINE_METALLIBS=LIST  a file with a path on each line: those libraries too, whole (none is in the repository)
#ifdef ARCTURUS_ENGINE_RUST

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <set>

#include "core/core_rs.hpp"
#include "adreno/descriptors.hpp"
#include "adreno/dispatch_packets.hpp"
#include "adreno/draw_buffers.hpp"
#include "adreno/draw_packets.hpp"
#include "adreno/draw_groups.hpp"
#include "adreno/gmem_tiles.hpp"
#include "adreno/stage_state.hpp"
#include "core/dispatch_state.hpp"
#include "core/clears.hpp"
#include "core/copy_state.hpp"
#include "core/region.hpp"
#include "core/draw_state.hpp"
#include "core/pass_state.hpp"
#include "core/texture_state.hpp"
#include "core/tile_choice.hpp"
#include "core/gpu_lists.hpp"
#include "core/layout.hpp"
#include "compiler/link.hpp"
#include "adreno/pass_packets.hpp"
#include "adreno/registers.hpp"
#include "adreno/tile_packets.hpp"
#include "core/pvrtc.hpp"
#include "core/rows.hpp"
#include "cpu/assemble.hpp"
#include "cpu/blend.hpp"
#include "cpu/cover.hpp"
#include "cpu/cpu.hpp"
#include "cpu/depth.hpp"
#include "cpu/attributes.hpp"
#include "cpu/blit.hpp"
#include "cpu/pixels.hpp"
#include "cpu/setup.hpp"
#include "cpu/target.hpp"
#include "cpu/groups.hpp"
#include "cpu/tile.hpp"
#include "cpu/vertices.hpp"
#include "adreno/a6xx.hpp"
#include "core/metallib.hpp"
#include "adreno/pm4.hpp"
#include "test.hpp"

using namespace arcturus::engine;

namespace {
void put(std::vector<uint8_t>& v, size_t at, uint64_t x, int bytes) {
    for (int i = 0; i < bytes; i++) v[at + size_t(i)] = uint8_t(x >> 8 * i);
}

// a library of COUNT functions, a module apiece, some in LLVM's wrapper; with FAT, inside a universal file
std::vector<uint8_t> library(uint32_t count, bool fat) {
    std::vector<uint8_t> list(4), modules;
    put(list, 0, count, 4);
    for (uint32_t i = 0; i < count; i++) {
        std::vector<uint8_t> module(20 + i % 13, uint8_t(i));
        if (i % 2 == 0) put(module, 0, 0x0B17C0DE, 4), put(module, 8, 16, 4), put(module, 12, 4, 4);
        std::vector<uint8_t> e(4);
        auto tag = [&](const char* name, std::vector<uint8_t> value) {
            e.insert(e.end(), name, name + 4);
            e.push_back(uint8_t(value.size())), e.push_back(uint8_t(value.size() >> 8));
            e.insert(e.end(), value.begin(), value.end());
        };
        const std::string name = "function_" + std::to_string(i);
        tag("NAME", std::vector<uint8_t>(name.c_str(), name.c_str() + name.size() + 1));
        tag("TYPE", {uint8_t(i % 7)});
        if (i % 3 != 0) tag("VERS", {2, 0, 8, 0, 4, 0, uint8_t(i), 0});
        std::vector<uint8_t> place(24), size(8);
        put(place, 16, modules.size(), 8), put(size, 0, module.size(), 8);
        tag("OFFT", place), tag("MDSZ", size);
        e.insert(e.end(), {'E', 'N', 'D', 'T'});
        put(e, 0, e.size(), 4);
        list.insert(list.end(), e.begin(), e.end());
        modules.insert(modules.end(), module.begin(), module.end());
    }
    std::vector<uint8_t> f(0x58);
    memcpy(f.data(), "MTLB", 4);
    put(f, 4, 0x00028001, 4);
    put(f, 0x18, f.size(), 8), put(f, 0x20, list.size() - 4, 8);
    put(f, 0x48, f.size() + list.size(), 8), put(f, 0x50, modules.size(), 8);
    f.insert(f.end(), list.begin(), list.end());
    f.insert(f.end(), modules.begin(), modules.end());
    if (!fat) return f;
    std::vector<uint8_t> u(28);
    const uint32_t head[] = {0xcafebabe, 1, 0x01000017, 0, 28, uint32_t(f.size()), 0};
    for (size_t i = 0; i < 7; i++) put(u, 4 * i, __builtin_bswap32(head[i]), 4);
    u.insert(u.end(), f.begin(), f.end());
    return u;
}

// what both readers make of DATA; the number of functions, or -1 where both refused it
int both(const uint8_t* data, size_t size) {
    MetalLibrary cpp, rust;
    const bool good = cpp.parseCpp(data, size);
    CHECK_EQ(rust.parseRust(data, size), good);
    CHECK(cpp.why() == rust.why());
    CHECK_EQ(cpp.functions().size(), rust.functions().size());
    if (!good || cpp.functions().size() != rust.functions().size()) return -1;
    CHECK(cpp.version(0) == rust.version(0) && cpp.version(1) == rust.version(1));
    for (size_t i = 0; i < cpp.functions().size(); i++) {
        const MetalFunction &a = cpp.functions()[i], &b = rust.functions()[i];
        CHECK(a.name == b.name && a.type == b.type && memcmp(a.air, b.air, sizeof(a.air)) == 0);
        CHECK(a.moduleOffset == b.moduleOffset && a.moduleSize == b.moduleSize);
        const uint8_t *p = nullptr, *q = nullptr;
        uint64_t n = 0, m = 0;
        const bool has = cpp.bitcodeCpp(a, &p, &n);
        CHECK_EQ(rust.bitcodeRust(b, &q, &m), has);
        CHECK(p == q && n == m);
    }
    return int(cpp.functions().size());
}
}  // namespace

TEST(rust_reads_a_metallib_as_cpp_does) {
    for (bool fat : {false, true}) {
        CHECK_EQ(both(library(0, fat).data(), library(0, fat).size()), 0);
        const std::vector<uint8_t> whole = library(40, fat);
        CHECK_EQ(both(whole.data(), whole.size()), 40);
        // (each copy as long as it says and no longer, so that a sanitizer sees a read past it)
        const std::vector<uint8_t> small = library(3, fat);
        for (size_t n = 0; n < small.size(); n++) both(std::vector<uint8_t>(small.begin(), small.begin() + long(n)).data(), n);
        for (size_t at = 0; at < small.size(); at++) {
            for (int value = 0; value < 256; value++) {
                std::vector<uint8_t> bad = small;
                bad[at] = uint8_t(value);
                both(bad.data(), bad.size());
            }
        }
        // several bytes at once, and whole words of a size or a place
        std::mt19937 random(fat ? 2 : 1);
        for (int round = 0; round < 100000; round++) {
            std::vector<uint8_t> bad = small;
            for (uint32_t k = random() % 4; k-- != 0;) bad[random() % bad.size()] = uint8_t(random());
            const size_t at = random() % (bad.size() - 8);
            const uint64_t words[] = {0, 1, ~0ull, ~0ull - 3, bad.size(), bad.size() - at, 1ull << 32, 0x7fffffffffffffffull};
            put(bad, at, words[random() % 8], random() % 2 ? 8 : 4);
            both(bad.data(), bad.size());
        }
    }
    CHECK_EQ(both(nullptr, 0), -1);
}

TEST(rust_reads_the_libraries_it_is_given_as_cpp_does) {
    const char* list = getenv("ARCTURUS_ENGINE_METALLIBS");
    if (list == nullptr) return;
    std::ifstream paths(list);
    int files = 0, refused = 0;
    long functions = 0;
    double cpp = 0, rust = 0;
    for (std::string path; std::getline(paths, path);) {
        std::ifstream f(path, std::ios::binary);
        const std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        const auto* bytes = reinterpret_cast<const uint8_t*>(data.data());
        const int n = both(bytes, data.size());
        files++, n < 0 ? void(refused++) : void(functions += n);
        MetalLibrary l;
        const auto a = std::chrono::steady_clock::now();
        for (int i = 0; i < 20; i++) l.parseCpp(bytes, data.size());
        const auto b = std::chrono::steady_clock::now();
        for (int i = 0; i < 20; i++) l.parseRust(bytes, data.size());
        const auto c = std::chrono::steady_clock::now();
        cpp += std::chrono::duration<double, std::milli>(b - a).count() / 20;
        rust += std::chrono::duration<double, std::milli>(c - b).count() / 20;
    }
    printf("  %d libraries, %d refused by both, %ld functions; read in %.2f ms by C++, %.2f ms by Rust\n", files, refused, functions, cpp, rust);
    CHECK(files != 0);
}

TEST(rust_cuts_a_stream_as_cpp_does) {
    std::mt19937 random(3);
    for (int round = 0; round < 300; round++) {
        pm4::Stream s;
        const std::vector<uint32_t> values(400, 0x70108000u);   // (words that look like headers: none is to be taken for one)
        while (s.size() < 6000) {
            if (random() % 2) s.registers(random() & 0x3ffff, values.data(), 1 + random() % 300);
            else s.packet(random() & 0x7f, values.data(), random() % 60);
        }
        for (uint32_t max : {128u, 200u, 1000u, 5999u, uint32_t(s.size()), pm4::kMaxIbWords}) {
            CHECK(pm4::ibRunsRust(s.words(), max) == pm4::ibRunsCpp(s.words(), max));
        }
    }
    CHECK(pm4::ibRunsRust({}, 128).empty());
}

TEST(rust_chooses_from_the_pool_as_cpp_does) {
    std::mt19937 random(4);
    for (int round = 0; round < 20000; round++) {
        std::vector<PooledBo> pool(random() % 40);
        uint64_t bytes = 0;
        // (sizes near one another and near 64 KB, where the rule changes; few enough for one to be there twice)
        for (PooledBo& p : pool) p = PooledBo{random(), random() % 2, (1 + random() % 24) * 0x4000ull, 0, nullptr}, bytes += p.size;
        for (uint64_t pages = 0; pages < 26; pages++) {
            CHECK_EQ(gpu_lists::pickRust(pool, pages * 0x4000, round % 2), gpu_lists::pickCpp(pool, pages * 0x4000, round % 2));
        }
        const uint64_t most = random() % (bytes + 1);
        const size_t count = random() % 41;
        CHECK_EQ(gpu_lists::surplusRust(pool, bytes, most, count), gpu_lists::surplusCpp(pool, bytes, most, count));
        CHECK_EQ(gpu_lists::surplusRust(pool, bytes, ~0ull, 256), size_t(0));
    }
}

TEST(rust_decodes_pvrtc_as_cpp_does) {
    std::mt19937 random(6);
    for (uint32_t bpp : {2u, 4u}) {
        for (uint32_t w = 1; w <= 72; w++) {
            for (uint32_t h = 1; h <= 72; h += 1 + random() % 3) {
                CHECK_EQ(uint64_t(arcturus_rs_pvrtc_blocks_reached(w, h, bpp)), pvrtc::blocksReached(w, h, bpp));
                std::vector<uint8_t> blocks(8 * pvrtc::blocksReached(w, h, bpp)), a(size_t(w) * h * 4), b(a.size(), 1);
                for (uint8_t& x : blocks) x = uint8_t(random());
                pvrtc::decodeCpp(blocks.data(), w, h, bpp, a.data());
                pvrtc::decodeRust(blocks.data(), w, h, bpp, b.data());
                CHECK(a == b);
            }
        }
        if (getenv("ARCTURUS_ENGINE_BENCH") != nullptr) {
            std::vector<uint8_t> blocks(8 * pvrtc::blocksReached(1024, 1024, bpp)), a(1024 * 1024 * 4);
            for (uint8_t& x : blocks) x = uint8_t(random());
            const auto t0 = std::chrono::steady_clock::now();
            pvrtc::decodeCpp(blocks.data(), 1024, 1024, bpp, a.data());
            const auto t1 = std::chrono::steady_clock::now();
            pvrtc::decodeRust(blocks.data(), 1024, 1024, bpp, a.data());
            const auto t2 = std::chrono::steady_clock::now();
            printf("  1024 x 1024 at %u bits: %.1f ms by C++, %.1f ms by Rust\n", bpp, std::chrono::duration<double, std::milli>(t1 - t0).count(),
                   std::chrono::duration<double, std::milli>(t2 - t1).count());
        }
    }
}

TEST(rust_lays_out_a_pass_as_cpp_does) {
    using render::GmemPlan;
    auto same = [](const GmemPlan& a, const GmemPlan& b) {
        return memcmp(a.base, b.base, sizeof(a.base)) == 0 && memcmp(a.room, b.room, sizeof(a.room)) == 0 && memcmp(a.bpp, b.bpp, sizeof(a.bpp)) == 0 &&
               a.depthBase == b.depthBase && a.depthRoom == b.depthRoom && a.depthBpp == b.depthBpp && a.stencilBase == b.stencilBase &&
               a.stencilRoom == b.stencilRoom && a.stencilBpp == b.stencilBpp && a.unplanned == b.unplanned && a.square == b.square &&
               memcmp(a.area, b.area, sizeof(a.area)) == 0 && a.x0 == b.x0 && a.y0 == b.y0 && a.binW == b.binW && a.binH == b.binH && a.cols == b.cols &&
               a.rows == b.rows;
    };
    std::mt19937 random(7);
    int none = 0, laid = 0;
    for (int round = 0; round < 300000; round++) {
        // the attachments' first shares, some left out
        GmemPlan a;
        a.samples = 1u << random() % 3;
        a.square = random() % 2;
        for (uint32_t i = 0; i < 8; i++) {
            if (i != 0 && random() % 3 != 0) continue;
            a.bpp[i] = (random() % 2 ? 4 : 8) * a.samples;
            if (i != 0 && random() % 4 == 0) a.unplanned |= 1u << i;
        }
        if (random() % 2) a.depthBpp = 4 * a.samples;
        if (random() % 2) a.stencilBpp = a.samples;
        GmemPlan b = a;
        render::gmemFirstSharesCpp(&a);
        render::gmemFirstSharesRust(&b);
        CHECK(same(a, b));
        const uint32_t W = 1 + random() % (round % 5 == 0 ? 0x3fff : 1300), H = 1 + random() % (round % 5 == 0 ? 0x3fff : 2600);
        // the whole window, then a pass's end: the room of what it did not touch, and the bins over what it did
        for (int step = 0; step < 3; step++) {
            uint32_t area[4] = {0, 0, W - 1, H - 1};
            if (step != 0) area[0] = random() % W, area[1] = random() % H, area[2] = area[0] + random() % (W - area[0]), area[3] = area[1] + random() % (H - area[1]);
            const bool fits = render::gmemTilesCpp(&a, area);
            CHECK_EQ(render::gmemTilesRust(&b, area), fits);
            CHECK(same(a, b));
            fits ? laid++ : none++;
            const uint32_t touched = 1u | random();
            CHECK_EQ(render::gmemShareRust(&b, touched), render::gmemShareCpp(&a, touched));
            CHECK(same(a, b));
        }
    }
    CHECK(laid > 100000 && none > 100);   // (both answers were seen)
}

TEST(rust_finds_the_pixels_a_draw_can_touch_as_cpp_does) {
    std::mt19937_64 random(41);
    uint32_t wrong = 0, seen = 0, none = 0;
    const double odd[] = {0.0, -0.0, 0.5, -0.5, 1e-300, 1e300, -1e300, 1e308, INFINITY, -INFINITY, NAN, 4294967295.0, 4294967296.5};
    for (int round = 0; round < 2000000; round++) {
        const uint32_t W = random() % 60 == 0 ? 0 : 1 + uint32_t(random() % (random() % 2 ? 40 : 4096)), H = 1 + uint32_t(random() % (random() % 2 ? 40 : 4096));
        const auto number = [&](uint32_t size) {
            if (random() % 40 == 0) return odd[random() % std::size(odd)];
            const double v = double(int64_t(random() % (2 * size + 2)) - int64_t(size / 2));
            return random() % 2 ? v : v + double(random() % 1000) / 1000;
        };
        render::Seen s = {{number(W), number(H), number(W), number(H)}, {}, {W, H}};
        if (random() % 2) {
            for (uint32_t i = 0; i < 4; i++) s.scissor[i] = random() % 60 == 0 ? uint32_t(random()) : uint32_t(random() % ((i % 2 ? H : W) + 1));
        }
        uint32_t a[4] = {7, 7, 7, 7}, b[4] = {7, 7, 7, 7};
        const bool any = render::drawAreaCpp(s, a);
        wrong += render::drawAreaRust(s, b) != any || memcmp(a, b, sizeof a) != 0;
        any ? seen++ : none++;
    }
    CHECK_EQ(wrong, 0u);
    CHECK(seen > 100000 && none > 100000);
}

TEST(rust_lays_out_a_texture_as_cpp_does) {
    std::mt19937_64 random(8);
    std::vector<const FormatInfo*> formats;
    for (uint32_t f = 1; f < 700; f++) {
        if (const FormatInfo* i = formatInfo(PixelFormat(f))) formats.push_back(i);
    }
    CHECK(formats.size() > 100);
    auto same = [](const TextureLevel& a, const TextureLevel& b) { return a.offset == b.offset && a.pitch == b.pitch && a.width == b.width && a.height == b.height; };
    auto alike = [](const layout::Plane& a, const layout::Plane& b) { return a.pitch == b.pitch && a.bytes == b.bytes; };
    uint32_t wrong = 0, over = 0;
    for (int round = 0; round < 400000; round++) {
        const FormatInfo& f = *formats[random() % formats.size()];
        const uint32_t w = 1 + random() % (random() % 2 ? 16384 : 80), h = 1 + random() % (random() % 2 ? 16384 : 80);
        const uint32_t levels = random() % 16, level = random() % 17, samples = 1u << random() % 4;
        wrong += layout::pitchCpp(f, w) != layout::pitchRust(f, w);
        wrong += !same(layout::levelCpp(f, w, h, levels, level), layout::levelRust(f, w, h, levels, level));
        wrong += !same(layout::depthLevelCpp(f, w, h, level), layout::depthLevelRust(f, w, h, level));
        wrong += layout::bytesCpp(f, w, h, levels) != layout::bytesRust(f, w, h, levels);
        wrong += !alike(layout::depthPlaneCpp(f.bytesPerPixel, w, h, samples), layout::depthPlaneRust(f.bytesPerPixel, w, h, samples));
        wrong += !alike(layout::stencilPlaneCpp(w, h, samples), layout::stencilPlaneRust(w, h, samples));
        // strides of every size, for some of which 64 bits are not enough
        const uint64_t rows = random() % 9, row = random() >> random() % 64, stride = random() >> random() % 64, images = random() % 4, apart = random() >> random() % 64;
        uint64_t a = 1, b = 2;
        const bool fits = layout::reachCpp(rows, row, stride, images, apart, &a);
        wrong += layout::reachRust(rows, row, stride, images, apart, &b) != fits || (fits && a != b);
        over += !fits;
    }
    CHECK_EQ(wrong, 0u);
    CHECK(over > 1000);
}

TEST(rust_links_two_stages_as_cpp_does) {
    using namespace render;
    std::mt19937 random(9);
    uint32_t wrong = 0, seen[9] = {};
    for (int round = 0; round < 400000; round++) {
        Stage vs{}, fs{};
        // the vertex stage writes the first of the varyings, most often all the fragment stage reads
        const uint32_t varyings = random() % 34, masks = random() % 3;
        vs.outputs[0] = {0, uint8_t(random()), 0, 0};
        for (uint32_t i = 0; i < varyings && i + 1 < kMaxStageOutputs; i++) vs.outputs[i + 1] = {uint8_t(32 + i), uint8_t(random() % 50 == 0 ? a6xx::kRegidNone : random()), 0, 0};
        vs.numOutputs = std::min(varyings + 1 - (random() % 40 == 0), kMaxStageOutputs);
        vs.positionRegid = random() % 20 == 0 ? a6xx::kRegidNone : random() % 0xfc + (random() % 20 == 0 ? 0x100 : 0);
        vs.pointSizeRegid = random() % 2 ? a6xx::kRegidNone : random() % 0xfc;
        uint32_t at = random() % 20 == 0 ? random() % 256 : 0;
        for (uint32_t i = 0; i < varyings; i++) {
            const uint8_t mask = masks == 0 ? 1 : masks == 1 ? 0xf : uint8_t(random() % (random() % 9 == 0 ? 256 : 16));
            const uint8_t slot = random() % 30 == 0 ? 25 : uint8_t(32 + std::min(i, 30u));
            fs.inputs[i] = {slot, 0, mask, uint8_t(at), 0, uint8_t(random() % 20 != 0), uint8_t(random() % 2), 0};
            at += masks == 0 ? 1 : 4;
        }
        fs.numInputs = varyings, fs.totalIn = random() % 10 == 0 ? random() % 256 : at;
        fs.numColorOutputs = random() % 9;
        for (uint32_t& r : fs.colorRegid) r = random() % 4 == 0 ? a6xx::kRegidNone : random() % 200;
        Linkage a, b;
        memset(&a, 0x5a, sizeof a), memset(&b, 0x5a, sizeof b);
        const LinkRefusal cpp = linkCpp(vs, fs, &a), rust = linkRust(vs, fs, &b);
        wrong += cpp.why != rust.why || cpp.slot != rust.slot || cpp.at != rust.at || memcmp(&a, &b, sizeof a) != 0;
        seen[cpp.why]++;
    }
    CHECK_EQ(wrong, 0u);
    for (uint32_t why = 0; why < 9; why++) CHECK(seen[why] > 100);   // (each answer, more than now and then)
}

TEST(rust_cuts_rows_as_cpp_does) {
    std::mt19937 random(10);
    uint32_t wrong = 0, together = 0, wide = 0;
    for (int round = 0; round < 20000; round++) {
        render::Rows r;
        r.bytes = 1u << random() % 5;
        r.width = 1 + random() % (random() % 4 == 0 ? 70000 : 300);
        r.height = 1 + random() % (random() % 9 == 0 ? 40000 : 12);
        const uint64_t step = random() % 3 == 0 ? 1 : random() % 2 ? r.bytes : 64, row = r.width * r.bytes;
        auto pitch = [&] { return (row + random() % 5 * step + step - 1) / step * step; };
        r.fromPitch = pitch(), r.toPitch = pitch();
        r.from = 0x123400000ull + random() % 99 * step, r.to = 0x987600000ull + random() % 99 * step;
        rows::Cut a = rows::cutCpp(r), b = rows::cutRust(r);
        for (;;) {
            rows::Piece p{}, q{};
            const bool more = rows::nextCpp(&a, &p);
            wrong += rows::nextRust(&b, &q) != more || memcmp(&p, &q, sizeof p) != 0 || memcmp(&a, &b, sizeof a) != 0;
            if (!more || wrong != 0) break;
            together += p.h > 1, wide += p.w + std::max(p.fromX, p.toX) == rows::kSide;
        }
    }
    CHECK_EQ(wrong, 0u);
    CHECK(together > 1000 && wide > 1000);
}

TEST(rust_writes_a_passs_packets_as_cpp_does) {
    using namespace pass_packets;
    std::mt19937_64 random(11);
    uint32_t wrong = 0;
    size_t most = 0;
    // (both write on in a stream that has something in it, as a command buffer's has)
    auto same = [&](auto cpp, auto rust) {
        pm4::Stream a, b;
        a.nop(3), b.nop(3);
        cpp(a), rust(b);
        wrong += a.words() != b.words();
        return a.size() - 4;
    };
    auto fits = [&](size_t words) { most = std::max(most, words); };
    // numbers of every size: a field cuts off what it has no room for, in both alike
    auto word = [&] { return uint32_t(random() >> (32 + random() % 32)); };
    auto surface = [&] {
        Surface s;
        s.at = random() >> random() % 40, s.flags = random() % 2 ? 0 : random() >> 16;
        s.format = word(), s.swap = word(), s.tile = word(), s.pitch = word(), s.flagPitch = word(), s.kind = uint32_t(random() % 16);
        return s;
    };
    for (int round = 0; round < 100000; round++) {
        const uint64_t at = random() >> random() % 40;
        const uint32_t w = word(), h = word(), start = uint32_t(random() % 256), tail = uint32_t(random() % 64);
        Settle after{at, random() >> 16, word(), random() % 2 ? word() : 0};
        Fill f;
        f.to = surface(), f.w = w, f.h = h, f.between = word();
        for (uint32_t& v : f.value) v = word();
        Copy c;
        c.from = surface(), c.to = surface();
        for (uint32_t* v : {c.read, c.read + 2, c.write, c.write + 2, c.size}) v[0] = word(), v[1] = word();
        c.between = word(), c.rotate = word(), c.samples = word(), c.average = random() % 2, c.filter = random() % 2;
        if (round % 8 == 0) fits(same([&](auto& s) { startCpp(s, w, h, at, start); }, [&](auto& s) { startRust(s, w, h, at, start); }));
        fits(same([&](auto& s) { tailCpp(s, at, tail); }, [&](auto& s) { tailRust(s, at, tail); }));
        fits(same([&](auto& s) { flushCpp(s, at, tail & 1); }, [&](auto& s) { flushRust(s, at, tail & 1); }));
        fits(same([&](auto& s) { settleCpp(s, after); }, [&](auto& s) { settleRust(s, after); }));
        fits(same([&](auto& s) { fillCpp(s, f, after); }, [&](auto& s) { fillRust(s, f, after); }));
        fits(same([&](auto& s) { copyCpp(s, c, after); }, [&](auto& s) { copyRust(s, c, after); }));
    }
    CHECK_EQ(wrong, 0u);
    CHECK(most > 200 && most <= kMostWords);
    size_t longest = 0;
    for (int round = 0; round < 3000; round++) {
        std::vector<render::Rows> copies(random() % 5);
        for (render::Rows& r : copies) {
            r.bytes = 1u << random() % 5, r.width = random() % (random() % 4 == 0 ? 70000 : 300), r.height = uint32_t(random() % 30);
            r.fromPitch = r.width * r.bytes + random() % 300, r.toPitch = (r.width * r.bytes + 63) / 64 * 64;
            r.from = 0x123400000ull + random() % 999, r.to = 0x987600000ull + random() % 999;
        }
        longest = std::max(longest, same([&](auto& s) { rowsCpp(s, copies.data(), copies.size()); }, [&](auto& s) { rowsRust(s, copies.data(), copies.size()); }));
    }
    CHECK_EQ(wrong, 0u);
    CHECK(longest > 4 * kMostWords);   // (written a piece at a time, more than now and then)

    if (getenv("ARCTURUS_ENGINE_BENCH") != nullptr) {
        auto time = [](const char* what, auto cpp, auto rust) {
            double took[2];
            for (int which = 0; which < 2; which++) {
                pm4::Stream s;
                const auto t0 = std::chrono::steady_clock::now();
                for (int i = 0; i < 200000; i++) s.clear(), which == 0 ? cpp(s) : rust(s);
                took[which] = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / 200000;
            }
            printf("  %s: %.0f ns by C++, %.0f ns by Rust\n", what, took[0], took[1]);
        };
        const Copy c;
        const Settle after{64, 0, 1, 0};
        time("a pass's start", [](auto& s) { startCpp(s, 9, 9, 64, 0xb5); }, [](auto& s) { startRust(s, 9, 9, 64, 0xb5); });
        time("...within a command buffer", [](auto& s) { startCpp(s, 9, 9, 64, 0xb7); }, [](auto& s) { startRust(s, 9, 9, 64, 0xb7); });
        time("a pass's tail", [](auto& s) { tailCpp(s, 64, 0x17); }, [](auto& s) { tailRust(s, 64, 0x17); });
        time("a copy", [&](auto& s) { copyCpp(s, c, after); }, [&](auto& s) { copyRust(s, c, after); });
    }
}

TEST(rust_writes_a_draws_packets_as_cpp_does) {
    namespace dp = draw_packets;
    std::mt19937_64 random(17);
    // numbers of every size: a field cuts off what it has no room for, in both alike
    auto word = [&] { return uint32_t(random() >> (32 + random() % 32)); };
    auto at = [&] { return random() >> random() % 40; };
    auto one = [&](uint32_t in) { return random() % in == 0; };
    auto reg = [&]() -> uint32_t { return one(3) ? a6xx::kRegidNone : uint32_t(random() % 192); };
    auto fill = [&](auto& of) { for (auto& v : of) v = std::remove_reference_t<decltype(v)>(word()); };
    auto real = [&] { return float(int64_t(random() % 20001) - 10000) / float(1 + random() % 64); };

    uint32_t wrong = 0, shared = 0, overlong = 0, wrongHeld = 0, wrongGrouped = 0;
    size_t most = 0, all = 0, changed = 0;
    // a draw compared as it is written, with no stream between, against its stream compared
    registers::Held heldA, heldB;
    draw_groups::Groups groupsA, groupsB;
    const size_t slot = 1 << 15;
    std::vector<uint32_t> placeA(1 << 17), placeB(1 << 17), slotsA(draw_groups::kGroups * draw_groups::kSlotsOfGroup * slot), slotsB = slotsA;
    auto direct = [&](const dp::Draw& d) {
        pm4::Stream own, apart, a, b, c, e;
        dp::writeCpp(own, &apart, d);
        overlong += own.size() > dp::mostOf(d);
        const bool f = registers::appendChangedCpp(a, own, heldA), g = registers::appendChangedRust(b, d, heldB);
        wrongHeld += f != g || a.words() != b.words() || heldA.pages != heldB.pages || heldA.programWords != heldB.programWords;
        all += own.size(), changed += a.size();
        CHECK(draw_groups::mostOfGroup(groupsA.registers, dp::mostOf(d)) <= slot);
        draw_groups::How how;
        how.is = one(3) ? uint32_t(random() % 16) : 0, how.staticGpu = one(3) ? 0 : 0x100000, how.staticWords = 7;
        const draw_groups::Done x = draw_groups::appendCpp(c, own, groupsA, slotsA.data(), slot, {placeA.data(), placeA.size(), 0x7f00000000}, how);
        const draw_groups::Done y = draw_groups::appendRust(e, d, groupsB, slotsB.data(), slot, {placeB.data(), placeB.size(), 0x7f00000000}, how);
        wrongGrouped += std::memcmp(&x, &y, sizeof x) != 0 || c.words() != e.words() || std::memcmp(placeA.data(), placeB.data(), 4 * x.used) != 0;
    };
    std::vector<uint32_t> pushed(6000);
    fill(pushed);
    auto some = [&](size_t up) { return dp::Span<uint32_t>{pushed.data() + random() % 64, size_t(random() % (up + 1))}; };
    for (int round = 0; round < 60000; round++) {
        dp::Range ranges[2][4];
        auto shader = [&](dp::Shader& s, dp::Range* of) {
            s.code = at(), s.privateAt = one(2) ? 0 : at();
            s.immediates = one(3) ? dp::Span<uint32_t>{} : some(one(50) ? 2000 : 40);
            s.ubos = {pushed.data() + random() % 64, 2 * size_t(random() % 9)};
            s.ranges = {of, size_t(random() % 5)};
            for (size_t i = 0; i < s.ranges.count; i++) {
                dp::Range& r = of[i];
                r = {}, r.from = at(), r.to = word(), r.units = uint32_t(random() % 64), r.copyAt = one(3) ? dp::kCopiesAt + 16 * uint32_t(random() % 64) : 0;
                if (r.copyAt == 0 && one(2) && r.units != 0) r.words = {pushed.data() + random() % 64, size_t(r.units) * 4};
            }
            for (uint32_t* v : {&s.privatePerFiber, &s.privatePerSp, &s.instructions, &s.constants, &s.samplers, &s.buffers, &s.full, &s.half, &s.branches, &s.immediatesAt}) *v = word();
            s.privatePerWave = one(2), s.is = uint32_t(random() % 32), s.textures = uint32_t(random() % 17), s.textureSamplers = uint32_t(random() % 17);
        };
        dp::Draw d;
        shader(d.vs, ranges[0]), shader(d.fs, ranges[1]);

        dp::Fragment f;
        for (uint32_t& v : f.ij) v = reg();
        for (uint32_t& v : f.colours) v = reg();
        f.face = reg(), f.sample = reg(), f.sampleMask = reg(), f.coordinate = reg(), f.coordinateMask = uint32_t(random() % 16), f.depth = reg();
        f.varyings = one(3) ? 0 : word(), f.half = word(), f.is = uint32_t(random() % 16), f.prefetches = uint32_t(random() % (kMaxSamplerPrefetch + 1));
        for (SamplerPrefetch& p : f.prefetch) p = {uint8_t(random()), uint8_t(random()), uint8_t(random()), uint8_t(random()), uint8_t(random()), one(2), uint8_t(random() % 8), 0};
        dp::VertexFetch v;
        v.count = uint32_t(random() % (kMaxVertexAttributes + 1)), v.usedMask = word() & 0x7fffffff;
        fill(v.decode), fill(v.stepRate), fill(v.dest), fill(v.size), fill(v.stride);
        for (uint64_t& b : v.base) b = at();
        Linkage l;
        for (Linkage::Var& e : l.var) e = {uint8_t(random()), uint8_t(random()), uint8_t(random()), uint8_t(random())};
        l.cnt = 1 + uint32_t(random() % std::size(l.var)), l.maxLoc = word(), l.positionLoc = word(), l.psizeLoc = one(2) ? 0xff : word(), l.mrtComponents = word();
        fill(l.varmask), fill(l.interpMode), fill(l.psReplMode);
        dp::Depth z{at(), one(2) ? 0 : at(), word(), word(), word(), word(), word(), word()};
        dp::Colour colours[kMaxColorOutputs];
        for (dp::Colour& c : colours) c = {word(), word(), word(), word(), word(), word(), word(), word(), word(), one(2) ? 0 : word()};
        dp::Blend blends[kMaxColorOutputs];
        for (dp::Blend& b : blends) b = {word(), word()};

        d.fragment = &f, d.fetch = &v, d.link = &l, d.depth = one(3) ? nullptr : &z;
        d.targets = uint32_t(random() % (kMaxColorOutputs + 1)), d.outputs = uint32_t(random() % (kMaxColorOutputs + 1));
        d.colours = {colours, d.targets}, d.blends = {blends, d.targets};
        d.blocks = one(4) ? 0xfffff : uint32_t(random()) & 0xfffff;
        d.apart = one(2) ? 0 : uint32_t(random()) & dp::kShareable;
        d.table = at(), d.indices = at(), d.arguments = one(2) ? 0 : at(), d.counted = one(2) ? 0 : at();
        // (what encode lets through: finite, both sides positive, over the target somewhere)
        d.width = 1 + uint32_t(random() % 16384), d.height = 1 + uint32_t(random() % 16384);
        auto along = [&](double size, double& from, double& length) {
            const double part = one(2) ? 1.0 : 1.0 / double(1 + random() % 97);
            from = std::floor(size * double(random() % 1000) / 1000) * part, length = double(1 + random() % 20000) * part;
            if (one(3)) from -= length / 2;
        };
        along(d.width, d.viewport.x, d.viewport.width), along(d.height, d.viewport.y, d.viewport.height);
        d.viewport.znear = one(2) ? 0 : double(random() % 100) / 99, d.viewport.zfar = one(2) ? 1 : double(random() % 100) / 99;
        d.scissor = {uint32_t(random() % 16384), uint32_t(random() % 16384), uint32_t(random() % 16384), uint32_t(random() % 16384)};
        for (float& c : d.blendColour) c = one(20) ? -NAN : real();
        d.biasSlope = real(), d.bias = real(), d.biasClamp = one(20) ? INFINITY : real();
        d.is = uint32_t(random() % 16384), d.barrier = uint32_t(random() % 4), d.order = uint32_t(random() % 3), d.samples = 1u << random() % 3;
        d.srgb = word(), d.written = word(), d.blended = word(), d.ibos = uint32_t(random() % 65), d.cull = uint32_t(random() % 3), d.winding = uint32_t(random() % 2);
        d.vertexId = reg(), d.instanceId = reg(), d.params = one(2) ? -1 : int32_t(random() % 512), d.primitive = uint32_t(random() % 32);
        d.count = word(), d.instances = word(), d.start = word(), d.baseInstance = word();
        d.indexSize = 2 * uint32_t(random() % 3), d.maxIndices = word(), d.compare = uint32_t(random() % 8);
        for (StencilFace* s : {&d.front, &d.back}) *s = {word(), word(), word(), word(), word(), one(2) ? 0 : word()};
        d.frontReference = word(), d.backReference = word();

        pm4::Stream a, b, aApart, bApart;
        a.nop(3), b.nop(3);
        dp::writeCpp(a, d.apart != 0 ? &aApart : nullptr, d), dp::writeRust(b, d.apart != 0 ? &bApart : nullptr, d);
        if (a.words() != b.words() || aApart.words() != bApart.words()) {
            if (wrong++ == 0) {
                const bool own = a.words() != b.words();
                const std::vector<uint32_t>&x = own ? a.words() : aApart.words(), &y = own ? b.words() : bApart.words();
                size_t i = 0;
                while (i < x.size() && i < y.size() && x[i] == y[i]) i++;
                printf("  round %d, %s: %zu words and %zu, first apart at %zu", round, own ? "its own" : "the shared", x.size(), y.size(), i);
                for (size_t n = i < 6 ? 0 : i - 6; n < i + 2 && n < x.size() && n < y.size(); n++) printf(" %08x/%08x", x[n], y[n]);
                printf("\n");
            }
        }
        shared += aApart.size() != 0, most = std::max(most, a.size() + aApart.size());
        if (round % 4 == 0) {   // (the draw, and two that are nearly it, as a pass's are)
            direct(d);
            d.count++, d.blocks &= ~(one(2) ? dp::kVsCode | dp::kFsCode : 0u);
            direct(d);
            d.cull ^= 1, d.blendColour[1] = real(), d.blocks |= one(2) ? dp::kFsCode : 0u;
            direct(d);
            if (one(100)) heldA.clear(), heldB.clear(), groupsA.clear(), groupsB.clear();
        }
    }
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(wrongHeld, 0u);
    CHECK_EQ(wrongGrouped, 0u);
    CHECK_EQ(overlong, 0u);
    CHECK(changed < all);
    if (getenv("ARCTURUS_ENGINE_BENCH") != nullptr) printf("  %zu words of %zu written of draws nearly alike\n", changed, all);
    CHECK(shared > 20000 && most > 2000);   // (more than there is room for at first, too)

    if (getenv("ARCTURUS_ENGINE_BENCH") != nullptr) {
        dp::Fragment f;
        f.colours[0] = 4;
        dp::VertexFetch v;
        v.count = 2, v.usedMask = 1;
        Linkage l{};
        l.cnt = 2;
        const dp::Colour c;
        const dp::Blend b;
        dp::Draw d;
        d.fragment = &f, d.fetch = &v, d.link = &l, d.targets = d.outputs = 1, d.colours = {&c, 1}, d.blends = {&b, 1};
        d.width = d.height = 64, d.viewport = {0, 0, 64, 64, 0, 1}, d.scissor = {0, 0, 64, 64}, d.count = 3, d.instances = 1;
        auto time = [&](const char* what, uint32_t blocks) {
            d.blocks = blocks;
            double took[2];
            for (int which = 0; which < 2; which++) {
                pm4::Stream s;
                const auto t0 = std::chrono::steady_clock::now();
                for (int i = 0; i < 200000; i++) s.clear(), which == 0 ? dp::writeCpp(s, nullptr, d) : dp::writeRust(s, nullptr, d);
                took[which] = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / 200000;
            }
            printf("  %s: %.0f ns by C++, %.0f ns by Rust\n", what, took[0], took[1]);
        };
        time("a draw with all its state", 0xfffff);
        time("...with its program's and pass's in groups", dp::kVsConstants | dp::kFsConstants | dp::kBuffers | dp::kFsTextures | dp::kVsTextures | dp::kFetch | dp::kRaster | dp::kViewport | dp::kBlending);
    }
}

// states most of which may be, with each kind of fault now and then, and every blend there is of the first numbers past the last
TEST(rust_checks_a_draws_state_as_cpp_does) {
    using namespace draw_state;
    std::mt19937 random(43);
    auto upTo = [&](uint32_t n) { return uint32_t(random() % n); };
    auto one = [&](uint32_t in) { return random() % in == 0; };
    uint32_t wrong = 0, drawn = 0, nothing = 0;
    std::map<uint32_t, uint32_t> refused;
    auto agree = [&](const Refusal& a, const Refusal& b) {
        refused[a.what]++;
        if (memcmp(&a, &b, sizeof a) == 0) return true;
        if (wrong++ == 0) printf("  refused %u and %u: %s; %s\n", a.what, b.what, words(a).c_str(), words(b).c_str());
        return false;
    };
    const double odd[] = {0.0, -0.0, 0.5, 1e300, -1e300, 4294967296.0, 5e-324, HUGE_VAL, std::nan("")};
    for (int round = 0; round < 300000; round++) {
        State s{};
        s.width = 1 + upTo(300), s.height = 1 + upTo(300);
        auto side = [&](uint32_t most) { return one(60) ? odd[upTo(9)] : one(3) ? double(upTo(most)) : double(upTo(most * 16)) / 16.0; };
        s.viewport = {side(one(3) ? 400 : 100) - 40, side(one(3) ? 400 : 100) - 40, side(400) + (one(9) ? 0 : 1), side(400) + (one(9) ? 0 : 1), one(300) ? odd[upTo(9)] : 0.25, one(300) ? odd[upTo(9)] : 1};
        if (one(2)) s.scissor = {upTo(s.width), upTo(s.height), 1 + upTo(s.width), 1 + upTo(s.height)};
        if (s.scissor.width != 0 && !one(8)) s.scissor.width = std::min(s.scissor.width, s.width - s.scissor.x), s.scissor.height = std::min(s.scissor.height, s.height - s.scissor.y);
        if (one(100)) s.scissor.height = 0;
        if (one(200)) s.scissor.x = ~0u - upTo(4);
        for (float& f : s.bias) f = one(300) ? float(odd[7 + upTo(2)]) : float(upTo(5)) - 2;
        s.primitive = upTo(one(60) ? 9 : 5), s.is = upTo(32) | (one(20) ? 0 : State::kCounter | State::kHasStencil), s.counting = upTo(one(60) ? 5 : 3), s.compare = upTo(one(60) ? 10 : 8);
        s.cull = upTo(one(60) ? 5 : 3), s.winding = upTo(one(60) ? 4 : 2), s.indexType = upTo(one(60) ? 4 : 2);
        s.count = one(60) ? 0 : 1 + upTo(300), s.instances = one(60) ? 0 : 1 + upTo(3);
        auto place = [&](uint64_t* at, uint64_t* length, uint32_t size) {
            *length = one(40) ? 6ull << 32 : 600 + upTo(2000), *at = one(40) ? ~0ull - upTo(9) : one(20) ? upTo(3000) : uint64_t(size) * upTo(60);
        };
        place(&s.indicesAt, &s.indicesLength, 4), place(&s.argumentsAt, &s.argumentsLength, 4), place(&s.countedAt, &s.countedLength, 8);
        for (auto& f : s.faces) for (uint32_t& w : f) w = upTo(one(200) ? 12 : 8);
        Window a{}, b{};
        if (agree(checkCpp(s, &a), checkRust(s, &b)) && memcmp(&a, &b, sizeof a) != 0 && wrong++ == 0) {
            printf("  round %d: %u %u %u %u and %u %u %u %u, %u and %u indices\n", round, a.drawn.x, a.drawn.y, a.drawn.width, a.drawn.height, b.drawn.x, b.drawn.y, b.drawn.width, b.drawn.height, a.maxIndices, b.maxIndices);
        }
        drawn += a.drawn.width != 0 && a.drawn.height != 0, nothing += a.scissor.width != 0 && a.drawn.width == 0;
        ColorBlend c;
        c.enabled = !one(4), c.rgbOp = upTo(one(20) ? 7 : 5), c.alphaOp = upTo(one(20) ? 7 : 5), c.writeMask = upTo(one(20) ? 20 : 16);
        for (uint32_t* f : {&c.srcRgb, &c.dstRgb, &c.srcAlpha, &c.dstAlpha}) *f = upTo(one(20) ? 22 : one(4) ? 19 : 15);
        const bool floats = !one(9), given = floats != one(12), second = one(2);
        agree(blendCpp(c, floats, given, second), blendRust(c, floats, given, second));
    }
    CHECK_EQ(wrong, 0u);
    CHECK(drawn > 30000 && nothing > 100);
    for (uint32_t what = Refusal::kCompare; what <= Refusal::kOther; what++) {
        if (refused[what] == 0) printf("  never refused with %u\n", what);
        CHECK(refused[what] != 0);
    }
}

// stages as a compiler leaves them, with a number or two at an edge or past it, and the private memory bound for them
TEST(rust_checks_a_stage_as_cpp_does) {
    using namespace stage_state;
    std::mt19937 random(53);
    auto upTo = [&](uint32_t n) { return uint32_t(random() % n); };
    auto one = [&](uint32_t in) { return random() % in == 0; };
    uint32_t wrong = 0, refused[Refusal::kPrefetch + 1] = {}, had = 0;
    auto agree = [&](const Refusal& a, const Refusal& b) {
        refused[a.what]++;
        if (a.what == Refusal::kHas) had |= uint32_t(a.n[0]);
        if (memcmp(&a, &b, sizeof a) != 0 && wrong++ == 0) printf("  %s; %s\n", words(a, "s").c_str(), words(b, "s").c_str());
    };
    for (int round = 0; round < 400000; round++) {
        State s{};
        s.as = upTo(3);
        const bool kernel = s.as == State::kKernel;
        s.units = one(60) ? 0 : 1 + upTo(20), s.words = 32 * s.units + upTo(64) - (one(40) ? 1 : 0), s.constants = one(20) ? 255 + upTo(3) : 8 + upTo(200);
        s.samplers = one(20) ? (kernel ? 254 : 30) + upTo(4) : upTo(20);
        s.buffers = one(40) ? 30 + upTo(4) : upTo(20), s.stored = one(40) ? 63 + upTo(4) : one(30) ? s.buffers + upTo(3) : std::min(s.buffers, upTo(20)), s.ubos = one(30) ? 30 + upTo(4) : upTo(20);
        s.slots = one(30) ? (kernel ? 31 : 15) + upTo(4) : upTo(16);
        s.samplerMask = random() & 0xffff & (one(30) ? ~0u : random()) , s.sampled = s.slots < 32 ? random() & ((1u << s.slots) - 1) : random();
        if (one(30)) s.samplerMask |= 1u << upTo(32);
        if (one(30)) s.sampled |= 1u << upTo(32);
        if (kernel || one(30)) s.images = 1u << upTo(32);
        s.immediates = upTo(9), s.immediatesAt = one(30) ? ~0u - upTo(3) : upTo(s.constants + (one(10) ? 4 : 0));
        if (!one(10)) s.immediatesAt = std::min(s.immediatesAt, s.constants - s.immediates);
        s.params = one(s.as == State::kFragment ? 20 : 2) ? int32_t(one(20) ? INT32_MAX - upTo(2) : one(4) ? s.constants - upTo(6) : upTo(4)) : -1 - int32_t(upTo(3));
        if (one(3)) s.dataUbo = one(20) ? 0 : 1 + upTo(4), s.dataBytes = upTo(65), s.dataAt = one(40) ? ~0u - upTo(80) : 4 * s.words - s.dataBytes + (one(20) ? 1 : 0);
        if (s.as == State::kFragment) s.colours = upTo(one(20) ? 11 : 9);
        if (one(12)) s.has = 1u << upTo(7) | (one(3) ? upTo(128) : 0);
        if (s.as == State::kFragment) {
            s.prefetches = upTo(one(20) ? 7 : 5);
            for (SamplerPrefetch& p : s.prefetch) {
                p.texId = uint8_t(s.sampled != 0 && !one(9) ? __builtin_ctz(s.sampled) : upTo(40)), p.sampId = uint8_t(s.samplerMask != 0 && !one(9) ? __builtin_ctz(s.samplerMask) : upTo(40));
                p.cmd = uint8_t(one(30) ? upTo(8) : 1), p.bindless = one(30);
            }
        }
        agree(checkCpp(s), checkRust(s));
        Private p{one(9) ? 0 : 0x100000000ull * upTo(3) + 32 * upTo(1000) + (one(20) ? upTo(32) : 0), one(4) ? 0 : 512u << upTo(4), 512u << upTo(5), upTo(2), 0};
        p.waves = one(9) ? upTo(2) : p.wantsWaves;
        agree(checkPrivateCpp(p), checkPrivateRust(p));
    }
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(had, 127u);
    for (uint32_t what = 0; what <= Refusal::kPrefetch; what++) {
        if (refused[what] < 100) printf("  refused with %u %u times\n", what, refused[what]);
        CHECK(refused[what] >= 100);
    }
    CHECK(refused[Refusal::kNone] > 200000);
}

// copies of a few pixels between small levels, so that rectangles meet, touch edges and fall outside often
TEST(rust_checks_a_copy_as_cpp_does) {
    using namespace copy_state;
    std::mt19937 random(3456);
    auto upTo = [&](uint32_t n) { return uint32_t(random() % n); };
    auto one = [&](uint32_t in) { return random() % in == 0; };
    uint32_t wrong = 0, refused[Refusal::kUnmapped + 1] = {};
    for (int round = 0; round < 1000000; round++) {
        State s{};
        s.turn = one(2) ? 0 : upTo(one(20) ? 9 : 6), s.is = upTo(16) & (one(3) ? 15u : 14u) & (one(4) ? 15u : 7u);
        for (Side* x : {&s.from, &s.to}) {
            x->format = 48 + one(40), x->order = one(40), x->bytes = 4u << one(40), x->samples = one(12) ? 4 : 1;
            x->levels = 1 + upTo(3), x->level = one(40) ? x->levels : one(3) ? upTo(x->levels) : 0;
            x->slices = 1 + upTo(3), x->width = 4 + upTo(12), x->height = 4 + upTo(12);
            for (uint32_t bit : {Side::kPlanes, Side::kDepth, Side::kBlocks, Side::kCompressed, Side::kWhole, Side::kFarAway}) x->is |= one(bit == Side::kWhole ? 3 : 25) ? bit : 0u;
            render::BlitRect& r = x->at;
            r.slice = one(40) ? x->slices : upTo(x->slices), r.x = upTo(6), r.y = upTo(6), r.w = one(40) ? 0 : 1 + upTo(8), r.h = 1 + upTo(8);
            if (one(100)) (one(2) ? r.w : r.y) = ~0u - upTo(3);
        }
        if (one(4)) s.to.is = s.from.is;
        if (!one(3)) s.to.at.w = s.turn % 2 == 1 && s.turn < 4 ? s.from.at.h : s.from.at.w, s.to.at.h = s.turn % 2 == 1 && s.turn < 4 ? s.from.at.w : s.from.at.h;
        const Refusal x = checkCpp(s), y = checkRust(s);
        refused[x.what]++;
        if (x.what != y.what && wrong++ == 0) printf("  round %d: %s; %s\n", round, words(x, s, "a", "b").c_str(), words(y, s, "a", "b").c_str());
    }
    CHECK_EQ(wrong, 0u);
    for (uint32_t times : refused) CHECK(times > 100);
}

// regions of small levels, in texels and in blocks, with rows and images a little too close now and then
TEST(rust_checks_a_region_as_cpp_does) {
    using namespace region;
    std::mt19937 random(3482);
    auto upTo = [&](uint32_t n) { return uint32_t(random() % n); };
    auto one = [&](uint32_t in) { return random() % in == 0; };
    uint32_t wrong = 0, refused[Refusal::kImage + 1] = {};
    for (int round = 0; round < 1000000; round++) {
        State s{};
        s.is = one(3) ? upTo(32) : 15, s.levels = 1 + upTo(3), s.level = one(40) ? s.levels : upTo(s.levels), s.slices = 1 + upTo(4), s.width = 1 + upTo(24), s.height = 1 + upTo(24);
        s.blockW = one(2) ? 1 : 4 + upTo(5), s.blockH = s.blockW == 1 ? 1 : 4 + upTo(5), s.bytes = 1u << upTo(5);
        s.x = one(2) ? 0 : upTo(s.width / s.blockW + 1) * s.blockW, s.y = one(2) ? 0 : upTo(s.height / s.blockH + 1) * s.blockH;
        s.w = s.width > s.x ? s.width - s.x : 0, s.h = s.height > s.y ? s.height - s.y : 0;
        if (one(4)) s.w = std::min(s.w, s.blockW * (1 + upTo(3))), s.h = std::min(s.h, s.blockH * (1 + upTo(3)));
        if (one(12)) (one(2) ? s.w : s.h) += upTo(3) - 1;
        s.z = upTo(s.slices), s.d = one(40) ? 0 : 1 + upTo(s.slices - s.z + one(30));
        if (one(60)) (one(2) ? one(2) ? s.x : s.w : one(2) ? s.y : s.z) = ~0u - upTo(3);
        const uint64_t row = uint64_t((s.w + s.blockW - 1) / s.blockW) * s.bytes, rows = (s.h + s.blockH - 1) / s.blockH;
        s.bytesPerRow = row + upTo(3) * s.bytes - one(30), s.bytesPerImage = s.bytesPerRow * rows - (one(6) ? upTo(40) : 0);
        if (one(100)) s.bytesPerRow = ~0ull >> upTo(6);
        const Refusal x = checkCpp(s), y = checkRust(s);
        refused[x.what]++;
        if (x.what != y.what && wrong++ == 0) printf("  round %d: %s; %s\n", round, words(x, s, "a").c_str(), words(y, s, "a").c_str());
    }
    CHECK_EQ(wrong, 0u);
    for (uint32_t times : refused) CHECK(times > 1000);
}

// passes of a few attachments, each number at an edge or past it now and then
TEST(rust_checks_a_pass_as_cpp_does) {
    using namespace pass_state;
    std::mt19937 random(3455);
    auto upTo = [&](uint32_t n) { return uint32_t(random() % n); };
    auto one = [&](uint32_t in) { return random() % in == 0; };
    uint32_t wrong = 0, refused[Refusal::kStencilStore + 1] = {};
    for (int round = 0; round < 400000; round++) {
        Attachment room[kDepthAt + 1];
        uint32_t count = 0;
        const uint32_t samples = 1u << upTo(3);
        for (uint32_t i = 0; i <= kDepthAt; i++) {
            if (!one(i == kDepthAt ? 2 : 4)) continue;
            Attachment& a = room[count++];
            const bool depth = (i == kDepthAt) != one(60);
            a = Attachment{};
            a.at = i, a.type = one(20) ? upTo(12) : 2 + upTo(6), a.usage = one(60) ? upTo(4) : 4 + upTo(4), a.width = 1 + upTo(300), a.height = 1 + upTo(300);
            a.slices = 1 + upTo(6), a.levels = 1 + upTo(4), a.samples = one(60) ? 1u << upTo(3) : samples;
            a.level = one(40) ? a.levels + upTo(2) : one(2) ? 0 : upTo(a.levels), a.slice = one(40) ? a.slices + upTo(2) : upTo(a.slices);
            a.load = one(60) ? upTo(5) : upTo(3), a.store = one(60) ? upTo(4) : upTo(2);
            a.is = (depth ? Attachment::kDepth : 0u) | (depth && !one(5) ? Attachment::kStencil : 0u) | (one(100) ? Attachment::kPastRegisters : 0u);
        }
        const State s{room, count, (one(2) ? State::kStencil : 0u) | (one(10) ? State::kApart : 0u), one(20) ? upTo(5) : upTo(3), one(20) ? upTo(4) : upTo(2), one(2) ? 0 : upTo(300), one(2) ? 0 : upTo(300)};
        if (count == 0 && (s.is & State::kStencil) != 0) continue;
        Window a{}, b{};
        const Refusal x = checkCpp(s, &a), y = checkRust(s, &b);
        refused[x.what]++;
        if ((x.what != y.what || x.at != y.at || memcmp(&a, &b, sizeof a) != 0) && wrong++ == 0) printf("  round %d: %u of %u, %u of %u; %u x %u, %u x %u\n", round, x.what, x.at, y.what, y.at, a.width, a.height, b.width, b.height);
    }
    CHECK_EQ(wrong, 0u);
    for (uint32_t times : refused) CHECK(times > 100);
}

// every kind of channel and any doubles: halves, ends of ranges and what is past them, what is no number
TEST(rust_clears_to_the_colours_cpp_does) {
    using namespace clears;
    std::mt19937_64 random(3453);
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < 400000; i++) {
        const uint32_t holds = uint32_t(random() % 5);
        const Channels of{holds, holds == Channels::kPart ? uint32_t(random() % 2) : 8u << random() % 3};
        double from[4], x[4], y[4];
        for (double& d : from) {
            const uint64_t bits = random();
            switch (random() % 6) {
            case 0: memcpy(&d, &bits, 8); break;
            case 5: d = std::ldexp(double(int64_t(bits % 8193) - 4096), int(random() % 40) - 34); break;   // (halfway from one half to the next)
            case 1: d = (random() & 1 ? 1 : -1) * std::ldexp(1.0, int(random() % 34)) + double(int(random() % 5) - 2) * 0.5; break;
            case 2: d = random() & 1 ? std::nan("") : random() & 1 ? INFINITY : -INFINITY; break;
            case 3: d = double(int64_t(bits % 2001) - 1000) / 500; break;
            default: d = double(int64_t(bits % 200001) - 100000) / 2; break;
            }
        }
        colourCpp(of, from, x), colourRust(of, from, y);
        for (int c = 0; c < 4; c++) {
            if (x[c] == y[c] || (std::isnan(x[c]) && std::isnan(y[c]))) continue;
            if (wrong++ == 0) printf("  %u of %u bits, %g: %g, %g\n", of.holds, of.bits, from[c], x[c], y[c]);
        }
    }
    CHECK_EQ(wrong, 0u);
}

// every shape a stage can ask for against every type of texture, stored into and read, of each usage and element
TEST(rust_checks_a_texture_as_cpp_does) {
    using namespace texture_state;
    uint32_t wrong = 0, refused[Refusal::kSamples + 1] = {};
    for (uint32_t bits = 0; bits < 1u << 20; bits++) {
        uint32_t left = bits;
        auto take = [&](uint32_t count) { const uint32_t v = left % (1u << count); return left >>= count, v; };
        KernelTexture t{};
        t.kind = uint8_t(1 + take(1)), t.dim = uint8_t(take(3)), t.isArray = uint8_t(take(1)), t.element = uint8_t(take(1)), t.write = uint8_t(take(1)), t.levelOf = uint8_t(take(1));
        const uint32_t is = take(4) ^ Bound::kThere;   // (there in the first half of each)
        const Bound b{take(4), take(1), take(3), is};
        const Refusal x = checkCpp(t, bits % 32, b), y = checkRust(t, bits % 32, b);
        refused[x.what]++;
        if (memcmp(&x, &y, sizeof x) != 0 && wrong++ == 0) printf("  %x: %s; %s\n", bits, words(x, "s", nullptr).c_str(), words(y, "s", nullptr).c_str());
    }
    // targets read back: each way a slot is read, each of the eight, of no samples to four
    for (uint32_t bits = 0; bits < 1u << 9; bits++) {
        KernelTexture t{};
        t.kind = kTexSampled, t.dim = uint8_t(bits % 8), t.fbTarget = uint8_t(1 + (bits >> 3) % 8);
        const uint32_t samples = (bits >> 6) % 5;
        const Refusal x = checkTargetCpp(t, samples), y = checkTargetRust(t, samples);
        refused[x.what]++;
        if (memcmp(&x, &y, sizeof x) != 0 && wrong++ == 0) printf("  target %x: %s; %s\n", bits, words(x, "s", nullptr).c_str(), words(y, "s", nullptr).c_str());
    }
    CHECK_EQ(wrong, 0u);
    for (uint32_t times : refused) CHECK(times > 100);   // (the rarest: a store into what is not written, some hundreds)
}

// dispatches at the edges of what may be, and past them: the same refusal, or none, from the two
TEST(rust_checks_a_dispatchs_state_as_cpp_does) {
    using namespace dispatch_state;
    std::mt19937 random(47);
    auto one = [&](uint32_t in) { return random() % in == 0; };
    uint32_t wrong = 0, refused[Refusal::kShared + 1] = {};
    for (int round = 0; round < 200000; round++) {
        State s{};
        s.is = random() % 4, s.shared = one(4) ? 32 * 1024 + random() % 3 - 1 : random() % 40000;
        for (uint32_t i = 0; i < 3; i++) {
            s.local[i] = one(30) ? 1023 + random() % 3 : one(60) ? uint32_t(random()) : random() % 12 + (one(30) ? 0 : 1);
            s.groups[i] = one(20) ? 0 : one(20) ? uint32_t(random()) : one(10) ? UINT32_MAX / std::max(s.local[i], 1u) + random() % 2 : 1 + random() % 100;
            s.fixed[i] = one(12) ? random() % 12 : s.local[i];
        }
        const Refusal a = checkCpp(s), b = checkRust(s);
        refused[a.what]++;
        if (memcmp(&a, &b, sizeof a) != 0 && wrong++ == 0) printf("  round %d: %s; %s\n", round, words(a, "k").c_str(), words(b, "k").c_str());
    }
    CHECK_EQ(wrong, 0u);
    for (uint32_t times : refused) CHECK(times > 100);
}

// passes of every size about the bars, and their likes' times and peaks over many frames: the same way chosen by the two
TEST(rust_chooses_between_tiles_and_memory_as_cpp_does) {
    using namespace tile_choice;
    std::mt19937 random(53);
    auto one = [&](uint32_t in) { return random() % in == 0; };
    uint32_t wrong = 0, ways[kBoth + 1] = {}, yes[4] = {};
    auto same = [&](auto a, auto b) { wrong += a != b; return a; };
    for (int round = 0; round < 200000; round++) {
        Pass p{};
        p.bar = one(8) ? random() % 6 : 8 + random() % 40, p.tiles = random() % 80, p.samples = one(6) ? 4 : 1;
        p.width = 500 + random() % 30, p.height = one(3) ? 100 : 500 + random() % 30;
        p.last = random() % 50, p.peak = one(4) ? 0 : one(4) ? random() % 4 : p.last + random() % 10;
        p.is = one(6) ? random() % 4 : 0;
        const uint32_t draws = one(100) ? uint32_t(random()) : random() % 60, reading = one(2) ? 0 : random() % 5;
        const uint32_t weight = same(weightCpp(draws, reading, p.bar), weightRust(draws, reading, p.bar));
        const uint64_t kind = uint64_t(random()) << 32 | random();
        same(barCpp(p), barRust(p)), same(likeKeyCpp(kind, draws, p.last), likeKeyRust(kind, draws, p.last));
        ways[same(wayCpp(p), wayRust(p))]++;
        yes[0] += same(mayPromoteCpp(p), mayPromoteRust(p)), yes[1] += same(tilesCpp(p, weight), tilesRust(p, weight));
    }
    CHECK_EQ(wrong, 0u);
    for (uint32_t times : ways) CHECK(times > 100);
    for (int like = 0; like < 500; like++) {
        Times a, b;
        Peak p, q;
        const double cost[2] = {double(random() % 6000), double(random() % 6000)};
        for (int frame = 0; frame < 200; frame++) {
            const bool inTiles = one(3) ? same(prefersTilesCpp(a), prefersTilesRust(b)) : same(verdictCpp(a), verdictRust(b));
            yes[2] += inTiles, yes[3] += !inTiles;
            const double us = one(50) ? 0 : one(50) ? NAN : cost[inTiles] * (0.3 + random() % 1000 / 700.0);
            timedCpp(a, inTiles, us), timedRust(b, inTiles, us);
            const uint32_t weight = one(20) ? 90 : random() % 40;
            weighedCpp(p, weight), weighedRust(q, weight);
            wrong += memcmp(&a, &b, sizeof a) != 0 || memcmp(&p, &q, sizeof p) != 0;
        }
    }
    CHECK_EQ(wrong, 0u);
    for (uint32_t times : yes) CHECK(times > 1000);
}

// what kinds of pass touched of their attachments, over many frames, and who is given a place in the tiles for it
TEST(rust_shares_the_tiles_as_cpp_does) {
    using namespace tile_choice;
    std::mt19937 random(59);
    uint32_t wrong = 0, some = 0, dead = 0;
    for (int like = 0; like < 4000; like++) {
        Touched a, b;
        const uint32_t usual = random() & random() & 0xff;
        for (int frame = 0; frame < 40; frame++) {
            const Colors c{uint32_t(random() | random()) & 0xff, uint32_t(random() & random()) & 0xff, uint32_t(random()) & 0xff,
                           uint32_t(random() & random() & random()) & 0xff, uint32_t(random() & random()) & 0xff};
            const bool keep = random() % 8 == 0;
            const Share s = shareCpp(a, c, keep), r = shareRust(b, c, keep);
            wrong += s.likely != r.likely || s.dead != r.dead || likelyCpp(a) != likelyRust(b);
            some += (c.attached & ~s.likely) != 0, dead += s.dead != 0;
            const uint32_t now = usual | (random() % 12 == 0 ? 1u << random() % 8 : 0), read = random() % 20 == 0 ? now & random() : 0;
            touchedCpp(a, now), touchedRust(b, now);
            a.everRead |= read, b.everRead |= read;
            wrong += memcmp(&a, &b, sizeof a) != 0;
        }
    }
    CHECK_EQ(wrong, 0u);
    CHECK(some > 1000 && dead > 1000);
}

// draws of a few buffers, attributes and ranges, most of them sound and each kind of fault now and then: the two give the same
// numbers, or refuse with the same ones
TEST(rust_takes_a_draws_buffers_as_cpp_does) {
    using namespace draw_buffers;
    std::mt19937 random(41);
    auto upTo = [&](uint32_t n) { return uint32_t(random() % n); };
    auto one = [&](uint32_t in) { return random() % in == 0; };
    std::vector<uint32_t> memory(4096), code(256);
    for (uint32_t& w : memory) w = random();
    for (uint32_t& w : code) w = random();
    std::vector<uint32_t> cppWords(kWords), rustWords(kWords);
    auto cpp = std::make_unique<Taken>(), rust = std::make_unique<Taken>();
    VertexFetch cppFetch, rustFetch;
    uint32_t wrong = 0, taken = 0, copied = 0, carried = 0, kernels = 0, based = 0, stores = 0;
    auto sameRanges = [&](const Range* p, const Range* q, uint32_t count) {
        for (uint32_t i = 0; i < count; i++, p++, q++) {
            if (p->from != q->from || p->to != q->to || p->units != q->units || p->copyAt != q->copyAt || p->words.count != q->words.count) return false;
            if (memcmp(p->words.at, q->words.at, 4 * p->words.count) != 0) return false;
            copied += p->copyAt != 0, carried += p->words.count != 0;
        }
        return true;
    };
    std::map<uint32_t, uint32_t> refused;
    for (int round = 0; round < 200000; round++) {
        Bound bound[2][kMaxVertexBuffers];
        for (auto& stage : bound) {
            for (uint32_t i = 0; i < 8; i++) {
                if (one(60)) continue;
                Bound& b = stage[i];
                const uint32_t start = upTo(3000);
                b.bytes = one(12) ? nullptr : reinterpret_cast<const uint8_t*>(memory.data() + start);
                b.at = 0x100000000ull * (1 + upTo(3)) + 4096ull * upTo(64);
                b.length = one(300) ? 1ull << 33 : 512 + upTo(3000);
                b.offset = one(400) ? upTo(6000) : 4ull * upTo(one(2) ? 4 : 128);
                b.mapped = std::min<uint64_t>(4 * (memory.size() - start), b.length + upTo(3) * 48);
                if (b.length > 1u << 20) b.bytes = nullptr, b.mapped = b.length;
            }
        }
        if (one(3)) std::copy_n(bound[0], 8, bound[1]);
        KernelUboRange ranges[2][kMaxUboRanges];
        VertexDescriptor how;
        StageInput inputs[8] = {};
        draw_buffers::Draw d;
        for (uint32_t which = 0; which < 2; which++) {
            draw_buffers::Stage& s = which ? d.fs : d.vs;
            s.bound = {bound[which], size_t(one(100) ? 3 : 8)};
            s.constants = one(40) ? 8 : 256;
            s.words = {code.data(), code.size()};
            s.program = 0x7000000000ull + 128 * upTo(1000);
            s.ubos = one(400) ? 32 : upTo(8), s.stored = one(2) ? 0 : one(400) ? 32 : upTo(9);
            if (one(4)) s.dataUbo = 1 + upTo(8), s.dataAt = 4 * upTo(300), s.dataBytes = upTo(400);
            s.ranges = {ranges[which], size_t(one(20) ? 32 : upTo(5))};
            for (size_t i = 0; i < s.ranges.count; i++) {
                ranges[which][i] = {upTo(one(200) ? 40 : 8), upTo(200), 4 * upTo(one(10) ? 200 : 20), one(300) ? upTo(40) : 4 * (1 + upTo(one(20) ? 56 : 12))};
            }
        }
        // (attributes of the first four buffers, each layout walked its own way)
        for (VertexLayout& l : how.layouts) {
            l.step = VertexStep(one(200) ? 3 + upTo(3) : one(3) ? 2 : one(10) ? 0 : 1);
            l.stride = one(200) ? upTo(5000) : 4 * (1 + upTo(16)), l.stepRate = one(100) ? 0 : 1 + upTo(3);
        }
        for (VertexAttribute& a : how.attributes) {
            a = {VertexFormat(one(200) ? upTo(60) : 1 + upTo(42)), one(200) ? upTo(5000) : 4 * upTo(16), one(200) ? upTo(40) : upTo(4)};
        }
        for (StageInput& in : inputs) {
            in.slot = uint8_t(one(300) ? upTo(256) : 15 + upTo(12)), in.regid = uint8_t(one(10) ? 0xfc : upTo(200)), in.compmask = uint8_t(upTo(one(9) ? 256 : 16));
            in.sysval = one(10);
        }
        Vertices& v = d.vertices;
        v = {d.vs.bound, {inputs, size_t(upTo(9))}, &how, upTo(4), upTo(12), upTo(3), upTo(8), upTo(one(2) ? 4 : 1), 0};
        d.fsStoredFrom = one(2) ? 0 : upTo(5);
        d.copiesAt = 4096, d.copiesEnd = 4096 + 16 * upTo(100);
        const Refusal a = takeCpp(d, cpp.get(), &cppFetch, cppWords.data()), b = takeRust(d, rust.get(), &rustFetch, rustWords.data());
        bool same = memcmp(&a, &b, sizeof a) == 0;
        refused[a.what]++;
        if (same && a.what == Refusal::kNone) {
            taken++;
            const Taken &x = *cpp, &y = *rust;
            same = memcmp(&cppFetch, &rustFetch, offsetof(VertexFetch, base)) == 0 && x.stored == y.stored && memcmp(x.descriptors, y.descriptors, 64 * x.stored) == 0;
            for (uint32_t i = 0; i < kMaxVertexBuffers; i++) {
                if ((cppFetch.usedMask >> i & 1) == 0) continue;
                same = same && cppFetch.base[i] == rustFetch.base[i] && cppFetch.size[i] == rustFetch.size[i] && cppFetch.stride[i] == rustFetch.stride[i];
            }
            for (int w = 0; w < 2; w++) {
                same = same && x.rangeCount[w] == y.rangeCount[w] && x.uboWords[w] == y.uboWords[w] && memcmp(x.ubos[w], y.ubos[w], 4 * x.uboWords[w]) == 0;
                same = same && sameRanges(x.ranges[w], y.ranges[w], x.rangeCount[w]);
            }
        }
        if (!same && wrong++ == 0) printf("  round %d: refused %u and %u, %llu %llu and %llu %llu\n", round, a.what, b.what, (unsigned long long)a.n[0], (unsigned long long)a.n[1], (unsigned long long)b.n[0], (unsigned long long)b.n[1]);
        // the same stage as a kernel, half of them told where their threadgroup memory lies, some with buffers of a declared size
        Dispatch kernel;
        draw_buffers::Stage& k = kernel.kernel;
        k = d.vs;
        KernelBuf declared[kMaxBufs];
        for (KernelBuf& b : declared) b = {4 * upTo(one(4) ? 200 : 20), 0};
        if (one(4)) kernel.declared = {declared, size_t(upTo(kMaxBufs + 1))};
        kernel.hole = 0x5000000000ull + 64 * upTo(1000), kernel.undeclared = one(2) ? 0 : upTo(512);
        if (one(2)) k.basesUbo = 1 + (one(4) || k.ranges.count == 0 ? upTo(8) : ranges[0][upTo(uint32_t(k.ranges.count))].block), k.bases = {code.data() + upTo(50), size_t(upTo(41))};
        DispatchTaken p, q;
        const Refusal e = dispatchCpp(kernel, &p, cppWords.data()), f = dispatchRust(kernel, &q, rustWords.data());
        refused[e.what]++;
        same = memcmp(&e, &f, sizeof e) == 0;
        if (same && e.what == Refusal::kNone) {
            kernels++, based += k.basesUbo != 0, stores += p.stored != 0;
            same = p.stored == q.stored && memcmp(p.descriptors, q.descriptors, 64 * p.stored) == 0 && p.rangeCount == q.rangeCount && p.uboWords == q.uboWords && memcmp(p.ubos, q.ubos, 4 * p.uboWords) == 0 && sameRanges(p.ranges, q.ranges, p.rangeCount);
        }
        if (!same && wrong++ == 0) printf("  round %d, a kernel: refused %u and %u\n", round, e.what, f.what);
    }
    CHECK_EQ(wrong, 0u);
    CHECK(taken > 40000 && copied > 10000 && carried > 10000 && kernels > 80000 && based > 20000 && stores > 20000);
    // (each refusal there is, but for one that takes more words than ranges have here)
    for (uint32_t what = Refusal::kDataPastConstants; what <= Refusal::kStoredShort; what++) {
        if (refused[what] == 0 && what != Refusal::kTooManyWords) printf("  never refused with %u\n", what);
        CHECK(refused[what] != 0 || what == Refusal::kTooManyWords);
    }
    CHECK(words({Refusal::kShort, 0, {3, 164, 2, 160, 9, 0}}, "sky_vs", 256) == "sky_vs: [[attribute(3)]] of vertex 9 ends at byte 164 of buffer 2; 160 are bound");
}

TEST(rust_writes_a_dispatchs_packets_as_cpp_does) {
    using namespace dispatch_packets;
    std::mt19937_64 random(37);
    auto word = [&] { return uint32_t(random() >> (32 + random() % 32)); };
    auto at = [&] { return random() >> random() % 40; };
    auto one = [&](uint32_t in) { return random() % in == 0; };
    std::vector<uint32_t> pushed(4000);
    for (uint32_t& w : pushed) w = word();
    auto some = [&](size_t up) { return Span<uint32_t>{pushed.data() + random() % 64, size_t(random() % (up + 1))}; };
    uint32_t wrong = 0;
    size_t least = ~size_t(0), most = 0;
    for (int round = 0; round < 60000; round++) {
        Range ranges[4];
        Dispatch d;
        Shader& k = d.kernel;
        k.code = at(), k.privateAt = one(2) ? 0 : at(), k.immediates = one(3) ? Span<uint32_t>{} : some(one(50) ? 2000 : 40);
        k.ranges = {ranges, size_t(random() % 5)}, k.ubos = {pushed.data() + random() % 64, 2 * size_t(random() % 9)};
        for (size_t i = 0; i < k.ranges.count; i++) {
            Range& r = ranges[i];
            r.from = at(), r.to = word(), r.units = uint32_t(random() % 64);
            if (one(2) && r.units != 0) r.words = {pushed.data() + random() % 64, size_t(r.units) * 4};
        }
        for (uint32_t* v : {&k.privatePerFiber, &k.privatePerSp, &k.instructions, &k.samplers, &k.full, &k.half, &k.branches, &k.immediatesAt}) *v = word();
        k.constants = one(4) ? word() : uint32_t(random() % 300), k.buffers = one(3) ? 0 : uint32_t(random() % 65);
        k.privatePerWave = one(2), k.is = uint32_t(random() % 32), k.textures = one(2) ? 0 : uint32_t(random() % 33), k.textureSamplers = uint32_t(random() % 33);
        d.table = at(), d.indirect = one(2) ? 0 : at();
        for (uint32_t& g : d.groups) g = word();
        for (uint32_t& l : d.local) l = one(20) ? word() : 1 + uint32_t(random() % 1024);
        d.shared = one(3) ? 0 : uint32_t(random() % 40000), d.samplerStates = word(), d.preload = uint32_t(random() % 128);
        d.groupId = uint32_t(random() % 256), d.localId = uint32_t(random() % 256), d.is = uint32_t(random() % 2048);
        d.counts = one(2) ? -1 : int32_t(random() % 512), d.params = one(2) ? -1 : int32_t(random() % 512);
        pm4::Stream a, b;
        a.nop(3), b.nop(3);
        writeCpp(a, d), writeRust(b, d);
        if (a.words() != b.words() && wrong++ == 0) {
            size_t i = 0;
            while (i < a.size() && i < b.size() && a.words()[i] == b.words()[i]) i++;
            printf("  round %d: %zu words and %zu, first apart at %zu: %08x %08x\n", round, a.size(), b.size(), i, i < a.size() ? a.words()[i] : 0,
                   i < b.size() ? b.words()[i] : 0);
        }
        least = std::min(least, a.size()), most = std::max(most, a.size());
    }
    CHECK_EQ(wrong, 0u);
    CHECK(least < 80 && most > 2000);
}

TEST(rust_describes_a_texture_and_a_sampler_as_cpp_does) {
    using namespace descriptors;
    std::mt19937_64 random(38);
    auto word = [&] { return uint32_t(random() >> (32 + random() % 32)); };
    auto below = [&](uint32_t n) { return uint32_t(random() % n); };
    auto same = [](const auto& a, const auto& b) { return memcmp(&a, &b, sizeof a) == 0; };
    uint32_t wrong = 0;
    std::set<uint32_t> kinds;
    for (int round = 0; round < 400000; round++) {
        View v;
        v.address = random() >> random() % 40, v.slice = random() >> random() % 64, v.bytes = below(2) ? 0 : random() >> random() % 64, v.second = random() >> random() % 40;
        v.width = word(), v.height = word(), v.depth = word(), v.pitch = word(), v.pitchAlign = below(20), v.format = below(256), v.swap = below(4);
        v.levels = below(17), v.samples = below(3) == 0 ? 4 : below(3), v.type = below(8);
        v.secondPitch = word(), v.secondLayer = word(), v.blockLogW = below(20), v.blockLogH = below(20);
        if (below(2)) {
            for (uint8_t& s : v.swizzle) s = uint8_t(below(6));
        }
        v.is = below(32);
        const a6xx::TexConst a = sampledCpp(v), b = sampledRust(v), c = storedCpp(v), d = storedRust(v);
        if ((!same(a, b) || !same(c, d)) && wrong++ == 0) {
            for (int i = 0; i < 16; i++) printf("  type %u is %u [%d] %08x %08x, stored %08x %08x\n", v.type, v.is, i, a.dword[i], b.dword[i], c.dword[i], d.dword[i]);
        }
        kinds.insert(a.dword[2] >> 29);
        const float lods[] = {0, -3, NAN, INFINITY, 3.4028235e38f, float(random() % 5000) / 256.0f, float(random() % 1000) / 37.0f};
        const Sampling s = {below(3), below(3), below(3), below(6), below(6), below(6), 1 + below(16), below(8), below(3), below(2), lods[below(7)], lods[below(7)]};
        const a6xx::TexSamp e = samplerCpp(s), f = samplerRust(s);
        if (!same(e, f) && wrong++ == 0) printf("  sampler %08x %08x %08x and %08x %08x %08x\n", e.dword[0], e.dword[1], e.dword[2], f.dword[0], f.dword[1], f.dword[2]);
    }
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(kinds.size(), 4u);
}

TEST(rust_writes_a_tiled_passs_packets_as_cpp_does) {
    namespace tp = tile_packets;
    std::mt19937_64 random(23);
    auto word = [&] { return uint32_t(random() >> (32 + random() % 32)); };
    auto one = [&](uint32_t in) { return random() % in == 0; };
    uint32_t wrong = 0, binned = 0;
    size_t most = 0;
    for (int round = 0; round < 20000; round++) {
        tp::Blit loads[8], stores[16];
        tp::Clear clears[10];
        tp::Body bodies[3];
        for (tp::Blit* b : {loads, stores}) {
            for (int i = 0; i < 8; i++) b[i] = {word(), word(), word(), word(), word(), word(), word(), word(), one(3)};
        }
        for (tp::Clear& c : clears) c = {word(), word(), {word(), word(), word(), word()}};
        for (tp::Body& b : bodies) b = {random() >> 16, word(), 0};
        tp::Tiles t;
        t.loads = {loads, size_t(random() % 5)}, t.stores = {stores, size_t(random() % 5)}, t.clears = {clears, size_t(random() % 4)};
        t.bodies = {bodies, 1 + size_t(random() % 3)};
        t.table = random() >> 20, t.vsc = one(3) ? 0 : random() >> 20, t.is = uint32_t(random() % 1024), t.stage = one(2) ? 0 : uint32_t(random() % 10);
        t.samples = 1u << random() % 3, t.fromX = word(), t.fromY = word(), t.toX = word(), t.toY = word();
        t.binW = 32 * (1 + uint32_t(random() % 40)), t.binH = 16 * (1 + uint32_t(random() % 100)), t.x0 = 32 * uint32_t(random() % 20), t.y0 = 16 * uint32_t(random() % 20);
        const bool big = one(40);
        t.cols = 1 + uint32_t(random() % (big ? 16 : 5)), t.rows = 1 + uint32_t(random() % (big ? 60 : 9));
        pm4::Stream a, b;
        tp::writeCpp(a, t), tp::writeRust(b, t);
        if (a.words() != b.words() && wrong++ == 0) {
            size_t i = 0;
            while (i < a.size() && i < b.size() && a.words()[i] == b.words()[i]) i++;
            printf("  round %d, stage %u, is %x: %zu words and %zu, first apart at %zu: %08x %08x\n", round, t.stage, t.is, a.size(), b.size(), i,
                   i < a.size() ? a.words()[i] : 0, i < b.size() ? b.words()[i] : 0);
        }
        binned += t.vsc != 0, most = std::max(most, a.size());
    }
    CHECK_EQ(wrong, 0u);
    CHECK(binned > 10000 && most > 20000);
    if (getenv("ARCTURUS_ENGINE_BENCH") != nullptr) {
        const tp::Blit blit;
        const tp::Body body{64, 9, 0};
        tp::Tiles t;
        t.loads = t.stores = {&blit, 1}, t.bodies = {&body, 1}, t.binW = 544, t.binH = 128, t.cols = 2, t.rows = 19, t.vsc = 1 << 20;
        t.is = tp::Tiles::kGrouped | tp::Tiles::kResetControl | tp::Tiles::kConditional | tp::Tiles::kConditionalDraws | tp::Tiles::kTileWaits;
        for (int which = 0; which < 2; which++) {
            pm4::Stream s;
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < 20000; i++) s.clear(), which == 0 ? tp::writeCpp(s, t) : tp::writeRust(s, t);
            printf("  a screen in 38 tiles by %s: %.2f us\n", which == 0 ? "C++" : "Rust",
                   std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / 20000);
        }
    }
}

TEST(rust_leaves_out_the_registers_cpp_does) {
    std::mt19937_64 random(29);
    auto one = [&](uint32_t in) { return random() % in == 0; };
    uint32_t wrong = 0, forgotten = 0;
    size_t in = 0, out = 0;
    registers::Held a, b;
    // (a few programs, a few values: most of what is written is there already, and a program comes again)
    const uint32_t bases[] = {0x8000, 0x8090, 0x8800, 0x8870, 0x9200, 0x9b00, 0xa010, 0xa090, 0xa81b, 0xa823, 0xa980, 0xa996, 0xab04, 0xb800, 0xbb08, 0xbb10};
    const uint32_t loads[] = {a6xx::CP_LOAD_STATE6, a6xx::CP_LOAD_STATE6_GEOM, a6xx::CP_LOAD_STATE6_FRAG};
    for (int round = 0; round < 40000; round++) {
        const uint64_t program = random() % 3;
        pm4::Stream draw;
        for (uint32_t n = uint32_t(random() % 60); n != 0; n--) {
            uint32_t words[130];
            if (one(4)) {
                words[0] = uint32_t(program) << 7 | (one(2) ? 8u : 12u) << 18 | uint32_t(random() % 3) << 14, words[1] = uint32_t(random() % 2), words[2] = 0;
                draw.packet(loads[random() % 3], words, 3);
            } else if (one(300)) {
                draw.packet(a6xx::CP_SET_DRAW_STATE, words, 0);
            } else if (one(20)) {
                draw.waitForIdle();
            } else {
                const uint32_t count = one(30) ? 126 : 1 + uint32_t(random() % 6);
                const uint32_t reg = one(50) ? uint32_t(random() % 0x3ffff) : bases[random() % std::size(bases)] + uint32_t(random() % 3);
                for (uint32_t k = 0; k < count; k++) words[k] = one(8) ? uint32_t(random() % 4) : uint32_t(program);
                draw.registers(reg, words, count);
            }
        }
        pm4::Stream x, y;
        x.nop(2), y.nop(2);
        const bool f = registers::appendChangedCpp(x, draw, a), g = registers::appendChangedRust(y, draw, b);
        wrong += f != g || x.words() != y.words();
        // (and the same is held after it, each language going on from where the other stopped)
        wrong += a.pages != b.pages || a.programWords != b.programWords || std::memcmp(a.page, b.page, sizeof a.page) != 0;
        wrong += std::memcmp(a.program, b.program, 4 * a.programWords) != 0;
        if (one(10)) std::swap(a, b);
        if (one(2000)) a.clear(), b.clear();
        forgotten += f, in += draw.size(), out += x.size();
    }
    CHECK_EQ(wrong, 0u);
    CHECK(forgotten > 1000 && out < in);
    if (getenv("ARCTURUS_ENGINE_BENCH") != nullptr) printf("  %zu words of %zu written, %u times forgotten\n", out, in, forgotten);
}

TEST(rust_puts_a_draws_state_into_the_groups_cpp_does) {
    using namespace draw_groups;
    std::mt19937_64 random(31);
    auto one = [&](uint32_t in) { return random() % in == 0; };
    const uint32_t bases[] = {0x0e00, 0x8000, 0x80f0, 0x8800, 0x8fff, 0x9100, 0x9b00, 0xa010, 0xa7fe, 0xa81b, 0xa980, 0xa996, 0xab04, 0xb800, 0xbb08, 0xbb10};
    const uint32_t loads[] = {a6xx::CP_LOAD_STATE6, a6xx::CP_LOAD_STATE6_GEOM, a6xx::CP_LOAD_STATE6_FRAG};
    uint32_t wrong = 0, forgotten = 0, full = 0, same = 0, statics = 0, built[kGroups] = {};
    for (int pass = 0; pass < 400; pass++) {
        Groups a, b;
        How how;
        how.is = one(3) ? uint32_t(random() % 16) : 0;
        size_t slot = 1024;
        std::vector<uint32_t> slotsA(kGroups * kSlotsOfGroup * slot), slotsB = slotsA, placeA(1 << 18), placeB(1 << 18);
        size_t used = 0;
        const bool strange = one(20);   // (registers all over: more pages than there is room for)
        for (int round = 0; round < 60; round++) {
            pm4::Stream draw;
            const uint64_t program = random() % 3;
            for (uint32_t n = uint32_t(random() % 30); n != 0; n--) {
                uint32_t words[130];
                if (one(5)) {
                    words[0] = uint32_t(program) << 7 | (one(2) ? 8u : 12u) << 18 | uint32_t(random() % 3) << 14, words[1] = uint32_t(random() % 2), words[2] = 0;
                    draw.packet(loads[random() % 3], words, 3);
                } else if (one(300)) {
                    draw.packet(a6xx::CP_SET_DRAW_STATE, words, 0);
                } else if (one(20)) {
                    draw.waitForIdle();
                } else {
                    const uint32_t count = one(30) ? 126 : 1 + uint32_t(random() % 6);
                    const uint32_t reg = strange || one(200) ? uint32_t(random() % 0x3ffff) : bases[random() % std::size(bases)] + uint32_t(random() % 3);
                    for (uint32_t k = 0; k < count; k++) words[k] = one(8) ? uint32_t(random() % 4) : uint32_t(program);
                    draw.registers(reg, words, count);
                }
                if (one(40)) draw.packet(a6xx::CP_DRAW_INDX_OFFSET, words, 3);
            }
            const uint32_t indices[3] = {1, 2, 3};
            if (!one(10)) draw.packet(a6xx::CP_DRAW_INDX_OFFSET, indices, 3);
            how.staticGpu = one(3) ? 0 : 0x100000 * (1 + random() % 3), how.staticWords = 7;
            if (mostOfGroup(a.registers, draw.size()) > slot || used + 8 * mostOfDraw(a.registers, draw.size()) > placeA.size()) break;
            const size_t room = one(500) ? random() % 200 : placeA.size() - used;
            pm4::Stream x, y;
            x.nop(2), y.nop(2);
            const Done f = appendCpp(x, draw, a, slotsA.data(), slot, Place{&placeA[used], room, 0x7f00000000 + 4 * used}, how);
            const Done g = appendRust(y, draw, b, slotsB.data(), slot, Place{&placeB[used], room, 0x7f00000000 + 4 * used}, how);
            wrong += std::memcmp(&f, &g, sizeof f) != 0;
            if (f.is & Done::kFull) {   // (the command buffer has failed)
                full++;
                break;
            }
            wrong += x.words() != y.words();
            wrong += a.set != b.set || a.staticSet != b.staticSet || a.registers != b.registers || a.held.pages != b.held.pages;
            wrong += std::memcmp(a.order, b.order, 2 * a.held.pages) != 0;
            wrong += std::memcmp(&placeA[used], &placeB[used], 4 * f.used) != 0;
            used += f.used;
            if (one(10)) std::swap(a, b), std::swap(slotsA, slotsB);
            forgotten += f.is & Done::kForgot, same += f.same, statics += (f.is & Done::kStaticSet) != 0;
            for (uint32_t k = 0; k < kGroups; k++) built[k] += f.built[k];
        }
    }
    CHECK_EQ(wrong, 0u);
    CHECK(forgotten > 100 && full > 3 && same > 5 && statics > 1000);
    for (uint32_t k = 0; k < kGroups; k++) CHECK(built[k] > 100);
    if (getenv("ARCTURUS_ENGINE_BENCH") != nullptr) printf("  %u forgotten, %u full, %u the same, %u statics, built %u %u %u\n", forgotten, full, same, statics, built[0], built[1], built[6]);
}

TEST(rust_sets_triangles_up_as_cpp_does) {
    using namespace cpu;
    using setup::kGuard, setup::kMostCorners, setup::kMostTris, setup::Tri;
    std::mt19937 random(11);
    auto real = [&](float low, float high) { return low + (high - low) * float(random() % 65536) / 65536.0f; };
    const float odd[] = {0.0f, -0.0f, 1.0f, -1.0f, 1e-7f, 1e30f, -1e30f, INFINITY, -INFINITY, NAN, 1e-40f, 16384.0f};
    // (what is no number may be any such; every other field to the bit)
    auto alike = [](const float* a, const float* b, size_t n) {
        for (size_t i = 0; i < n; i++) {
            if (memcmp(&a[i], &b[i], 4) != 0 && !(std::isnan(a[i]) && std::isnan(b[i]))) return false;
        }
        return true;
    };
    uint64_t wrong = 0, tris = 0, cut = 0, short_ = 0;
    double cpp = 0, rust = 0;
    for (int round = 0; round < 60000; round++) {
        const uint32_t vertices = 3 + random() % 24, instances = 1 + random() % 2, stride = random() % 4 * 3, kind = random() % 8;
        const uint64_t all = uint64_t(vertices) * instances;
        std::vector<float> position(4 * all), varyings(stride * all + 1), distances(8 * all), sizes(all);
        for (uint64_t v = 0; v < all; v++) {
            const float w = kind < 3 ? 1.0f : real(-0.5f, 4);
            const float far = kind == 1 ? 60.0f : 1.3f;   // (the guard band is some 50 halves of these windows out)
            position[4 * v] = real(-far, far) * w, position[4 * v + 1] = real(-far, far) * w;
            position[4 * v + 2] = kind == 0 ? real(0, 1) * w : real(-0.3f, 1.3f) * w, position[4 * v + 3] = w;
            // (corners that lie in a plane, or on one another)
            if (kind == 5) for (uint32_t c = 0; c < 3; c++) position[4 * v + c] = float(int(random() % 5) - 2) * 0.5f * w;
            if (kind == 6 && random() % 4 == 0) position[4 * v + random() % 4] = odd[random() % 12];
            for (uint32_t c = 0; c < 8; c++) distances[8 * v + c] = kind == 7 && random() % 8 == 0 ? odd[random() % 12] : real(-0.4f, 1);
            sizes[v] = random() % 8 == 0 ? odd[random() % 12] : real(0, 40);
        }
        for (float& f : varyings) f = real(-1, 1);
        setup::Draw d{};
        d.sides = 1 + random() % 3, d.each = 1 + random() % 40;
        std::vector<uint32_t> primitives(d.sides * d.each);
        for (uint32_t& p : primitives) p = random() % vertices;
        d.clips = random() % 3 == 0 ? random() & 0xff : 0;
        d.position = position.data(), d.varyings = varyings.data(), d.primitives = primitives.data();
        d.distances = d.clips != 0 ? distances.data() : nullptr, d.sizes = random() % 2 ? sizes.data() : nullptr;
        d.vertices = all, d.perInstance = vertices, d.stride = stride;
        d.is = random() % 8, d.cull = random() % 3;
        const float W = real(1, 640), H = real(1, 640);
        d.centre[0] = real(0, 1) * W, d.centre[1] = H / 2, d.half[0] = W / 2, d.half[1] = H / 2, d.near = real(0, 0.2f), d.range = real(-0.2f, 0.8f);
        d.guard[0] = kGuard / d.half[0], d.guard[1] = kGuard / d.half[1];
        d.seen[0] = random() % 9, d.seen[1] = random() % 9, d.seen[2] = int32_t(W), d.seen[3] = int32_t(H);
        if (random() % 2) d.bias[0] = real(-8, 8), d.bias[1] = real(-4, 4), d.bias[2] = random() % 2 ? real(-0.01f, 0.01f) : 0;
        // rooms that hold all of it, and ones that do not
        const uint32_t to = d.each * instances, room = kMostTris + random() % 60, floats = random() % 3 * kMostCorners * stride;
        std::vector<Tri> a(room), b(room);
        std::vector<float> made(floats + 1), madeCpp;
        for (uint32_t from = 0; from < to;) {
            setup::Room ra{a.data(), made.data(), room, floats, 0, 0}, rb = ra;
            rb.tris = b.data();
            const auto t0 = std::chrono::steady_clock::now();
            const uint32_t next = setup::runCpp(d, from, to, &ra);
            const auto t1 = std::chrono::steady_clock::now();
            madeCpp.assign(made.begin(), made.begin() + ra.madeCount);
            const auto t2 = std::chrono::steady_clock::now();
            const uint32_t nextRust = setup::runRust(d, from, to, &rb);
            const auto t3 = std::chrono::steady_clock::now();
            cpp += std::chrono::duration<double, std::milli>(t1 - t0).count(), rust += std::chrono::duration<double, std::milli>(t3 - t2).count();
            bool same = nextRust == next && ra.trisCount == rb.trisCount && ra.madeCount == rb.madeCount && alike(madeCpp.data(), made.data(), ra.madeCount);
            for (uint32_t i = 0; same && i < ra.trisCount; i++) {
                const Tri &x = a[i], &y = b[i];
                same = memcmp(&x, &y, offsetof(Tri, ox)) == 0 && alike(&x.ox, &y.ox, (offsetof(Tri, at) - offsetof(Tri, ox)) / 4) &&
                       (stride == 0 || memcmp(x.at, y.at, sizeof x.at + sizeof x.flat) == 0) && memcmp(&x.square, &y.square, 16) == 0;
            }
            wrong += !same, tris += ra.trisCount, cut += ra.madeCount != 0;
            if (next == from && (floats != 0 || stride == 0)) wrong++;   // (there was room to go on)
            if (next == from) from++, short_++;
            else from = next;
        }
    }
    CHECK_EQ(wrong, 0u);
    CHECK(tris > 300000 && cut > 10000 && short_ > 1000);
    if (getenv("ARCTURUS_ENGINE_BENCH") != nullptr) printf("  %llu triangles: %.1f ms by C++, %.1f ms by Rust\n", (unsigned long long)tris, cpp, rust);
}

TEST(rust_covers_a_tile_as_cpp_does) {
    using namespace cpu;
    std::mt19937 random(13);
    auto real = [&](float low, float high) { return low + (high - low) * float(random() % 65536) / 65536.0f; };
    uint64_t wrong = 0, wrongRuns = 0, off = 0, found = 0, wholes = 0;
    double cpp = 0, rust = 0;
    for (int round = 0; round < 60000; round++) {
        // a triangle, a line or a point set up for a window of 192 pixels, and the tile in the middle of it or a corner's
        const float far = round % 4 == 0 ? 100.0f : round % 4 == 1 ? 8.0f : round % 4 == 2 ? 1.2f : 0.15f;
        const float cx = real(-1, 1), cy = real(-1, 1);
        float position[12] = {}, size = real(1, 90);
        for (int v = 0; v < 3; v++) {
            position[4 * v] = cx + real(-far, far), position[4 * v + 1] = cy + real(-far, far), position[4 * v + 3] = 1;
            // (corners on whole pixels and halves, where an edge goes through centres)
            if (round % 3 == 0) for (int c = 0; c < 2; c++) position[4 * v + c] = std::round(position[4 * v + c] * 192) / 192;
        }
        const uint32_t corners[3] = {0, 1, 2};
        setup::Draw d{};
        d.position = position, d.varyings = position, d.sizes = &size, d.vertices = 3, d.primitives = corners;
        d.sides = random() % 8 == 0 ? 1 + random() % 2 : 3, d.each = 1, d.perInstance = 3;
        if (d.sides == 1) position[0] = cx, position[1] = cy;
        d.vertices = 3;
        std::vector<float> sizes(3, size);
        d.sizes = sizes.data();
        d.centre[0] = d.centre[1] = d.half[0] = d.half[1] = 96, d.range = 1;
        d.guard[0] = d.guard[1] = setup::kGuard / 96;
        const int32_t inset = random() % 3 == 0 ? int32_t(random() % 70) : 0;
        d.seen[0] = inset, d.seen[1] = inset / 2, d.seen[2] = 192 - inset / 3, d.seen[3] = 192 - inset;
        setup::Tri tris[setup::kMostTris];
        setup::Room room{tris, nullptr, setup::kMostTris, 0, 0, 0};
        setup::run(d, 0, 1, &room);
        for (uint32_t n = 0; n < room.trisCount; n++) {
            const setup::Tri& t = tris[n];
            const int32_t tx = int32_t(random() % 3) * 64, ty = int32_t(random() % 3) * 64;
            const cover::Rect r{std::max(t.x0, tx), std::max(t.y0, ty), std::min(t.x1, tx + 64), std::min(t.y1, ty + 64)};
            if (r.empty()) continue;
            const uint32_t samples = 1u << random() % 3;
            cover::Block a[cover::kMostBlocks], b[cover::kMostBlocks];
            const auto t0 = std::chrono::steady_clock::now();
            const uint32_t many = cover::blocksCpp(t, r, samples, a);
            const auto t1 = std::chrono::steady_clock::now();
            const uint32_t manyRust = cover::blocksRust(t, r, samples, b);
            const auto t2 = std::chrono::steady_clock::now();
            cpp += std::chrono::duration<double, std::milli>(t1 - t0).count(), rust += std::chrono::duration<double, std::milli>(t2 - t1).count();
            wrong += many != manyRust || memcmp(a, b, many * sizeof a[0]) != 0;
            found += many;
            // and both against what the edges say of each pixel
            uint8_t seen[64][64] = {}, should[64][64] = {};
            for (uint32_t i = 0; i < many; i++) {
                for (uint32_t l = 0; l < 32; l++) {
                    for (uint32_t s = 0; s < samples; s++) {
                        if (a[i].hit[s] >> l & 1) seen[a[i].y + cover::laneY(l) - ty][a[i].x + cover::laneX(l) - tx] |= 1u << s;
                    }
                }
            }
            for (int32_t y = r.y0; y < r.y1; y++) {
                for (int32_t x = r.x0; x < r.x1; x++) {
                    for (uint32_t s = 0; s < samples; s++) {
                        const int32_t *at = cover::kAt[samples][s];
                        bool in = true;
                        if (t.square != 0) {
                            const float fx = float(x) + float(at[0]) / 16 - t.ox, fy = float(y) + float(at[1]) / 16 - t.oy;
                            in = fx >= 0 && fx < t.square && fy >= 0 && fy < t.square;
                        }
                        for (int e = 0; e < 3 && in; e++) in = t.a[e] * (int64_t(x) * 256 + at[0] * 16) + t.b[e] * (int64_t(y) * 256 + at[1] * 16) + t.c[e] >= 0;
                        should[y - ty][x - tx] |= uint32_t(in) << s;
                    }
                }
            }
            off += memcmp(seen, should, sizeof seen) != 0;
            if (t.square != 0 || samples != 1) continue;
            cover::Run ra[64] = {}, rb[64] = {};
            const bool whole = cover::runsCpp(t, r, ra);
            wrongRuns += whole != cover::runsRust(t, r, rb) || memcmp(ra, rb, sizeof ra) != 0;
            wholes += whole;
            for (int32_t y = r.y0; y < r.y1; y++) {
                for (int32_t x = r.x0; x < r.x1; x++) {
                    const cover::Run& run = ra[y - r.y0];
                    off += (whole || (x >= run.from && x < run.to)) != (should[y - ty][x - tx] != 0);
                }
            }
        }
    }
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(wrongRuns, 0u);
    CHECK_EQ(off, 0u);
    CHECK(found > 300000 && wholes > 100);
    if (getenv("ARCTURUS_ENGINE_BENCH") != nullptr) printf("  %llu blocks, %llu tiles whole: %.1f ms by C++, %.1f ms by Rust\n", (unsigned long long)found, (unsigned long long)wholes, cpp, rust);
}

TEST(rust_tests_depth_and_stencil_as_cpp_does) {
    using namespace cpu;
    std::mt19937 random(17);
    const float some[] = {0.0f, -0.0f, 0.25f, 0.5f, 0.5f, 0.75f, 1.0f, INFINITY, NAN};
    // a lane at a time, as Metal's table has it
    auto passes = [](uint32_t function, float a, float b) {
        const bool all[] = {false, a < b, a == b, a <= b, a > b, a != b, a >= b};
        return function > 6 || all[function];
    };
    auto becomes = [](uint32_t operation, uint8_t v, uint8_t reference) {
        const int all[] = {v, 0, reference, std::min(v + 1, 255), std::max(v - 1, 0), ~v, v + 1, v - 1};
        return uint8_t(all[operation]);
    };
    uint64_t wrong = 0, off = 0, passed = 0, changed = 0;
    double cpp = 0, rust = 0;
    constexpr int kRounds = 200000;
    for (int round = 0; round < kRounds; round++) {
        depth::Tests t{uint32_t(random() % 4), uint32_t(random() % 9), {}};
        for (depth::Face& f : t.faces) {
            f = {uint32_t(random() % 9), {uint32_t(random() % 8), uint32_t(random() % 8), uint32_t(random() % 8)}, uint32_t(random() % 2 ? ~0u : random()),
                 uint32_t(random() % 2 ? 0xff : random()), uint32_t(random() % 2 ? random() % 4 : random())};
        }
        const uint32_t mask = random() % 3 ? uint32_t(random()) : ~0u, front = random() % 3 ? uint32_t(random()) : random() % 2 ? 0 : ~0u;
        float z[32], was[32];
        uint8_t before[32], a[32], b[32];
        for (int i = 0; i < 32; i++) z[i] = some[random() % 9], was[i] = some[random() % 9], before[i] = uint8_t(random() % 2 ? random() % 4 : random() % 3 ? random() : 255);
        memcpy(a, before, 32), memcpy(b, before, 32);
        const auto t0 = std::chrono::steady_clock::now();
        const uint32_t pa = depth::runCpp(t, mask, front, z, was, a);
        const auto t1 = std::chrono::steady_clock::now();
        const uint32_t pb = depth::runRust(t, mask, front, z, was, b);
        const auto t2 = std::chrono::steady_clock::now();
        cpp += std::chrono::duration<double, std::nano>(t1 - t0).count() / kRounds, rust += std::chrono::duration<double, std::nano>(t2 - t1).count() / kRounds;
        wrong += pa != pb || memcmp(a, b, 32) != 0;
        for (int i = 0; i < 32; i++) {
            const depth::Face& f = t.faces[front >> i & 1 ? 0 : 1];
            const bool here = mask >> i & 1, near = (t.is & 1) == 0 || passes(t.compare, z[i], was[i]);
            const bool through = (t.is & 2) == 0 || passes(f.compare, float(f.reference & f.readMask & 0xff), float(before[i] & f.readMask & 0xff));
            uint8_t v = before[i];
            if (here && (t.is & 2)) {
                const uint8_t made = becomes(f.operations[!through ? 0 : !near ? 1 : 2], v, uint8_t(f.reference));
                v = uint8_t((v & ~f.writeMask) | (made & f.writeMask));
            }
            off += v != a[i] || (pa >> i & 1) != (here && near && through);
            changed += v != before[i], passed += pa >> i & 1;
        }
    }
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(off, 0u);
    CHECK(passed > 100000 && changed > 100000);
    if (getenv("ARCTURUS_ENGINE_BENCH") != nullptr) printf("  a block's: %.0f ns by C++, %.0f ns by Rust\n", cpp, rust);
}

TEST(rust_blends_as_cpp_does) {
    using namespace cpu;
    std::mt19937 random(19);
    const float some[] = {0.0f, -0.0f, 1.0f, 0.5f, -0.25f, 1.5f, 1e-7f, 3e38f, INFINITY, -INFINITY, NAN};
    auto number = [&] { return random() % 8 == 0 ? some[random() % 11] : float(random() % 65536) / 65535.0f; };
    uint64_t wrong = 0, wrongWords = 0, unlike = 0;
    double cpp[2] = {}, rust[2] = {};
    constexpr int kRounds = 100000;
    for (int round = 0; round < kRounds; round++) {
        const uint32_t kind = random() % 3;
        blend::How h{};
        h.is = random() % 4, h.channels = random() % 2 ? 15 : random() % 16, h.range = random() % 3;
        h.rgbOp = random() % 5, h.alphaOp = random() % 5;
        h.srcRgb = random() % 20, h.dstRgb = random() % 20, h.srcAlpha = random() % 20, h.dstAlpha = random() % 20;
        // (a third of them a layer over another)
        if (kind == 0) h.rgbOp = h.alphaOp = 0, h.srcRgb = random() % 2 ? 1 : 4, h.srcAlpha = random() % 2 ? 1 : 4, h.dstRgb = h.dstAlpha = 5;
        for (float& f : h.constant) f = number();
        alignas(64) uint32_t color[4][32], second[4][32], dst[4][32], a[4][32], b[4][32], ra[32], rb[32];
        for (uint32_t* p : {&color[0][0], &second[0][0], &dst[0][0]}) {
            for (int i = 0; i < 128; i++) {
                const float f = number();
                memcpy(&p[i], &f, 4);
            }
        }
        for (int i = 0; i < 32; i++) ra[i] = rb[i] = uint32_t(random());
        const uint32_t (*with)[32] = random() % 2 ? second : nullptr;
        const auto t0 = std::chrono::steady_clock::now();
        blend::coloursCpp(h, color, with, dst, a);
        const auto t1 = std::chrono::steady_clock::now();
        blend::coloursRust(h, color, with, dst, b);
        const auto t2 = std::chrono::steady_clock::now();
        const bool bgra = random() % 2;
        blend::wordsCpp(h, bgra, color, with, ra);
        const auto t3 = std::chrono::steady_clock::now();
        blend::wordsRust(h, bgra, color, with, rb);
        const auto t4 = std::chrono::steady_clock::now();
        const auto took = [](auto from, auto to) { return std::chrono::duration<double, std::nano>(to - from).count() / kRounds; };
        cpp[0] += took(t0, t1), rust[0] += took(t1, t2), cpp[1] += took(t2, t3), rust[1] += took(t3, t4);
        // (what is no number may be any such)
        auto same = [](uint32_t x, uint32_t y) { return x == y || ((x & 0x7fffffff) > 0x7f800000 && (y & 0x7fffffff) > 0x7f800000); };
        for (int i = 0; i < 128; i++) wrong += !same(a[0][i], b[0][i]);
        wrongWords += memcmp(ra, rb, sizeof ra) != 0;
        // the short way of a layer and the long one of everything
        h.is ^= blend::How::kLong;
        blend::coloursRust(h, color, with, dst, b);
        for (int i = 0; i < 128; i++) unlike += !same(a[0][i], b[0][i]);
    }
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(wrongWords, 0u);
    CHECK_EQ(unlike, 0u);
    if (getenv("ARCTURUS_ENGINE_BENCH") != nullptr) printf("  a block's floats: %.0f ns by C++, %.0f by Rust; its words: %.0f and %.0f\n", cpp[0], rust[0], cpp[1], rust[1]);
}

TEST(rust_gathers_vertices_as_cpp_does) {
    using namespace cpu;
    using Clock = std::chrono::steady_clock;
    std::mt19937 random(30);
    uint32_t wrong[4] = {}, tables = 0, none = 0;
    for (uint32_t round = 0; round < 20000; round++) {
        const uint32_t count = 1 + random() % 200, wide = random() % 2, most = random() % 3 == 0 ? ~0u : 1 + random() % 300, restarts = random() % 3 ? 0 : 1 + random() % 8;
        std::vector<uint8_t> bytes(1 + (wide ? 4 : 2) * size_t(count));
        assemble::Indices in{bytes.data() + 1, bytes.size() - 1, 0, wide, count};
        for (uint32_t i = 0; i < count; i++) {
            const uint32_t v = restarts != 0 && random() % restarts == 0 ? in.restart() : random() % most;
            memcpy(&bytes[1 + (wide ? 4 : 2) * size_t(i)], &v, wide ? 4 : 2);
        }
        if (random() % 4 == 0) in.from = random() % 8 ? random() % (2 * count) : ~0ull - random() % 4;
        if (random() % 8 == 0) in.bytes = random() % bytes.size();
        std::vector<uint32_t> a(count), b(count);
        uint32_t ra[2] = {}, rb[2] = {};
        const bool any = assemble::readCpp(in, a.data(), ra);
        wrong[0] += any != assemble::readRust(in, b.data(), rb) || a != b || (any && (ra[0] != rb[0] || ra[1] != rb[1]));
        if (!any) {
            none++;
            continue;
        }
        const size_t room = assemble::placesFor(count, ra);
        tables += room <= uint64_t(ra[1]) - ra[0];
        const std::vector<uint32_t> drawn = a;
        std::vector<uint32_t> places(room), va(count), vb(count);
        const uint32_t n = assemble::onceCpp(a.data(), count, in.restart(), ra, places.data(), room, va.data());
        wrong[1] += n != assemble::onceRust(b.data(), count, in.restart(), rb, places.data(), room, vb.data()) || a != b || va != vb;
        // (and what is there is what was drawn, each once)
        wrong[1] += std::set<uint32_t>(va.begin(), va.begin() + n).size() != n;
        for (uint32_t i = 0; i < count; i++) wrong[1] += drawn[i] == in.restart() ? a[i] != drawn[i] : a[i] >= n || va[a[i]] != drawn[i];
        const Primitive kind = Primitive(random() % 5);
        const size_t words = assemble::mostWords(kind, count);
        std::vector<uint32_t> pa(words + 1, 0xa5a5a5a5), pb = pa;
        const size_t made = assemble::primitivesCpp(kind, a.data(), count, in.restart(), pa.data());
        wrong[2] += made != assemble::primitivesRust(kind, a.data(), count, in.restart(), pb.data()) || made > words || pa != pb;
        uint32_t from[12][32];
        for (auto& row : from) for (uint32_t& v : row) v = uint32_t(random());
        const uint32_t channels = random() % 13, lanes = 1 + random() % 32;
        std::vector<uint32_t> ka(channels * lanes + 1, 0xa5a5a5a5), kb = ka;
        assemble::keepCpp(from, channels, lanes, ka.data()), assemble::keepRust(from, channels, lanes, kb.data());
        wrong[3] += ka != kb;
    }
    for (uint32_t w : wrong) CHECK_EQ(w, 0u);
    CHECK(tables > 1000 && none > 10);

    if (getenv("ARCTURUS_ENGINE_BENCH") == nullptr) return;
    auto time = [&](const char* what, auto cpp, auto rust) {
        const auto t0 = Clock::now();
        for (uint32_t i = 0; i < 200; i++) cpp();
        const auto t1 = Clock::now();
        for (uint32_t i = 0; i < 200; i++) rust();
        const auto t2 = Clock::now();
        printf("  %-28s %7.1f us by C++, %7.1f by Rust\n", what, std::chrono::duration<double, std::micro>(t1 - t0).count() / 200, std::chrono::duration<double, std::micro>(t2 - t1).count() / 200);
    };
    // a grid of 128 by 128, two triangles a square
    std::vector<uint16_t> grid;
    for (uint32_t y = 0; y < 128; y++) {
        for (uint32_t x = 0; x < 128; x++) {
            const uint32_t v = y * 129 + x;
            for (uint32_t i : {v, v + 1, v + 129, v + 1, v + 130, v + 129}) grid.push_back(uint16_t(i));
        }
    }
    const uint32_t count = uint32_t(grid.size());
    const assemble::Indices in{reinterpret_cast<const uint8_t*>(grid.data()), 2 * grid.size(), 0, 0, count};
    std::vector<uint32_t> read(count), index, vertices(count), out(3 * size_t(count));
    uint32_t range[2];
    time("98304 indices read", [&] { assemble::readCpp(in, read.data(), range); }, [&] { assemble::readRust(in, read.data(), range); });
    std::vector<uint32_t> places(assemble::placesFor(count, range)), table(262144);
    time("each vertex once", [&] { index = read, assemble::onceCpp(index.data(), count, 0xffff, range, places.data(), places.size(), vertices.data()); },
         [&] { index = read, assemble::onceRust(index.data(), count, 0xffff, range, places.data(), places.size(), vertices.data()); });
    // (the same far apart, by the table)
    for (uint32_t& v : read) v *= 200000;
    const uint32_t far[2] = {0, ~0u - 1};
    time("... by a table", [&] { index = read, assemble::onceCpp(index.data(), count, ~0u, far, table.data(), table.size(), vertices.data()); },
         [&] { index = read, assemble::onceRust(index.data(), count, ~0u, far, table.data(), table.size(), vertices.data()); });
    time("triangles", [&] { assemble::primitivesCpp(Primitive::kTriangle, index.data(), count, 0xffff, out.data()); },
         [&] { assemble::primitivesRust(Primitive::kTriangle, index.data(), count, 0xffff, out.data()); });
    time("a strip of them", [&] { assemble::primitivesCpp(Primitive::kTriangleStrip, index.data(), count, 0xffff, out.data()); },
         [&] { assemble::primitivesRust(Primitive::kTriangleStrip, index.data(), count, 0xffff, out.data()); });
    uint32_t from[12][32] = {};
    time("512 batches' outputs", [&] { for (uint32_t i = 0; i < 512; i++) assemble::keepCpp(from, 12, 32, out.data() + 384 * i); }, [&] { for (uint32_t i = 0; i < 512; i++) assemble::keepRust(from, 12, 32, out.data() + 384 * i); });
}

TEST(rust_draws_into_a_target_as_cpp_does) {
    using namespace cpu;
    using target::Target;
    using Clock = std::chrono::steady_clock;
    std::mt19937 random(29);
    static const struct { PixelFormat format; uint32_t bpp; const char* name; } kinds[] = {
        {PixelFormat::kRGBA8Unorm, 4, "RGBA8"}, {PixelFormat::kBGRA8Unorm, 4, "BGRA8"}, {PixelFormat::kRGBA16Float, 8, "RGBA16Float"}, {PixelFormat::kR32Float, 4, "R32Float"},
        {PixelFormat::kBGRA8UnormSrgb, 4, "BGRA8 sRGB"}, {PixelFormat::kR8Unorm, 1, "R8"}, {PixelFormat::kRG8Unorm, 2, "RG8"}, {PixelFormat::kRG11B10Float, 4, "RG11B10Float"}};
    constexpr uint32_t kWide = 40, kHigh = 24;
    setup::Tri tris[2]{};
    tris[0].front = 1;
    // a target in the middle of bytes that are nobody's
    struct Held {
        std::vector<uint8_t> bytes;
        Target t{};
        Held(PixelFormat format, uint32_t bpp, uint32_t samples, uint32_t spare, std::mt19937& random) {
            t.format = format, t.bpp = bpp, t.width = kWide, t.height = kHigh, t.bytes = bytesOf(format), t.range = rangeOf(format);
            t.pitch = uint64_t(kWide) * samples * bpp + spare;
            bytes.resize(t.pitch * kHigh + 128);
            for (uint8_t& b : bytes) b = uint8_t(random());
            t.data = bytes.data() + 64;
        }
        Held(const Held& h) : bytes(h.bytes), t(h.t) { t.data = bytes.data() + 64; }
    };
    auto batch = [&](pixels::Quads* q, uint32_t* mask) {
        q->whole = random() % 2, q->count = q->whole ? 8 : 1 + random() % 8;
        const int32_t x = int32_t(random() % ((kWide - 8) / 2 + 1)) * 2, y = int32_t(random() % ((kHigh - 4) / 2 + 1)) * 2;
        const uint32_t from = random() % (kWide / 2 * (kHigh / 2));
        for (uint32_t k = 0; k < 8; k++) {
            // (no pixel twice, as the walk has it)
            const uint32_t at = (from + 7 * k) % (kWide / 2 * (kHigh / 2));
            q->tri[k] = &tris[random() % 2];
            q->x[k] = q->whole ? x + int32_t(k & 3) * 2 : int32_t(at % (kWide / 2)) * 2, q->y[k] = q->whole ? y + int32_t(k >> 2) * 2 : int32_t(at / (kWide / 2)) * 2;
        }
        *mask = (random() % 2 ? ~0u : uint32_t(random())) & (q->count == 8 ? ~0u : (1u << (4 * q->count)) - 1);
    };
    auto howOf = [&] {
        blend::How h{};
        h.is = random() % 2, h.channels = random() % 2 ? 15 : random() % 16;
        h.rgbOp = random() % 5, h.alphaOp = random() % 5, h.srcRgb = random() % 19, h.dstRgb = random() % 19, h.srcAlpha = random() % 19, h.dstAlpha = random() % 19;
        if (random() % 3 == 0) h.rgbOp = h.alphaOp = 0, h.srcRgb = h.srcAlpha = 1, h.dstRgb = h.dstAlpha = 5;
        for (float& f : h.constant) f = float(random() % 256) / 255.0f;
        return h;
    };
    const float some[] = {-0.0f, 1.0f, -0.25f, 1.5f, 1e-7f, 7e4f, INFINITY, NAN};
    auto number = [&] { return random() % 8 == 0 ? some[random() % 8] : float(random() % 65536) / 65535.0f; };
    uint32_t washed = 0;
    for (const auto& kind : kinds) {
        uint32_t laid = 0, read = 0, mixed = 0;
        for (uint32_t round = 0; round < 6000; round++) {
            const uint32_t samples = 1u << (random() % 2 ? 0 : random() % 3), s = random() % samples;
            Held a(kind.format, kind.bpp, samples, uint32_t(random() % 32), random), b(a);
            blend::How h = howOf();
            h.range = uint32_t(a.t.range);
            // (a sum that is no number is any such where the target keeps all of its bits)
            if (kind.format == PixelFormat::kR32Float) h.is = 0;
            alignas(64) uint32_t color[4][32], second[4][32], ha[4][32] = {}, hb[4][32] = {};
            for (uint32_t i = 0; i < 128; i++) {
                const float f = number(), g = number();
                memcpy(&color[0][0] + i, &f, 4), memcpy(&second[0][0] + i, &g, 4);
            }
            pixels::Quads q{};
            uint32_t mask;
            batch(&q, &mask);
            target::heldCpp(a.t, q, samples, s, mask, ha), target::heldRust(b.t, q, samples, s, mask, hb);
            for (uint32_t i = 0; i < 128; i++) read += (mask >> (i % 32) & 1) != 0 && ha[i / 32][i % 32] != hb[i / 32][i % 32];
            const uint32_t(*with)[32] = random() % 2 ? second : nullptr;
            target::layCpp(a.t, h, q, samples, s, mask, color, with), target::layRust(b.t, h, q, samples, s, mask, color, with);
            laid += a.bytes != b.bytes;
            if (samples != 1 || !target::washes(a.t, h)) continue;
            washed++;
            for (uint32_t c = 0; c < 4; c++) std::fill(color[c], color[c] + 32, color[c][0]);
            target::Wash wa{}, wb{};
            target::mixCpp(a.t, h, color, &wa), target::mixRust(b.t, h, color, &wb);
            const int32_t x = int32_t(random() % kWide), y = int32_t(random() % kHigh);
            const cover::Rect r{x, y, x + 1 + int32_t(random() % (kWide - uint32_t(x))), y + 1 + int32_t(random() % (kHigh - uint32_t(y)))};
            target::washCpp(a.t, wa, r), target::washRust(b.t, wb, r);
            mixed += wa.fills != wb.fills || memcmp(wa.key, wb.key, sizeof wa.key) != 0 || a.bytes != b.bytes;
        }
        if (laid + read + mixed != 0) printf("  %s: %u laid, %u read, %u washed differ\n", kind.name, laid, read, mixed);
        CHECK_EQ(laid + read + mixed, 0u);
    }
    CHECK(washed > 2000);
    uint32_t wrong = 0;
    for (uint32_t round = 0; round < 20000; round++) {
        const uint32_t samples = 1u << (random() % 2 ? 0 : random() % 3), s = random() % samples;
        Held a(PixelFormat::kDepth32Float, 4, samples, uint32_t(random() % 32), random), sa(PixelFormat::kR8Unorm, 1, samples, uint32_t(random() % 32), random);
        for (size_t i = 0; i + 4 <= a.bytes.size(); i += 4) {
            const float f = float(random() % 8) / 8.0f;
            memcpy(&a.bytes[i], &f, 4);
        }
        Held b(a), sb(sa);
        depth::Tests t{1 + uint32_t(random() % 3), uint32_t(random() % 8), {}};
        for (depth::Face& f : t.faces) {
            f = {uint32_t(random() % 8), {uint32_t(random() % 8), uint32_t(random() % 8), uint32_t(random() % 8)}, uint32_t(random() % 256), uint32_t(random() % 256), uint32_t(random() % 256)};
        }
        alignas(64) float z[32];
        for (float& f : z) f = float(random() % 8) / 8.0f;
        pixels::Quads q{};
        uint32_t mask;
        batch(&q, &mask);
        const bool writes = random() % 2;
        const uint32_t pa = target::testCpp(a.t, sa.t, t, writes, q, samples, s, mask, z), pb = target::testRust(b.t, sb.t, t, writes, q, samples, s, mask, z);
        wrong += pa != pb || a.bytes != b.bytes || sa.bytes != sb.bytes;
    }
    CHECK_EQ(wrong, 0u);

    if (getenv("ARCTURUS_ENGINE_BENCH") == nullptr) return;
    alignas(64) uint32_t color[4][32], got[4][32];
    for (uint32_t i = 0; i < 128; i++) {
        const float f = float(i) / 128.0f;
        memcpy(&color[0][0] + i, &f, 4);
    }
    constexpr uint32_t kTimes = 200000;
    auto time = [&](const char* what, const char* of, auto cpp, auto rust) {
        const auto t0 = Clock::now();
        for (uint32_t i = 0; i < kTimes; i++) cpp();
        const auto t1 = Clock::now();
        for (uint32_t i = 0; i < kTimes; i++) rust();
        const auto t2 = Clock::now();
        printf("  %-12s %-12s %6.1f ns by C++, %6.1f by Rust\n", of, what, std::chrono::duration<double, std::nano>(t1 - t0).count() / kTimes, std::chrono::duration<double, std::nano>(t2 - t1).count() / kTimes);
    };
    for (const auto& kind : kinds) {
        Held a(kind.format, kind.bpp, 1, 0, random);
        pixels::Quads whole{}, apart{};
        for (uint32_t k = 0; k < 8; k++) {
            whole.tri[k] = apart.tri[k] = tris;
            whole.x[k] = int32_t(k & 3) * 2, whole.y[k] = int32_t(k >> 2) * 2, apart.x[k] = int32_t(4 * k), apart.y[k] = int32_t(2 * k);
        }
        whole.count = apart.count = 8, whole.whole = 1;
        blend::How plain{}, over{};
        plain.channels = over.channels = 15, over.is = 1, over.srcRgb = over.srcAlpha = 1, over.dstRgb = over.dstAlpha = 5, over.range = uint32_t(a.t.range);
        time("a block", kind.name, [&] { target::layCpp(a.t, plain, whole, 1, 0, ~0u, color, nullptr); }, [&] { target::layRust(a.t, plain, whole, 1, 0, ~0u, color, nullptr); });
        time("blended", kind.name, [&] { target::layCpp(a.t, over, whole, 1, 0, ~0u, color, nullptr); }, [&] { target::layRust(a.t, over, whole, 1, 0, ~0u, color, nullptr); });
        time("quads apart", kind.name, [&] { target::layCpp(a.t, over, apart, 1, 0, 0x7bde7bde, color, nullptr); }, [&] { target::layRust(a.t, over, apart, 1, 0, 0x7bde7bde, color, nullptr); });
        time("read", kind.name, [&] { target::heldCpp(a.t, whole, 1, 0, ~0u, got); }, [&] { target::heldRust(a.t, whole, 1, 0, ~0u, got); });
        if (!target::washes(a.t, over)) continue;
        target::Wash w{};
        time("mixed", kind.name, [&] { target::mixCpp(a.t, over, color, &w); }, [&] { target::mixRust(a.t, over, color, &w); });
        w.fills = false;
        const cover::Rect r{0, 0, int32_t(kWide), int32_t(kHigh)};
        time("washed", kind.name, [&] { target::washCpp(a.t, w, r); }, [&] { target::washRust(a.t, w, r); });
        w.fills = true;
        time("filled", kind.name, [&] { target::washCpp(a.t, w, r); }, [&] { target::washRust(a.t, w, r); });
    }
    Held d(PixelFormat::kDepth32Float, 4, 1, 0, random), st(PixelFormat::kR8Unorm, 1, 1, 0, random);
    pixels::Quads whole{};
    for (uint32_t k = 0; k < 8; k++) whole.tri[k] = tris, whole.x[k] = int32_t(k & 3) * 2, whole.y[k] = int32_t(k >> 2) * 2;
    whole.count = 8, whole.whole = 1;
    alignas(64) float z[32] = {};
    for (uint32_t is = 1; is < 4; is++) {
        depth::Tests t{is, 3, {}};
        t.faces[0] = t.faces[1] = {7, {0, 0, 2}, 255, 255, 1};
        time(is == 1 ? "depth" : is == 2 ? "stencil" : "both", "a test", [&] { target::testCpp(d.t, st.t, t, true, whole, 1, 0, ~0u, z); }, [&] { target::testRust(d.t, st.t, t, true, whole, 1, 0, ~0u, z); });
    }
}

TEST(rust_writes_rectangles_as_cpp_does) {
    using namespace cpu;
    using blit::Way;
    using Clock = std::chrono::steady_clock;
    const bool bench = getenv("ARCTURUS_ENGINE_BENCH") != nullptr;
    std::mt19937 random(28);
    static const struct { PixelFormat format; uint32_t bpp; } kinds[] = {{PixelFormat::kRGBA8Unorm, 4}, {PixelFormat::kBGRA8Unorm, 4}, {PixelFormat::kRGBA8UnormSrgb, 4}, {PixelFormat::kR8Unorm, 1},
                                                                         {PixelFormat::kRG8Unorm, 2}, {PixelFormat::kRGBA16Float, 8}, {PixelFormat::kRGBA32Float, 16}, {PixelFormat::kRG11B10Float, 4}};
    static const char* const names[] = {"copied", "turned", "nearest", "filtered", "first samples", "resolved"};
    for (uint32_t w = 0; w < 6; w++) {
        uint32_t wrong = 0;
        for (uint32_t round = 0; round < 1500; round++) {
            const auto& kind = kinds[random() % 8];
            blit::Blit b{};
            b.way = Way(w), b.format = kind.format, b.plain = blit::plainOf(kind.format), b.bpp = kind.bpp;
            b.samples = w >= 4 ? 2u << random() % 2 : 1;
            b.width = 1 + random() % 80, b.height = 1 + random() % 40, b.fromWidth = b.width, b.fromHeight = b.height;
            if (b.way == Way::kTurn && (b.turn = 1 + random() % 5) % 2 == 1 && b.turn != 5) std::swap(b.fromWidth, b.fromHeight);
            if (b.way == Way::kNearest || b.way == Way::kLinear) b.fromWidth = 1 + random() % 80, b.fromHeight = 1 + random() % 40;
            b.fromPitch = uint64_t(b.fromWidth) * b.samples * b.bpp + random() % 32, b.toPitch = uint64_t(b.width) * b.bpp + random() % 32;
            // (floats of any bits but no infinities or what is no number, whose bits an addition may choose)
            std::vector<uint8_t> from(b.fromPitch * b.fromHeight), x(b.toPitch * b.height, 0xa5), y = x;
            for (uint8_t& v : from) v = uint8_t(random());
            if (b.bpp >= 8) for (size_t i = 0; i < from.size(); i++) from[i] = uint8_t(0x30 + random() % 16);
            b.from = from.data();
            const uint32_t first = random() % b.height, last = first + 1 + random() % (b.height - first);
            b.to = x.data(), blit::rowsCpp(b, first, last);
            b.to = y.data(), blit::rowsRust(b, first, last);
            wrong += x != y;
        }
        if (wrong != 0) printf("  %s: %u of 1500 differ\n", names[w], wrong);
        CHECK_EQ(wrong, 0u);
        for (uint32_t k = 0; bench && k < 2; k++) {
            blit::Blit b{};
            b.way = Way(w), b.format = k ? PixelFormat::kRGBA16Float : PixelFormat::kBGRA8Unorm, b.plain = blit::plainOf(b.format), b.bpp = k ? 8 : 4, b.samples = w >= 4 ? 4 : 1;
            const bool scales = b.way == Way::kNearest || b.way == Way::kLinear;
            b.width = 1024, b.height = 1024, b.fromWidth = scales ? 700 : 1024, b.fromHeight = scales ? 700 : 1024, b.turn = 1;
            b.fromPitch = uint64_t(b.fromWidth) * b.samples * b.bpp, b.toPitch = uint64_t(b.width) * b.bpp;
            std::vector<uint8_t> from(b.fromPitch * b.fromHeight, 0x32), to(b.toPitch * b.height);
            b.from = from.data(), b.to = to.data();
            blit::rowsCpp(b, 0, 1024);
            const auto t0 = Clock::now();
            blit::rowsCpp(b, 0, 1024);
            const auto t1 = Clock::now();
            blit::rowsRust(b, 0, 1024);
            const auto t2 = Clock::now();
            printf("  %-14s %s 1024 x 1024: %6.2f ms by C++, %6.2f by Rust\n", names[w], k ? "RGBA16Float" : "BGRA8      ", std::chrono::duration<double, std::milli>(t1 - t0).count(),
                   std::chrono::duration<double, std::milli>(t2 - t1).count());
        }
    }
}

TEST(rust_fetches_attributes_as_cpp_does) {
    using namespace cpu;
    using Clock = std::chrono::steady_clock;
    std::mt19937 random(27);
    std::vector<uint8_t> bytes(4096);
    for (uint8_t& b : bytes) b = uint8_t(random());
    uint32_t served = 0;
    for (uint32_t format = 0; format < 64; format++) {
        attributes::Attribute f{};
        if (!attributes::describe(VertexFormat(format), &f)) continue;
        served++;
        uint32_t wrong = 0;
        double took[2] = {};
        for (uint32_t round = 0; round < 4000; round++) {
            const uint32_t from = random() % 64;
            // (short ones too, which end in the middle of an element, and none at all)
            f.from = BufferView{random() % 64 ? bytes.data() + from : nullptr, 0};
            if (f.from.data != nullptr) f.from.bytes = random() % 2 ? bytes.size() - from : random() % 128;
            f.stride = random() % 8 ? random() % 64 : 0, f.offset = random() % 4 ? random() % 32 : uint32_t(random());
            uint32_t element[kLanes], count = random() % 2 ? kLanes : 1 + random() % kLanes, a[4][kLanes] = {}, b[4][kLanes] = {};
            const bool far = random() % 16 == 0;
            for (uint32_t i = 0; i < kLanes; i++) element[i] = far ? uint32_t(random()) : random() % 80;
            const auto t0 = Clock::now();
            attributes::fetchCpp(f, element, count, a);
            const auto t1 = Clock::now();
            attributes::fetchRust(f, element, count, b);
            took[0] += std::chrono::duration<double, std::nano>(t1 - t0).count(), took[1] += std::chrono::duration<double, std::nano>(Clock::now() - t1).count();
            for (uint32_t c = 0; c < 4; c++) {
                for (uint32_t i = 0; i < count; i++) {
                    float x, y;
                    memcpy(&x, &a[c][i], 4), memcpy(&y, &b[c][i], 4);
                    if (a[c][i] != b[c][i] && !(f.number == attributes::Number::kFloat && std::isnan(x) && std::isnan(y))) {
                        wrong++;
                        c = 4;
                        break;
                    }
                }
            }
        }
        if (wrong != 0) printf("  MTLVertexFormat %u: %u of 4000 differ\n", format, wrong);
        CHECK_EQ(wrong, 0u);
        if (getenv("ARCTURUS_ENGINE_BENCH") != nullptr) printf("  MTLVertexFormat %2u: %5.1f ns by C++, %5.1f by Rust\n", format, took[0] / 4000, took[1] / 4000);
    }
    CHECK_EQ(served, 52u);
}

TEST(rust_gives_pixels_what_cpp_does) {
    using namespace cpu;
    std::mt19937 random(23);
    const float some[] = {0.0f, -0.0f, 1e-30f, 3e38f, INFINITY, NAN};
    uint64_t wrong = 0;
    double took[2][2][3] = {};         // of a block and of quads, by each, each of the three
    uint64_t rounds[2] = {};
    for (int round = 0; round < 100000; round++) {
        setup::Tri tris[8] = {};
        const bool spoiled = random() % 8 == 0;
        auto number = [&](float most) { return spoiled && random() % 8 == 0 ? some[random() % 6] : most * (float(random() % 65536) / 32768.0f - 1); };
        for (setup::Tri& t : tris) {
            t.ox = number(2000), t.oy = number(2000), t.l1x = number(0.01f), t.l1y = number(0.01f), t.l2x = number(0.01f), t.l2y = number(0.01f);
            for (int k = 0; k < 3; k++) t.z[k] = number(1), t.w[k] = spoiled ? number(1) : 1 + number(0.9f);
            t.level = random() % 3 == 0;
            if (t.level) t.w[1] = t.w[2] = t.w[0];
        }
        pixels::Quads q{};
        q.whole = random() % 2, q.count = q.whole ? 8 : 1 + random() % 8;
        const int32_t x = int32_t(random() % 256) * 8, y = int32_t(random() % 512) * 4;
        for (uint32_t k = 0; k < q.count; k++) {
            q.tri[k] = &tris[q.whole ? 0 : random() % 8];
            q.x[k] = q.whole ? x + int32_t(k & 3) * 2 : int32_t(random() % 1024) * 2, q.y[k] = q.whole ? y + int32_t(k >> 2) * 2 : int32_t(random() % 1024) * 2;
        }
        const float sx = float(random() % 16) / 16, sy = float(random() % 16) / 16, low = random() % 2 ? 0 : 0.25f, high = random() % 2 ? 1 : 0.5f;
        const bool moves = random() % 2;
        pixels::Values a = {}, b = {};
        float za[32] = {}, zb[32] = {};
        using Clock = std::chrono::steady_clock;
        const auto t0 = Clock::now();
        pixels::linesCpp(q, sx, sy, &a);
        const auto t1 = Clock::now();
        pixels::depthsCpp(q, a, low, high, za);
        const auto t2 = Clock::now();
        pixels::correctCpp(q, moves, &a);
        const auto t3 = Clock::now();
        pixels::linesRust(q, sx, sy, &b);
        const auto t4 = Clock::now();
        pixels::depthsRust(q, b, low, high, zb);
        const auto t5 = Clock::now();
        pixels::correctRust(q, moves, &b);
        const auto t6 = Clock::now();
        const auto of = [](auto from, auto to) { return std::chrono::duration<double, std::nano>(to - from).count(); };
        double(&t)[2][3] = took[q.whole ? 0 : 1];
        t[0][0] += of(t0, t1), t[0][1] += of(t1, t2), t[0][2] += of(t2, t3), t[1][0] += of(t3, t4), t[1][1] += of(t4, t5), t[1][2] += of(t5, t6);
        rounds[q.whole ? 0 : 1]++;
        auto same = [&](const float* m, const float* n) {
            for (uint32_t i = 0; i < 4 * q.count; i++) {
                if (memcmp(&m[i], &n[i], 4) != 0 && !(std::isnan(m[i]) && std::isnan(n[i]))) return false;
            }
            return true;
        };
        for (uint32_t k = 0; k < sizeof a / 128; k++) wrong += !same(&a.line[0][0] + 32 * k, &b.line[0][0] + 32 * k);
        wrong += !same(za, zb);
    }
    CHECK_EQ(wrong, 0u);
    if (getenv("ARCTURUS_ENGINE_BENCH") == nullptr) return;
    for (int k = 0; k < 2; k++) {
        const double n = double(rounds[k]);
        printf("  %s: lines %.0f ns by C++ and %.0f by Rust, depths %.0f and %.0f, the perspective %.0f and %.0f\n", k ? "quads" : "a block", took[k][0][0] / n, took[k][1][0] / n,
               took[k][0][1] / n, took[k][1][1] / n, took[k][0][2] / n, took[k][1][2] / n);
    }
}

// Everything a batch of the processor's reads and writes, as SEED has it: two of one seed are the same
struct Lab {
    static constexpr uint32_t kViews = 3, kTexels = 1 << 16, kSlots = 16, kScratch = 64, kBuffer = 260;
    std::mt19937 random;
    alignas(64) uint32_t slots[kSlots][cpu::kLanes], outputs[cpu::kMaxOutputs][cpu::kLanes], system[cpu::kSystemCount][cpu::kLanes], attributes[31 * 4][cpu::kLanes],
        targets[8 * 4][cpu::kLanes];
    alignas(64) uint8_t scratch[kScratch * cpu::kLanes], shared[kBuffer], buffers[4][kBuffer + 4];
    float corners[4][4][4 * cpu::kMaxVaryings], shares[12][cpu::kLanes];
    std::vector<uint8_t> texels;
    std::unique_ptr<cpu::Environment> env = std::make_unique<cpu::Environment>();
    cpu::Batch b;
    explicit Lab(uint32_t seed) : random(seed) {
        // (of any bits, but the floats of them small numbers)
        static const std::vector<uint8_t> bytes = [] {
            std::mt19937 r(26);
            std::vector<uint8_t> v(kTexels);
            for (uint8_t& x : v) x = uint8_t(r());
            for (size_t i = 3; i < v.size(); i += 4) v[i] = uint8_t(0x3a + r() % 6);
            return v;
        }();
        texels = bytes;
        for (auto& row : slots) fill(row);
        for (auto& row : outputs) fill(row);
        for (auto& row : system) fill(row);
        for (auto& row : attributes) fill(row);
        for (auto& row : targets) fill(row);
        for (uint8_t& x : scratch) x = uint8_t(random());
        for (uint8_t& x : shared) x = uint8_t(random());
        for (auto& buffer : buffers) for (uint8_t& x : buffer) x = uint8_t(random());
        for (auto& t : corners) for (auto& c : t) for (float& x : c) x = near(4);
        for (auto& row : shares) for (float& x : row) x = near(1);
        // two buffers to read and two to write, one of each where no word begins, and none at the rest
        for (uint32_t k = 0; k < 4; k++) (k < 2 ? env->ubos : env->ssbos)[k & 1] = cpu::BufferView{buffers[k] + (k & 1 ? random() % 4 : 0), kBuffer - 3 * (random() % 2)};
        for (uint32_t k = 0; k < kViews; k++) picture(k);
        b.slots = slots[0], b.env = env.get(), b.shared = shared, b.sharedBytes = kBuffer, b.scratch = scratch;
        b.system = system, b.attributes = attributes, b.outputs = outputs, b.targets = targets;
        b.active = random() % 3 ? ~0u : uint32_t(random()), b.covered = random() % 3 ? ~0u : uint32_t(random());
        b.one = b.active == ~0u && random() % 2;
        for (uint32_t q = 0; q < 8; q++) {
            const auto& t = corners[b.one ? 0 : random() % 4];
            b.quads[q] = cpu::VaryingSource{t[0], t[1], t[2], t[3]};
        }
        b.bary1 = shares[0], b.bary2 = shares[1], b.line1 = shares[2], b.line2 = shares[3];
        for (uint32_t k = 0; k < 4; k++) b.baryDx[k] = shares[4 + k], b.baryDy[k] = shares[8 + k];
    }
    // a texture of any kind and size, and a sampler
    void picture(uint32_t k) {
        static const PixelFormat formats[] = {PixelFormat::kRGBA8Unorm, PixelFormat::kBGRA8Unorm, PixelFormat::kR8Unorm, PixelFormat::kA8Unorm, PixelFormat::kRGBA16Float, PixelFormat::kRGBA8UnormSrgb,
                                              PixelFormat::kRG8Uint, PixelFormat::kDepth32Float, PixelFormat::kR16Float, PixelFormat::kYCbCr8_420_2P};
        cpu::TextureView& v = env->textures[k];
        v.format = formats[random() % (sizeof formats / sizeof *formats)];
        const bool planes = v.format == PixelFormat::kYCbCr8_420_2P;
        v.type = planes || random() % 2 ? TextureType::k2D : TextureType(random() % 8);
        v.bytesPerPixel = planes ? 1 : formatInfo(v.format)->bytesPerPixel;
        const bool flat = v.type == TextureType::k1D || v.type == TextureType::k1DArray, cube = v.type == TextureType::kCube || v.type == TextureType::kCubeArray;
        v.width = 1 + random() % 16, v.height = flat ? 1 : cube ? v.width : 1 + random() % 16;
        v.samples = v.type == TextureType::k2DMultisample ? 4 : 1;
        v.depth = v.type == TextureType::kCube ? 6 : v.type == TextureType::kCubeArray ? 12 : v.type == TextureType::k3D || v.type == TextureType::k2DArray || v.type == TextureType::k1DArray ? 1 + random() % 6 : 1;
        v.levels = planes || v.samples > 1 || random() % 2 ? 1 : 1 + random() % 4;
        const bool plain = random() % 2;
        for (uint32_t c = 0; !plain && c < 4; c++) v.swizzle[c] = uint8_t(random() % 6);
        uint64_t at = 0;
        for (uint32_t l = 0; l < v.levels; l++) {
            TextureLevel& L = v.level[l];
            L.width = std::max(v.width >> l, 1u), L.height = std::max(v.height >> l, 1u);
            L.offset = at, L.pitch = (uint64_t(L.width) * v.samples * v.bytesPerPixel + random() % 9 + 7) & ~uint64_t(7);
            at += L.pitch * L.height;
        }
        v.sliceBytes = at;
        v.data = texels.data();
        if (planes) v.chroma = texels.data() + at, v.chromaPitch = (v.width + 1) / 2 * 2;
        if (at * v.depth + (planes ? 256 : 0) > kTexels) v.data = nullptr;
        cpu::describe(&v);
        SamplerDesc& s = env->samplers[k];
        s.minFilter = random() % 3, s.magFilter = random() % 4 ? s.minFilter : random() % 3, s.mipFilter = random() % 3;
        s.sAddress = random() % 2 ? 0 : random() % 6, s.tAddress = random() % 2 ? 0 : random() % 6, s.rAddress = random() % 6;
        s.normalizedCoordinates = random() % 4 != 0;
        if (random() % 3 == 0) s.lodMinClamp = float(random() % 20) / 8, s.lodMaxClamp = s.lodMinClamp + float(random() % 20) / 8;
        s.compareFunction = random() % 8, s.borderColor = random() % 3;
    }
    float near(float most) { return most * (float(random() % 65536) / 32768.0f - 1); }
    static uint32_t bits(float f) {
        uint32_t u;
        memcpy(&u, &f, 4);
        return u;
    }
    // a slot's lanes: numbers of one kind, or of any
    void fill(uint32_t (&row)[cpu::kLanes]) {
        static const uint32_t edges[] = {0, 1, 2, 31, 32, 33, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000, 0xffffffff, 0x3f800000, 0xbf800000, 0x3f7fffff,
                                         0x4b000000, 0x4f000000, 0x4effffff, 0xcf000000, 0x4f800000, 0x7f7fffff, 0x7f800000, 0xff800000, 0x7fc00000, 0x00800000, 0x007fffff, 0x46000000, 0x45ffffff,
                                         0x477fe000, 0x477ff000, 0x387fffff, 0x33000000, 0x3f000000, 0x40200000, 0xc0200000};
        const uint32_t kind = random() % 9;
        // (6: a texel's number; 7 and 8: places across a picture, texel by texel and wherever)
        const float from = kind == 7 ? float(random() % 8) : near(4), step = kind == 7 ? 1.0f : near(1), size = 1.0f + float(random() % 16);
        for (uint32_t& x : row) {
            const uint32_t i = uint32_t(&x - row);
            const uint32_t r = uint32_t(random());
            x = kind == 0 ? r % 300 : kind == 1 ? bits(near(8)) : kind == 2 ? bits(near(9000)) : kind == 3 ? edges[r % (sizeof edges / 4)] : kind == 4 ? bits(near(100000)) : kind == 5 ? r : kind == 6 ? r % 17 :
                bits((from + 0.5f + step * float((i >> 2 & 3) * 2 + (i & 1) + (step < 0.3f ? (i >> 4) * 2 + (i >> 1 & 1) : 0))) / size);
        }
    }
    // LANES of the slots, where NaNs are alike if they are FLOATS
    bool same(const Lab& o, bool floats, uint32_t lanes = ~0u) const {
        for (uint32_t s = 0; s < kSlots; s++) {
            for (uint32_t i = 0; i < cpu::kLanes; i++) {
                float f, g;
                memcpy(&f, &slots[s][i], 4), memcpy(&g, &o.slots[s][i], 4);
                if ((lanes >> i & 1) != 0 && slots[s][i] != o.slots[s][i] && !(floats && std::isnan(f) && std::isnan(g))) return false;
            }
        }
        return memcmp(outputs, o.outputs, sizeof outputs) == 0 && memcmp(scratch, o.scratch, sizeof scratch) == 0 && memcmp(shared, o.shared, sizeof shared) == 0 &&
               memcmp(buffers, o.buffers, sizeof buffers) == 0 && texels == o.texels && b.killed == o.b.killed && b.covered == o.b.covered && b.turns == o.b.turns;
    }
};
// a program written at random, of what a batch may run
struct Writer {
    std::mt19937& random;
    std::vector<uint32_t> w = std::vector<uint32_t>(cpu::kHeaderWords);
    uint32_t loops = 0;
    bool elsewhere = false;   // not in a fragment stage: none of what only one has; and a kernel leaves nothing
    bool kernel = false;
    bool plain = false;    // words alone, where words begin: what is timed
    explicit Writer(std::mt19937& r) : random(r) {}
    uint32_t op(uint32_t o, const std::vector<uint32_t>& v) {
        const uint32_t at = uint32_t(w.size());
        w.push_back(o | uint32_t(v.size() + 1) << 16);
        w.insert(w.end(), v.begin(), v.end());
        return at;
    }
    // any but those of the way through
    uint32_t any(uint32_t o) {
        using namespace cpu;
        std::vector<uint32_t> v;
        const char* s = opSignature(o);
        for (uint32_t i = 0; s[i] != 0; i++) v.push_back(s[i] == 'i' ? uint32_t(random()) : (s[i] == 'o' || s[i] == 'e') && random() % 3 == 0 ? kNoSlot : uint32_t(random() % 12));
        auto width = [&] { return plain ? 4 : 1u << random() % 3; };
        // (most of them where a word begins, as a compiler has them)
        auto past = [&] { return (random() % 8 ? uint32_t(random() % 40) : uint32_t(0) - uint32_t(random() % 40)) & (plain || random() % 8 ? ~3u : ~0u); };
        switch (o) {
        case kLoadUboConst: v[1] = random() % 3, v[2] = random() % 280, v[3] = width(); break;
        case kLoadUbo: case kLoadSsbo: v[1] = random() % 3, v[3] = past(), v[4] = width(); break;
        case kStoreSsbo: v[0] = random() % 3, v[2] = past(), v[3] = width(); break;
        case kLoadShared: case kLoadScratch: case kLoadConstData: v[2] = past(), v[3] = width(); break;
        case kStoreShared: case kStoreScratch: v[1] = past(), v[2] = width(); break;
        case kSsboSize: v[1] = random() % 3; break;
        case kSsboAtomic: v[1] = random() % (kAtomicFmax + 1), v[2] = random() % 3, v[4] = past(); break;
        case kSharedAtomic: v[1] = random() % (kAtomicFmax + 1), v[3] = past(); break;
        case kSystem: v[1] = random() % kSystemCount; break;
        case kAttribute: v[1] = random() % (31 * 4); break;
        case kVarying: case kVaryingAt: v[1] = random() % (4 * kMaxVaryings), v[2] = random() % 3; break;
        case kOutput: v[0] = random() % kMaxOutputs; break;
        case kTarget: v[1] = random() % 8, v[2] = random() % 4; break;
        case kQuadSwap: v[2] = 1 + random() % 3; break;
        case kReduce: v[2] = random() % 3, v[3] = random() % (kRedXor + 1), v[4] = random() % 40; break;
        // (one past those there are is one that is not bound)
        case kTex: case kTexLod: {
            uint32_t* a = &v[o == kTex ? 4 : 2];
            const uint32_t dim = 1 + random() % 5, op = random() % 7;
            a[0] = random() % (Lab::kViews + 1), a[1] = random() % Lab::kViews;
            a[2] = (plain ? uint32_t(kTexSample) : op) | (plain ? uint32_t(kTexDim2D) : dim) << kTexDimShift | (random() % 4 == 0 && !plain ? kTexShadow : 0) | random() % 4 << kTexComponentShift;
            for (uint32_t k = 3; k < 6; k++) a[k] = random() % 12;
            for (uint32_t k = 6; o == kTex && k < 19; k++) a[k] = plain || random() % 2 ? kNoSlot : random() % 12;
            break;
        }
        case kImageLoad: v[4] = random() % (Lab::kViews + 1), v[5] = random() % 12; break;
        case kImageStore: v[0] = random() % (Lab::kViews + 1), v[1] = random() % 12; break;
        case kTexSize: case kImageSize: v[3] = random() % (Lab::kViews + 1); break;
        case kTexLevels: case kTexSamples: v[1] = random() % (Lab::kViews + 1); break;
        default: break;
        }
        return op(o, v);
    }
    static bool way(uint32_t o) { return o >= cpu::kIf && o <= cpu::kEnd; }
    static bool samples(uint32_t o) { return o == cpu::kTex || o == cpu::kTexLod || o == cpu::kImageLoad || o == cpu::kImageStore; }
    // whether its answer is a float worked out, whose NaN may be another
    static bool makesFloats(uint32_t o) {
        using namespace cpu;
        return (o >= kFadd && o <= kFcos) || o == kF2h || o == kH2f || o == kVarying || o == kVaryingAt || o == kDdx || o == kDdy;
    }
    // a run of them with branches and loops in it; the jumps out of it to its end, which comes next, go into OUT
    void block(uint32_t deep, bool looped, std::vector<uint32_t>* out) {
        using namespace cpu;
        for (uint32_t n = 1 + random() % 6; n != 0; n--) {
            const uint32_t what = random() % 12;
            const uint32_t slot = random() % 12;
            if (what < 2 && deep != 0) {
                std::vector<uint32_t> ends = {op(kIf, {slot, 0}) + 2};
                block(deep - 1, looped, &ends);
                if (random() % 2) {
                    const uint32_t at = op(kElse, {0});
                    for (uint32_t e : ends) w[e] = at;
                    ends = {at + 1};
                    block(deep - 1, looped, &ends);
                }
                const uint32_t at = op(kEndIf, {0});
                for (uint32_t e : ends) w[e] = at;
                w[at + 1] = at;
                if (out != nullptr && random() % 2) out->push_back(at + 1);
            } else if (what == 2 && deep != 0 && loops < 3) {
                // at most so many turns, counted in a slot of its own
                const uint32_t count = 12 + loops++;
                op(kConst, {count, 0});
                const uint32_t body = op(kLoop, {}) + 1;
                op(kIaddI, {count, count, 1}), op(kConst, {15, 1 + uint32_t(random() % 5)}), op(kUge, {15, count, 15});
                const uint32_t stop = op(kIf, {15, 0});
                op(kBreak, {});
                const uint32_t met = op(kEndIf, {0});
                w[stop + 2] = met, w[met + 1] = met;
                std::vector<uint32_t> ends;
                block(deep - 1, true, &ends);
                const uint32_t at = op(kEndLoop, {body});
                for (uint32_t e : ends) w[e] = at;
                loops--;
            } else if (what == 3 && looped) {
                op(random() % 2 ? kBreak : kContinue, {});
            } else if (what == 4 && random() % 4 == 0) {
                if (!elsewhere && random() % 4) op(kKillIf, {slot});
                else if (!elsewhere || kernel) op(elsewhere || random() % 3 ? kBarrier : kKill, {});
            } else {
                uint32_t o;
                do o = random() % kOpCount;
                while (way(o) || samples(o) || makesFloats(o) || o == kReduce || o == kSsboAtomic || o == kSharedAtomic ||
                      (elsewhere && (o == kTarget || o == kDdx || o == kDdy || o == (kernel ? kOutput : kBarrier))) || (kernel && o == kAttribute) || (!kernel && elsewhere && (o == kLoadShared || o == kStoreShared)));
                any(o);
            }
        }
    }
    void done(uint32_t mainAt) {
        using namespace cpu;
        op(kEnd, {});
        ProgramHeader h{};
        h.magic = kMagic, h.version = kVersion, h.slots = Lab::kSlots, h.scratchBytes = Lab::kScratch, h.mainAt = mainAt;
        h.constantAt = uint32_t(w.size()), h.constantBytes = 50;
        for (uint32_t i = 0; i < 13; i++) w.push_back(uint32_t(random()));
        h.words = uint32_t(w.size());
        memcpy(w.data(), &h, sizeof h);
    }
};

TEST(rust_paints_a_tile_as_cpp_does) {
    using namespace cpu;
    using tile::Draw;
    std::mt19937 random(31);
    auto real = [&](float low, float high) { return low + (high - low) * float(random() % 65536) / 65536.0f; };
    static const struct { PixelFormat format; uint32_t bpp; } kinds[] = {{PixelFormat::kRGBA8Unorm, 4}, {PixelFormat::kBGRA8Unorm, 4}, {PixelFormat::kRGBA16Float, 8}, {PixelFormat::kBGRA8UnormSrgb, 4}, {PixelFormat::kR8Unorm, 1}};
    constexpr uint32_t kStride = 8, kSide = 160;
    struct Shape {
        std::vector<float> position = std::vector<float>(4 * 6), varyings = std::vector<float>(kStride * 6), sizes = std::vector<float>(6);
        std::vector<setup::Tri> tris;
    };
    const auto env = std::make_unique<Environment>();
    alignas(64) static uint32_t slots[Lab::kSlots][kLanes];
    alignas(64) static uint8_t scratch[Lab::kScratch * kLanes];
    uint32_t wrong = 0, counted = 0, washed = 0, hidden = 0, changed = 0, past = 0;
    for (uint32_t round = 0; round < 2000; round++) {
        tile::Pass pass;
        pass.width = kSide - random() % 40, pass.height = kSide - random() % 40, pass.samples = 1u << (random() % 3 ? 0 : 1 + random() % 2), pass.shortWays = random() % 4 != 0;
        std::vector<uint8_t> memory[2][10];
        tile::Pass passes[2] = {pass, pass};
        const uint32_t colours = 1 + random() % 3, planes = random() % 4;
        for (uint32_t k = 0; k < 10; k++) {
            if (k < 8 ? k >= colours : (planes >> (k - 8) & 1) == 0) continue;
            const auto kind = k == 8 ? kinds[0] : k == 9 ? kinds[4] : kinds[random() % 5];
            target::Target t{};
            t.format = kind.format, t.bpp = kind.bpp, t.width = pass.width, t.height = pass.height, t.bytes = bytesOf(t.format), t.range = rangeOf(t.format);
            t.pitch = uint64_t(t.width) * pass.samples * t.bpp + random() % 9;
            std::vector<uint8_t>& bytes = memory[0][k];
            bytes.resize(t.pitch * t.height);
            for (size_t i = 0; i < bytes.size(); i++) bytes[i] = uint8_t(random());
            for (size_t i = 0; k == 8 && i + 4 <= bytes.size(); i += 4) {
                const float f = float(random() % 5) / 4;
                memcpy(&bytes[i], &f, 4);
            }
            memory[1][k] = bytes;
            for (uint32_t w = 0; w < 2; w++) t.data = memory[w][k].data(), (k == 8 ? passes[w].depth : k == 9 ? passes[w].stencil : passes[w].color[k]) = t;
        }
        // (half of them end in a layer that hides what is under it, or would but for a gap between its two halves)
        const uint32_t count = 1 + random() % 6;
        const bool covered = random() % 2, gap = random() % 3 == 0;
        std::vector<Shape> shapes(count);
        std::vector<std::vector<uint32_t>> programs(count), reads(count);
        std::vector<Draw> draws[2] = {std::vector<Draw>(count), std::vector<Draw>(count)};
        std::vector<uint64_t> counters[2] = {std::vector<uint64_t>(count), std::vector<uint64_t>(count)};
        std::vector<tile::Item> list[2];
        for (uint32_t n = 0; n < count; n++) {
            // a layer over all of it, triangles of any size, or a point; of one colour or not, level or in perspective
            Shape& shape = shapes[n];
            const bool last = covered && n + 1 == count;
            const uint32_t kind = last ? 0 : random() % 4;
            const bool one = random() % 3 == 0, level = random() % 2;
            for (uint32_t v = 0; v < 6; v++) {
                static const float corners[6][2] = {{-1, 1}, {-1, -1}, {1, 1}, {1, -1}, {1, 1}, {-1, -1}};
                const float w = level ? 1.0f : real(0.4f, 3), far = kind == 1 ? 3.0f : 1.0f;
                shape.position[4 * v] = (kind == 0 ? corners[v][0] : real(-far, far)) * w, shape.position[4 * v + 1] = (kind == 0 ? corners[v][1] : real(-far, far)) * w;
                if (gap && last && v >= 3) shape.position[4 * v] += 4.0f / float(pass.width) * w;
                shape.position[4 * v + 2] = float(random() % 5) / 4 * w, shape.position[4 * v + 3] = w, shape.sizes[v] = real(1, 90);
                for (uint32_t c = 0; c < kStride; c++) shape.varyings[kStride * v + c] = one && v != 0 ? shape.varyings[c] : real(0, 1.1f);
            }
            static const uint32_t order[6] = {0, 1, 2, 3, 4, 5};
            setup::Draw in{};
            in.position = shape.position.data(), in.varyings = shape.varyings.data(), in.sizes = shape.sizes.data(), in.vertices = 6, in.primitives = order;
            in.sides = kind == 3 ? 1 : 3, in.each = 6 / in.sides, in.perInstance = 6, in.stride = kStride;
            in.centre[0] = in.half[0] = float(pass.width) / 2, in.centre[1] = in.half[1] = float(pass.height) / 2, in.range = 1;
            in.guard[0] = setup::kGuard / in.half[0], in.guard[1] = setup::kGuard / in.half[1];
            in.seen[2] = int32_t(pass.width), in.seen[3] = int32_t(pass.height);
            shape.tris.resize(in.each * setup::kMostTris + setup::kMostTris);
            std::vector<float> made(256 * kStride);
            setup::Room room{shape.tris.data(), nullptr, uint32_t(shape.tris.size()), 0, 0, 0};
            for (uint32_t at = 0; at < in.each;) {
                const uint32_t next = setup::run(in, at, in.each, &room);
                at = next == at ? at + 1 : next;   // (nothing here is far enough out to be cut)
            }
            shape.tris.resize(room.trisCount);
            // a stage that passes varyings on, and reads and leaves more of all else there is now and then
            Writer p(random);
            const uint32_t mainAt = p.op(kEnd, {}) + 1;
            Draw d{};
            const bool plain = last || random() % 2;
            const uint32_t how = random() % 8 == 0 ? kFlat : random() % 4 == 0 ? kLinear : kPerspective;
            for (uint32_t c = 0; c < 4; c++) {
                const uint32_t which = random() % kStride;
                p.op(kVarying, {c, which, how});
                reads[n].push_back(which);
            }
            if (!plain && random() % 2) {
                const uint32_t which = random() % 3 == 0 ? uint32_t(kSysFragZ) : kSysFragX + random() % (kSysBaryZ - kSysFragX + 1);
                d.systems |= uint64_t(1) << which;
                if (random() % 2) d.is |= Draw::kPastRange, past += which == kSysFragZ;
                p.op(kSystem, {random() % 4, which});
            }
            if (!plain && random() % 4 == 0) d.is |= Draw::kMoves, p.op(kVaryingAt, {random() % 4, random() % kStride, kPerspective, 0, 1});
            const bool fetches = !plain && random() % 3 == 0;
            if (fetches) d.is |= Draw::kFetches, p.op(kTarget, {random() % 4, random() % 8, random() % 4});
            const bool kills = !plain && random() % (fetches ? 2 : 4) == 0;
            if (kills) p.op(kConst, {5, 0x3f000000}), p.op(kUge, {6, random() % 4, 5}), p.op(kKillIf, {6});
            for (uint32_t k = 0; k < colours; k++) for (uint32_t c = 0; c < 4; c++) p.op(kOutput, {kOutColors + 4 * k + c, (c + k) % 4});
            if (!plain && random() % 4 == 0) {
                d.is |= Draw::kDual;
                for (uint32_t c = 0; c < 4; c++) p.op(kOutput, {kOutDualSource + c, 3 - c});
            }
            if (!plain && random() % 4 == 0) d.is |= Draw::kWritesDepth, p.op(kOutput, {kOutDepth, random() % 4});
            if (!plain && random() % 4 == 0) d.is |= Draw::kWritesMask, p.op(kOutput, {kOutSampleMask, random() % 4});
            p.done(mainAt);
            programs[n] = p.w;
            std::string why;
            CHECK(verify(p.w.data(), p.w.size(), &why));
            std::sort(reads[n].begin(), reads[n].end()), reads[n].erase(std::unique(reads[n].begin(), reads[n].end()), reads[n].end());
            d.words = programs[n].data(), d.env = env.get(), d.varyings = reads[n].data(), d.varyingCount = reads[n].size();
            for (uint32_t k = 0; k < colours; k++) {
                blend::How& h = d.blend[k];
                h.is = random() % 2, h.channels = random() % 4 ? 15 : random() % 16, h.range = uint32_t(passes[0].color[k].range);
                h.rgbOp = random() % 5, h.alphaOp = random() % 5, h.srcRgb = random() % 19, h.dstRgb = random() % 19, h.srcAlpha = random() % 19, h.dstAlpha = random() % 19;
                if (random() % 2) h.rgbOp = h.alphaOp = 0, h.srcRgb = h.srcAlpha = 1, h.dstRgb = h.dstAlpha = 5;
                if (last) h.is = 0, h.channels = 15;
                if ((last || random() % 8) && h.channels != 0) d.lands |= 1u << k;
            }
            if (!last && random() % 2) d.tests.is = random() % 4 & planes;
            d.tests.compare = random() % 8;
            for (depth::Face& f : d.tests.faces) {
                f = {uint32_t(random() % 8), {uint32_t(random() % 8), uint32_t(random() % 8), uint32_t(random() % 8)}, uint32_t(random() % 256), uint32_t(random() % 256), uint32_t(random() % 256)};
            }
            if (d.tests.is != 0) d.is |= (random() % 2 ? Draw::kKeepsDepth : 0u) | (random() % 2 ? Draw::kEarly : 0u);
            d.low = 0.1f, d.high = 0.9f;
            if (!last && random() % 4 == 0 && pass.samples > 1) d.is |= random() % 2 ? Draw::kPerSample : Draw::kToCoverage;
            if (!last && random() % 8 == 0) d.toOne = random() % 8 & ((1u << colours) - 1);
            const bool counts = !last && random() % (fetches ? 2 : 4) == 0;
            // (render.cpp's lookOf)
            if (d.tests.is == 0 && !counts && (d.is & Draw::kWritesDepth) == 0) d.is |= Draw::kOnlyColours;
            if ((d.is & Draw::kOnlyColours) && !kills && (d.is & (Draw::kWritesMask | Draw::kToCoverage | Draw::kFetches | Draw::kDual)) == 0) {
                for (uint32_t k = 0; k < colours; k++) d.hides |= (d.lands >> k & 1) != 0 && !d.blend[k].on() && d.blend[k].channels == 15 ? 1u << k : 0;
            }
            bool washes = pass.shortWays && plain && pass.samples == 1 && d.tests.is == 0 && !counts && d.toOne == 0;
            for (uint32_t k = 0; k < colours && washes; k++) washes = (d.lands >> k & 1) == 0 || target::washes(passes[0].color[k], d.blend[k]);
            if (washes) d.is |= Draw::kWashes;
            washed += washes && one, hidden += d.hides != 0 && kind == 0 && n != 0;
            for (uint32_t w = 0; w < 2; w++) {
                draws[w][n] = d;
                if (counts) draws[w][n].counter = &counters[w][n];
            }
        }
        const uint32_t tx = random() % 3, ty = random() % 3;
        const int32_t x = int32_t(64 * tx), y = int32_t(64 * ty);
        if (uint32_t(x) >= pass.width || uint32_t(y) >= pass.height) continue;
        for (uint32_t w = 0; w < 2; w++) {
            for (uint32_t n = 0; n < count; n++) {
                for (const setup::Tri& t : shapes[n].tris) {
                    if (t.x0 < x + 64 && t.x1 > x && t.y0 < y + 64 && t.y1 > y) list[w].push_back({&draws[w][n], &t});
                }
            }
        }
        const std::vector<uint8_t> before = memory[0][0];
        const tile::Room room{slots[0], scratch};
        memset(slots, 0, sizeof slots);
        tile::paintCpp(passes[0], tx, ty, list[0].data(), list[0].size(), room);
        memset(slots, 0, sizeof slots);
        tile::paintRust(passes[1], tx, ty, list[1].data(), list[1].size(), room);
        bool same = counters[0] == counters[1];
        for (uint32_t k = 0; k < 10; k++) same = same && memory[0][k] == memory[1][k];
        wrong += !same, changed += memory[0][0] != before;
        for (uint64_t c : counters[0]) counted += c != 0;
    }
    CHECK_EQ(wrong, 0u);
    CHECK(changed > 1000 && counted > 150 && washed > 150 && hidden > 60 && past > 150);
}

// what a program's instructions are, by a look at each
static void eachOp(const std::vector<uint32_t>& words, const std::function<void(uint32_t, const uint32_t*)>& look) {
    const cpu::ProgramHeader& h = cpu::headerOf(words.data());
    for (uint32_t at = cpu::kHeaderWords; at < h.constantAt; at += words[at] >> 16) look(words[at] & 0xffff, &words[at + 1]);
}

TEST(rust_shades_vertices_as_cpp_does) {
    using namespace cpu;
    using Clock = std::chrono::steady_clock;
    std::mt19937 random(37);
    const auto rows = std::make_unique<vertices::Rows[]>(2);
    uint32_t wrong = 0, named = 0, stepped = 0;
    uint64_t shaded = 0;
    double took[2] = {};
    for (uint32_t round = 0; round < 6000; round++) {
        // a stage that hands its attributes on, and does anything besides
        Writer p(random);
        p.elsewhere = true;
        if (random() % 2) p.any(kIadd);
        const uint32_t mainAt = p.op(kEnd, {}) + 1;
        std::vector<attributes::Attribute> fetches(random() % 5);
        std::vector<uint8_t> buffer(16 + random() % 4000);
        for (uint8_t& b : buffer) b = uint8_t(random());
        for (attributes::Attribute& f : fetches) {
            static const VertexFormat formats[] = {VertexFormat::kFloat, VertexFormat::kFloat2, VertexFormat::kFloat3, VertexFormat::kFloat4, VertexFormat::kUChar4Normalized, VertexFormat::kShort2, VertexFormat::kUInt};
            f = {};
            CHECK(attributes::describe(formats[random() % 7], &f));
            f.from = BufferView{buffer.data(), buffer.size()}, f.stride = random() % 40, f.offset = random() % 20, f.location = random() % 31;
            f.perInstance = random() % 3 == 0, f.rate = 1 + random() % 3, stepped += f.perInstance;
            for (uint32_t c = 0; c < 4; c++) p.op(kAttribute, {random() % 12, 4 * f.location + c});
        }
        for (uint32_t which : {kSysVertexId, kSysInstanceId, kSysBaseVertex, kSysBaseInstance}) if (random() % 2) p.op(kSystem, {random() % 12, which});
        if (random() % 2) p.block(2, false, nullptr);
        for (uint32_t n = random() % 24; n != 0; n--) p.op(kOutput, {random() % 4 ? kOutVaryings + random() % 12 : random() % 4 == 0 ? uint32_t(kOutPointSize) : random() % 2 ? kOutPosition + random() % 4 : kOutClip + random() % 8, random() % 12});
        p.done(mainAt);
        std::string why;
        CHECK(verify(p.w.data(), p.w.size(), &why) && (runsAs(p.w.data()) & kRunsAsVertex) != 0);
        const uint32_t each = 1 + random() % (random() % 3 ? 90 : 7), instances = 1 + random() % (random() % 2 ? 40 : 2), stride = random() % 13;
        std::vector<uint32_t> names(each);
        for (uint32_t& n : names) n = random() % 8 ? random() % 200 : uint32_t(random());
        vertices::Draw d{};
        d.words = p.w.data(), d.fetches = fetches.data(), d.fetchCount = fetches.size(), d.named = random() % 2 ? names.data() : nullptr;
        d.total = uint64_t(each) * instances, d.perInstance = each, d.stride = stride;
        d.firstVertex = random() % 100, d.baseVertex = random() % 4 ? random() % 50 : uint32_t(-3), d.baseInstance = random() % 5;
        named += d.named != nullptr, shaded += d.total;
        const uint32_t seed = uint32_t(random()), channels[4] = {4, 1, 8, stride}, leaves = random() % 16;
        std::vector<float> left[2][4];
        Lab labs[2] = {Lab(seed), Lab(seed)};
        for (uint32_t w = 0; w < 2; w++) {
            for (uint32_t k = 0; k < 4; k++) left[w][k].assign(d.total * channels[k] + 1, -7.0f);
            auto at = [&](uint32_t k) { return leaves >> k & 1 ? left[w][k].data() : nullptr; };
            d.env = labs[w].env.get(), d.position = at(0), d.sizes = at(1), d.distances = at(2), d.varyings = at(3);
            // (in runs, as workers take them)
            const auto t0 = Clock::now();
            for (uint64_t from = 0; from < d.total; from += 4 * kLanes) {
                (w ? vertices::shadeRust : vertices::shadeCpp)(d, from, std::min(d.total, from + 4 * kLanes), {labs[w].slots[0], labs[w].scratch, &rows[w], from == 0});
            }
            took[w] += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        }
        bool same = labs[0].same(labs[1], false);
        for (uint32_t k = 0; k < 4; k++) same = same && memcmp(left[0][k].data(), left[1][k].data(), left[0][k].size() * 4) == 0;
        wrong += !same;
    }
    CHECK_EQ(wrong, 0u);
    CHECK(named > 2000 && stepped > 2000);
    if (getenv("ARCTURUS_ENGINE_BENCH") != nullptr) printf("  %llu vertices: %.1f ms by C++, %.1f by Rust\n", (unsigned long long)shaded, took[0], took[1]);
}

TEST(rust_runs_groups_as_cpp_does) {
    using namespace cpu;
    using Clock = std::chrono::steady_clock;
    std::mt19937 random(41);
    constexpr uint32_t kTogether = 6;
    struct Memory {
        alignas(64) uint32_t slots[kTogether * Lab::kSlots][kLanes], systems[kTogether][kSystemCount][kLanes];
        alignas(64) uint8_t scratch[kTogether * Lab::kScratch * kLanes], shared[256];
        Batch batches[kTogether];
    };
    const auto memory = std::make_unique<Memory[]>(2);
    uint32_t wrong = 0, packed = 0, turned = 0, sharing = 0;
    double took[2] = {};
    for (uint32_t round = 0; round < 6000; round++) {
        // a kernel that says which thread it is, in a buffer and to its group, and does anything besides
        Writer p(random);
        p.elsewhere = p.kernel = true;
        if (random() % 2) p.any(kIadd);
        const uint32_t mainAt = p.op(kEnd, {}) + 1;
        const bool shares = random() % 2;
        auto some = [&] {
            for (uint32_t n = 1 + random() % 4; n != 0; n--) p.op(kSystem, {random() % 12, kSysLocalX + random() % (kSysLanes - kSysLocalX + 1)});
            p.op(kSystem, {13, kSysLocalIndex}), p.op(kSystem, {14, kSysGroupX});
            p.op(kIadd, {13, 13, 14}), p.op(kIadd, {13, 13, 13}), p.op(kIadd, {13, 13, 13});
            if (random() % 2) p.op(kStoreSsbo, {random() % 2, 13, 0, 4, random() % 12});
            if (random() % 2) p.op(kSsboAtomic, {random() % 12, uint32_t(random() % 2 ? kAtomicAdd : kAtomicXor), random() % 2, 13, 0, random() % 12, kNoSlot});
            if (shares) p.op(kStoreShared, {13, 0, 4, random() % 12}), p.op(kLoadShared, {random() % 12, 13, random() % 16 * 4, 4});
        };
        some();
        if (random() % 2) p.block(2, false, nullptr);
        if (random() % 2) p.op(kBarrier, {}), some();
        some();
        p.done(mainAt);
        groups::Dispatch d{};
        ProgramHeader h = headerOf(p.w.data());
        eachOp(p.w, [&](uint32_t op, const uint32_t* a) {
            if (op == kBarrier) h.flags |= kHasBarrier;
            if (op == kSystem) d.systems |= uint64_t(1) << a[1];
        });
        memcpy(p.w.data(), &h, sizeof h);
        std::string why;
        CHECK(verify(p.w.data(), p.w.size(), &why) && (runsAs(p.w.data()) & kRunsAsKernel) != 0);
        d.words = p.w.data(), d.sharedBytes = shares ? 4 * (1 + random() % 64) : 0, d.crosses = random() % 4 == 0;
        const uint32_t most = random() % 3 ? 7 : 3;
        for (uint32_t a = 0; a < 3; a++) d.groups[a] = 1 + random() % 4, d.local[a] = 1 + random() % (a == 2 ? 3 : most);
        const groups::Plan plan = groups::planOf(d);
        CHECK(plan.together <= kTogether);
        packed += plan.packed, turned += plan.together > 1, sharing += shares;
        const uint32_t seed = uint32_t(random());
        Lab labs[2] = {Lab(seed), Lab(seed)};
        for (uint32_t w = 0; w < 2; w++) {
            Memory& m = memory[w];
            memset(m.slots, 0, sizeof m.slots), memset(m.scratch, 0, sizeof m.scratch), memset(m.shared, 0x5a, sizeof m.shared);
            d.env = labs[w].env.get();
            const auto t0 = Clock::now();
            for (uint64_t from = 0; from < plan.work; from += plan.share) {
                (w ? groups::runRust : groups::runCpp)(d, plan, from, std::min(plan.work, from + plan.share), {m.slots[0], m.systems, m.scratch, m.shared, m.batches, from == 0});
            }
            took[w] += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        }
        wrong += !labs[0].same(labs[1], false) || memcmp(memory[0].slots, memory[1].slots, sizeof memory[0].slots) != 0 ||
                 memcmp(memory[0].scratch, memory[1].scratch, sizeof memory[0].scratch) != 0 || memcmp(memory[0].shared, memory[1].shared, sizeof memory[0].shared) != 0;
    }
    CHECK_EQ(wrong, 0u);
    CHECK(packed > 300 && turned > 500 && sharing > 2000);
    if (getenv("ARCTURUS_ENGINE_BENCH") != nullptr) printf("  %u in packs, %u in turns: %.1f ms by C++, %.1f by Rust\n", packed, turned, took[0], took[1]);
}

TEST(rust_does_each_instruction_as_cpp_does) {
    using Clock = std::chrono::steady_clock;
    const bool bench = getenv("ARCTURUS_ENGINE_BENCH") != nullptr;
    std::mt19937 random(24);
    for (uint32_t o = 0; o < cpu::kOpCount; o++) {
        if (Writer::way(o)) continue;
        const uint32_t rounds = Writer::samples(o) ? 6000 : 300;
        uint32_t wrong = 0;
        double took[2] = {};
        for (uint32_t round = 0; round < rounds; round++) {
            Writer p(random);
            const uint32_t mainAt = p.op(cpu::kEnd, {}) + 1;
            p.plain = bench || (Writer::samples(o) && round % 2 != 0);   // (as a layer reads its picture)
            p.any(o);
            p.done(mainAt);
            std::string why;
            CHECK(cpu::verify(p.w.data(), p.w.size(), &why));
            const uint32_t seed = uint32_t(random());
            const auto a = std::make_unique<Lab>(seed), b = std::make_unique<Lab>(seed);
            for (Lab* l : {a.get(), b.get()}) l->b.words = p.w.data(), cpu::start(l->b);
            CHECK(!cpu::runCpp(a->b));
            CHECK(!cpu::runRust(b->b));
            // (what a texture answers in a lane that did not ask is nobody's)
            wrong += !a->same(*b, true, Writer::samples(o) ? a->b.active : ~0u);
            // (timed at places that are there, as a program's are)
            if (o >= cpu::kLoadUboConst && o <= cpu::kSharedAtomic) {
                for (auto& row : a->slots) for (uint32_t& x : row) x = 4 * (x % (o == cpu::kLoadScratch || o == cpu::kStoreScratch ? 16 : 60));
                for (uint32_t k = 0; k < 4; k++) (k < 2 ? a->env->ubos : a->env->ssbos)[k & 1].data = a->buffers[k];
                a->b.active = ~0u, a->b.covered = ~0u;
            }
            for (uint32_t k = 0; bench && k < 2; k++) {
                const auto t = Clock::now();
                for (uint32_t n = 0; n < 100; n++) cpu::start(a->b), k ? cpu::runRust(a->b) : cpu::runCpp(a->b);
                took[k] += std::chrono::duration<double, std::nano>(Clock::now() - t).count() / 100 / rounds;
            }
        }
        if (wrong != 0) printf("  %s: %u of %u differ\n", cpu::opName(o), wrong, rounds);
        CHECK_EQ(wrong, 0u);
        if (bench) printf("  %-16s %5.1f ns by C++, %5.1f by Rust%s\n", cpu::opName(o), took[0], took[1], took[1] > 1.2 * took[0] + 1 ? "  *" : "");
    }
}

TEST(rust_runs_programs_as_cpp_does) {
    std::mt19937 random(25);
    uint32_t wrong = 0, waited = 0, turned = 0, killed = 0;
    for (uint32_t round = 0; round < 20000; round++) {
        Writer p(random);
        const uint32_t mainAt = p.op(cpu::kEnd, {}) + 1;
        p.block(4, false, nullptr);
        p.done(mainAt);
        std::string why;
        if (!cpu::verify(p.w.data(), p.w.size(), &why)) printf("  %s\n", why.c_str());
        CHECK(why.empty());
        const uint32_t seed = uint32_t(random());
        const auto a = std::make_unique<Lab>(seed), b = std::make_unique<Lab>(seed);
        for (Lab* l : {a.get(), b.get()}) l->b.words = p.w.data(), cpu::start(l->b);
        for (;;) {
            const bool m = cpu::runCpp(a->b), n = cpu::runRust(b->b);
            if (m != n || !a->same(*b, false) || (m && (a->b.pc != b->b.pc || a->b.mask != b->b.mask || a->b.depth != b->b.depth))) {
                wrong++;
                break;
            }
            if (!m) break;
            waited++;
        }
        turned += a->b.turns != 0, killed += a->b.killed != 0;
    }
    CHECK_EQ(wrong, 0u);
    CHECK(waited > 1000 && turned > 1000 && killed > 1000);
}

TEST(rust_names_a_submissions_buffers_as_cpp_does) {
    std::mt19937 random(5);
    for (size_t count : {0, 1, 2, 7, 8, 9, 60, 127, 128, 129, 500, 2000}) {
        double cpp = 0, rust = 0;
        for (int round = 0; round < 200; round++) {
            std::vector<MsmSubmitBo> given(count);
            // (handles one after another as the kernel gives them, or far apart; most buffers named two or three times)
            const uint32_t step = round % 3 == 0 ? 1 : round % 3 == 1 ? 256 : 0x9e3779b1u;
            for (MsmSubmitBo& b : given) {
                const uint32_t handle = uint32_t(random() % (count / 2 + 1)) * step;
                b = MsmSubmitBo{1 + random() % 2, handle, uint64_t(handle) << 14};
            }
            std::vector<MsmSubmitBo> a = given, b = given;
            const auto t0 = std::chrono::steady_clock::now();
            gpu_lists::mergeCpp(a);
            const auto t1 = std::chrono::steady_clock::now();
            gpu_lists::mergeRust(b);
            const auto t2 = std::chrono::steady_clock::now();
            cpp += std::chrono::duration<double, std::micro>(t1 - t0).count() / 200;
            rust += std::chrono::duration<double, std::micro>(t2 - t1).count() / 200;
            CHECK(a.size() == b.size() && (a.empty() || memcmp(a.data(), b.data(), a.size() * sizeof(a[0])) == 0));
        }
        if (getenv("ARCTURUS_ENGINE_BENCH") != nullptr) printf("  %zu uses: %.2f us by C++, %.2f us by Rust\n", count, cpp, rust);
    }
}

#endif

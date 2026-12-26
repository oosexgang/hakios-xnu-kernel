// The C++ interfaces of the parts that are in Rust (rust/): the vectors and strings the rest of the engine takes, made of
// what core_rs.hpp's calls give. Empty in a build without RUST=1.
//
// SPDX-License-Identifier: MIT
#include "core/core_rs.hpp"

#ifdef ARCTURUS_ENGINE_RUST

#include <cstdlib>

#include "adreno/a6xx.hpp"
#include "core/compute.hpp"
#include "core/gpu.hpp"
#include "core/metallib.hpp"
#include "adreno/pm4.hpp"
#include "adreno/gmem_tiles.hpp"
#include "core/gpu_lists.hpp"
#include "core/layout.hpp"
#include "compiler/link.hpp"
#include "adreno/descriptors.hpp"
#include "adreno/dispatch_packets.hpp"
#include "adreno/draw_buffers.hpp"
#include "adreno/stage_state.hpp"
#include "core/dispatch_state.hpp"
#include "core/clears.hpp"
#include "core/copy_state.hpp"
#include "core/draw_state.hpp"
#include "core/pass_state.hpp"
#include "core/region.hpp"
#include "core/texture_state.hpp"
#include "core/tile_choice.hpp"
#include "adreno/draw_packets.hpp"
#include "adreno/pass_packets.hpp"
#include "adreno/draw_groups.hpp"
#include "adreno/registers.hpp"
#include "adreno/tile_packets.hpp"
#include "core/pvrtc.hpp"
#include "core/rows.hpp"
#include "cpu/blend.hpp"
#include "cpu/cover.hpp"
#include "cpu/cpu.hpp"
#include "cpu/depth.hpp"
#include "cpu/assemble.hpp"
#include "cpu/attributes.hpp"
#include "cpu/blit.hpp"
#include "cpu/pixels.hpp"
#include "cpu/target.hpp"
#include "cpu/tile.hpp"
#include "cpu/groups.hpp"
#include "cpu/vertices.hpp"
#include "cpu/setup.hpp"

namespace arcturus::engine {

bool MetalLibrary::parseRust(const uint8_t* data, size_t size) {
    functions_.clear();
    why_.clear();
    size_t slice = 0, sliceSize = 0;
    arcturus_rs_library library;
    int32_t r = arcturus_rs_metallib_open(data, size, &slice, &sliceSize, &library);
    if (r != 0) return refuse(arcturus_rs_metallib_why(r));
    data_ = data + slice;
    size_ = sliceSize;
    version_[0] = library.version[0];
    version_[1] = library.version[1];
    arcturus_rs_function f;
    while ((r = arcturus_rs_metallib_next(data_, size_, &library, &f)) == 0) {
        MetalFunction& to = functions_.emplace_back();
        to.name.assign(reinterpret_cast<const char*>(f.name), f.name_size);
        to.type = f.kind;
        for (int i = 0; i < 4; i++) to.air[i] = f.air[i];
        to.moduleOffset = f.module_offset;
        to.moduleSize = f.module_size;
    }
    return r < 0 || refuse(arcturus_rs_metallib_why(r));
}

bool MetalLibrary::bitcodeRust(const MetalFunction& f, const uint8_t** bytes, uint64_t* length) const {
    uint64_t at = 0;
    if (!arcturus_rs_metallib_bitcode(data_, size_, f.moduleOffset, f.moduleSize, &at, length)) return false;
    *bytes = data_ + at;
    return true;
}

namespace pm4 {

std::vector<std::pair<uint32_t, uint32_t>> ibRunsRust(const std::vector<uint32_t>& words, uint32_t max) {
    std::vector<std::pair<uint32_t, uint32_t>> runs;
    for (size_t start = 0; start < words.size();) {
        const size_t end = arcturus_rs_pm4_run_end(words.data(), words.size(), start, max);
        runs.emplace_back(uint32_t(start), uint32_t(end - start));
        start = end;
    }
    return runs;
}

}  // namespace pm4

namespace gpu_lists {

static_assert(sizeof(PooledBo) == 32 && offsetof(PooledBo, size) == 8 && offsetof(PooledBo, iova) == 16, "rust/src/gpu_lists.rs");
static_assert(sizeof(MsmSubmitBo) == 16 && offsetof(MsmSubmitBo, handle) == 4 && offsetof(MsmSubmitBo, presumed) == 8, "rust/src/gpu_lists.rs");

size_t pickRust(const std::vector<PooledBo>& pool, uint64_t want, uint32_t flags) {
    return arcturus_rs_pool_pick(pool.data(), pool.size(), want, flags);
}

size_t surplusRust(const std::vector<PooledBo>& pool, uint64_t bytes, uint64_t mostBytes, size_t most) {
    return arcturus_rs_pool_surplus(pool.data(), pool.size(), bytes, mostBytes, most);
}

void mergeRust(std::vector<MsmSubmitBo>& bos) {
    uint32_t few[256] = {};           // (most submissions': no memory is asked for)
    std::vector<uint32_t> many;
    size_t slots = 16;
    while (slots < 2 * bos.size()) slots *= 2;
    if (slots > 256) many.resize(slots);
    bos.resize(arcturus_rs_submit_merge(bos.data(), bos.size(), many.empty() ? few : many.data(), slots));
}

}  // namespace gpu_lists

namespace render {
namespace {

static_assert(kMaxColorOutputs == 8 && a6xx::kTileAlignW == 32 && a6xx::kTileAlignH == 16 && a6xx::kTileMaxW == 1024 && a6xx::kTileMaxH == 1008,
              "rust/src/tiles.rs");

arcturus_rs_plan planOf(const GmemPlan& p) {
    arcturus_rs_plan r{};
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) r.colour[i] = {p.base[i], p.room[i], p.bpp[i]};
    r.depth = {p.depthBase, p.depthRoom, p.depthBpp};
    r.stencil = {p.stencilBase, p.stencilRoom, p.stencilBpp};
    r.unplanned = p.unplanned, r.square = p.square, r.x0 = p.x0, r.y0 = p.y0;
    r.bin_w = p.binW, r.bin_h = p.binH, r.cols = p.cols, r.rows = p.rows;
    return r;
}

}  // namespace

static_assert(sizeof(Linkage) == 228 && offsetof(Linkage, cnt) == 128 && offsetof(Linkage, varmask) == 136 && offsetof(Linkage, positionLoc) == 152 &&
                  offsetof(Linkage, interpMode) == 156 && offsetof(Linkage, mrtComponents) == 220 && offsetof(Linkage, psizeLoc) == 224 &&
                  sizeof(StageInput) == 8 && sizeof(StageOutput) == 4 && kMaxStageOutputs == 32 && a6xx::kRegidNone == 0xfc,
              "rust/src/link.rs");

LinkRefusal linkRust(const Stage& vs, const Stage& fs, Linkage* out) {
    const arcturus_rs_stages stages = {vs.outputs,
                                       fs.inputs,
                                       fs.colorRegid,
                                       std::min(vs.numOutputs, kMaxStageOutputs),
                                       std::min(fs.numInputs, kMaxStageInputs),
                                       std::min(fs.numColorOutputs, kMaxColorOutputs),
                                       fs.totalIn,
                                       vs.positionRegid,
                                       vs.pointSizeRegid};
    uint32_t refused[3];
    arcturus_rs_link(&stages, out, refused);
    return {LinkRefusal::Why(refused[0]), refused[1], refused[2]};
}

void gmemFirstSharesRust(GmemPlan* plan) {
    arcturus_rs_plan r = planOf(*plan);
    arcturus_rs_gmem_first_shares(&r, a6xx::kGmemCcuColorOffset);
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) plan->base[i] = r.colour[i].base, plan->room[i] = r.colour[i].room;
    plan->depthBase = r.depth.base, plan->depthRoom = r.depth.room;
    plan->stencilBase = r.stencil.base, plan->stencilRoom = r.stencil.room;
}

static_assert(sizeof(Seen) == 56 && offsetof(Seen, scissor) == 32 && offsetof(Seen, window) == 48, "rust/src/tiles.rs");
bool drawAreaRust(const Seen& seen, uint32_t area[4]) { return arcturus_rs_draw_area(&seen, area); }

bool gmemTilesRust(GmemPlan* plan, const uint32_t area[4]) {
    arcturus_rs_plan r = planOf(*plan);
    if (!arcturus_rs_gmem_tile(&r, area)) return false;
    plan->x0 = r.x0, plan->y0 = r.y0;
    plan->binW = r.bin_w, plan->binH = r.bin_h, plan->cols = r.cols, plan->rows = r.rows;
    for (int k = 0; k < 4; k++) plan->area[k] = area[k];
    return true;
}

bool gmemShareRust(GmemPlan* plan, uint32_t touched) {
    arcturus_rs_plan r = planOf(*plan);
    if (!arcturus_rs_gmem_share(&r, touched, a6xx::kGmemCcuColorOffset & ~0x3fffu)) return false;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) plan->room[i] = r.colour[i].room, plan->bpp[i] = r.colour[i].bpp;
    return true;
}

}  // namespace render

namespace layout {
namespace {
arcturus_rs_format of(const FormatInfo& f) { return {f.bytesPerPixel, f.blockW, f.blockH, f.depth, f.stencil}; }
TextureLevel of(const arcturus_rs_level& l) { return {l.offset, l.pitch, l.width, l.height}; }
Plane of(const arcturus_rs_plane& p) { return {p.pitch, p.bytes}; }
}  // namespace

uint64_t pitchRust(const FormatInfo& format, uint32_t width) { return arcturus_rs_layout_pitch(of(format), width); }
TextureLevel levelRust(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t levels, uint32_t level) {
    return of(arcturus_rs_layout_level(of(format), width, height, levels, level));
}
TextureLevel depthLevelRust(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t level) {
    return of(arcturus_rs_layout_depth_level(of(format), width, height, level));
}
uint64_t bytesRust(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t levels) { return arcturus_rs_layout_bytes(of(format), width, height, levels); }
Plane depthPlaneRust(uint32_t bytesPerPixel, uint32_t width, uint32_t height, uint32_t samples) {
    return of(arcturus_rs_layout_depth_plane(bytesPerPixel, width, height, samples));
}
Plane stencilPlaneRust(uint32_t width, uint32_t height, uint32_t samples) { return of(arcturus_rs_layout_stencil_plane(width, height, samples)); }
bool reachRust(uint64_t rows, uint64_t row, uint64_t bytesPerRow, uint64_t images, uint64_t bytesPerImage, uint64_t* out) {
    return arcturus_rs_layout_reach(rows, row, bytesPerRow, images, bytesPerImage, out);
}

}  // namespace layout

namespace rows {

static_assert(sizeof(Cut) == 64 && offsetof(Cut, height) == 48 && sizeof(Piece) == 48 && offsetof(Piece, fromX) == 16 && kSide == 0x4000, "rust/src/rows.rs");

Cut cutRust(const render::Rows& r) {
    Cut c;
    arcturus_rs_rows_cut(r.from, r.to, r.fromPitch, r.toPitch, r.width, r.height, r.bytes, &c);
    return c;
}
bool nextRust(Cut* cut, Piece* out) { return arcturus_rs_rows_next(cut, out); }

}  // namespace rows

namespace pass_packets {
namespace {

static_assert(sizeof(Surface) == 40 && offsetof(Surface, format) == 16 && sizeof(Settle) == 24 && sizeof(Fill) == 72 && offsetof(Fill, value) == 40 &&
                  sizeof(Copy) == 144 && offsetof(Copy, read) == 80 && offsetof(Copy, between) == 120 && sizeof(render::Rows) == 48 &&
                  offsetof(render::Rows, height) == 40 && sizeof(arcturus_rs_rows_at) == 80,
              "rust/src/pass_packets.rs");
static_assert(render::kTableTimestampsAt == 0 && render::kTableDepthFlushAt == 16 && render::kDepthFlushValue == 5, "rust/src/pass_packets.rs: tail");

// the packets WRITE puts into the words it is given, at the stream's end
template <typename Write>
void append(pm4::Stream& stream, Write write) {
    uint32_t words[kMostWords] = {};
    const size_t count = write(words, kMostWords);
    if (count > kMostWords) abort();   // (a test holds every one of them to that many)
    stream.appendWords(words, count);
}

}  // namespace

void startRust(pm4::Stream& stream, uint32_t w, uint32_t h, uint64_t border, uint32_t what) {
    append(stream, [&](uint32_t* to, size_t room) { return arcturus_rs_pass_start(to, room, w, h, border, what); });
}
void tailRust(pm4::Stream& stream, uint64_t table, uint32_t what) {
    append(stream, [&](uint32_t* to, size_t room) { return arcturus_rs_pass_tail(to, room, table, what); });
}
void flushRust(pm4::Stream& stream, uint64_t table, bool cache) {
    append(stream, [&](uint32_t* to, size_t room) { return arcturus_rs_pass_flush(to, room, table, cache); });
}
void settleRust(pm4::Stream& stream, const Settle& s) {
    append(stream, [&](uint32_t* to, size_t room) { return arcturus_rs_settle(to, room, &s); });
}
void fillRust(pm4::Stream& stream, const Fill& f, const Settle& after) {
    append(stream, [&](uint32_t* to, size_t room) { return arcturus_rs_fill(to, room, &f, &after); });
}
void copyRust(pm4::Stream& stream, const Copy& c, const Settle& after) {
    append(stream, [&](uint32_t* to, size_t room) { return arcturus_rs_copy(to, room, &c, &after); });
}
void rowsRust(pm4::Stream& stream, const render::Rows* copies, size_t count) {
    arcturus_rs_rows_at at = {};
    for (bool more = true; more;) append(stream, [&](uint32_t* to, size_t room) { return arcturus_rs_rows(to, room, copies, count, &at, &more); });
}

}  // namespace pass_packets

namespace draw_packets {

static_assert(sizeof(Span<Range>) == 16 && sizeof(Range) == 40 && sizeof(Shader) == 120 && sizeof(Fragment) == 132 && sizeof(VertexFetch) == 880 &&
                  sizeof(Colour) == 40 && sizeof(Depth) == 40 && sizeof(Blend) == 8 && sizeof(Draw) == 592 && offsetof(Draw, fragment) == 256 &&
                  offsetof(Draw, viewport) == 344 && offsetof(Draw, is) == 444 && offsetof(Draw, front) == 536,
              "rust/src/draw_packets.rs");
static_assert(render::kTableFbReadFlushAt == 56 && render::kFbReadFlushValue == 8 && render::kTableVisibilityAt == 96 && render::kVisibilityEndAt == 16 &&
                  kIbosAt == 1024 && kFsTexturesAt == 4096 && kMaxDrawTextureSlots == 16 && a6xx::kLocNone == 0xff && a6xx::kInstrCacheSize == 127,
              "rust/src/draw_packets.rs");

void writeRust(pm4::Stream& stream, pm4::Stream* apart, const Draw& d) {
    // (kept: a draw is some 350 words, and up to 4096 of constants more)
    static thread_local std::vector<uint32_t> kept[2] = {std::vector<uint32_t>(1024), std::vector<uint32_t>(1024)};
    auto& [own, shared] = kept;
    for (;;) {
        size_t beside = 0;
        const size_t count = arcturus_rs_draw(own.data(), own.size(), shared.data(), shared.size(), &beside, &d);
        if (count <= own.size() && beside <= shared.size()) {
            stream.appendWords(own.data(), count);
            if (beside != 0) apart->appendWords(shared.data(), beside);
            return;
        }
        own.resize(std::max(own.size(), count));
        shared.resize(std::max(shared.size(), beside));
    }
}

}  // namespace draw_packets

namespace registers {

static_assert(sizeof(Held) == 27400 && offsetof(Held, written) == 1032 && offsetof(Held, value) == 1800 && offsetof(Held, program) == 26376, "rust/src/registers.rs");

bool appendChangedRust(pm4::Stream& to, const pm4::Stream& from, Held& h) {
    static thread_local std::vector<uint32_t> kept(2048);
    std::vector<uint32_t>& words = kept;
    if (words.size() < 1 + 2 * from.size()) words.resize(1 + 2 * from.size());
    bool forgot = false;
    to.appendWords(words.data(), arcturus_rs_changed(words.data(), words.size(), from.words().data(), from.size(), &h, &forgot));
    return forgot;
}

bool appendChangedRust(pm4::Stream& to, const draw_packets::Draw& d, Held& h) {
    static thread_local std::vector<uint32_t> kept(4096);
    std::vector<uint32_t>& words = kept;
    if (const size_t most = 1 + 2 * draw_packets::mostOf(d); words.size() < most) words.resize(most);
    bool forgot = false;
    to.appendWords(words.data(), arcturus_rs_changed_draw(words.data(), words.size(), &d, &h, &forgot));
    return forgot;
}

}  // namespace registers

namespace draw_groups {

static_assert(sizeof(Groups) == 27640 && offsetof(Groups, staticSet) == 27400 && offsetof(Groups, words) == 27420 && offsetof(Groups, order) == 27448 &&
                  sizeof(How) == 16 && sizeof(Done) == 104 && offsetof(Done, built) == 20 && kGroups == 7 && kAlignWords == 64 && kSlotsOfGroup == 3,
              "rust/src/draw_groups.rs");

Done appendRust(pm4::Stream& to, const pm4::Stream& from, Groups& groups, uint32_t* slots, size_t slot, const Place& place, const How& how) {
    static thread_local std::vector<uint32_t> kept(4096);
    std::vector<uint32_t>& words = kept;
    if (words.size() < mostOfStream(from.size())) words.resize(mostOfStream(from.size()));
    Done done;
    to.appendWords(words.data(), arcturus_rs_draw_groups(words.data(), words.size(), from.words().data(), from.size(), &groups, slots, slot, place.words, place.room,
                                                         place.gpu, &how, &done));
    return done;
}

Done appendRust(pm4::Stream& to, const draw_packets::Draw& d, Groups& groups, uint32_t* slots, size_t slot, const Place& place, const How& how) {
    static thread_local std::vector<uint32_t> kept(8 * 1024 + 1);
    std::vector<uint32_t>& words = kept;
    if (const size_t most = mostOfStream(draw_packets::mostOf(d)); words.size() < most) words.resize(most);
    Done done;
    to.appendWords(words.data(), arcturus_rs_draw_groups_draw(words.data(), words.size(), &d, &groups, slots, slot, place.words, place.room, place.gpu, &how, &done));
    return done;
}

}  // namespace draw_groups

namespace descriptors {

static_assert(sizeof(View) == 96 && offsetof(View, width) == 32 && offsetof(View, type) == 68 && offsetof(View, swizzle) == 88 && offsetof(View, is) == 92 &&
                  sizeof(Sampling) == 48 && offsetof(Sampling, anisotropy) == 24 && offsetof(Sampling, lodMin) == 40,
              "rust/src/descriptors.rs");

a6xx::TexConst sampledRust(const View& v) {
    a6xx::TexConst d;
    arcturus_rs_texture_words(&v, false, d.dword);
    return d;
}
a6xx::TexConst storedRust(const View& v) {
    a6xx::TexConst d;
    arcturus_rs_texture_words(&v, true, d.dword);
    return d;
}
a6xx::TexSamp samplerRust(const Sampling& s) {
    a6xx::TexSamp d;
    arcturus_rs_sampler_words(&s, d.dword);
    return d;
}

}  // namespace descriptors

namespace cpu {

static_assert(offsetof(Environment, ubos) == 0 && offsetof(Environment, ssbos) == 512 && sizeof(BufferView) == 16, "rust/src/ffi.rs: Batch");
static_assert(offsetof(Environment, textures) == 1024 && offsetof(Environment, samplers) == 15872 && sizeof(SamplerDesc) == 48 && offsetof(SamplerDesc, lodMinClamp) == 28 &&
                  offsetof(SamplerDesc, borderColor) == 44,
              "rust/src/ffi.rs: Environment, Sampler");
static_assert(sizeof(TextureView) == 464 && offsetof(TextureView, type) == 12 && offsetof(TextureView, sliceBytes) == 48 && offsetof(TextureView, level) == 64 && sizeof(TextureLevel) == 24 &&
                  offsetof(TextureView, chroma) == 448 && offsetof(TextureView, plain) == 460 && offsetof(TextureView, alpha) == 462,
              "rust/src/ffi.rs: Texture");
static_assert(sizeof(Batch) == 1280 && offsetof(Batch, active) == 48 && offsetof(Batch, quads) == 88 && offsetof(Batch, bary1) == 344 && offsetof(Batch, baryDx) == 376 &&
                  offsetof(Batch, targets) == 440 && offsetof(Batch, one) == 448 && offsetof(Batch, frames) == 468,
              "rust/src/ffi.rs: Batch");

bool runRust(Batch& b) { return arcturus_rs_run(&b) == 1; }
bool run(Batch& b) { return runRust(b); }

}  // namespace cpu

// (what Rust calls, by its name)
extern "C" {
void arcturus_cpp_decode(const cpu::TextureView* t, const uint64_t* at, uint32_t mask, uint32_t (*out)[cpu::kLanes]) { cpu::decodeTexels(t->format, t->data, at, mask, out); }
void arcturus_cpp_encode(const cpu::TextureView* t, const uint64_t* at, uint32_t mask, const uint32_t (*texels)[cpu::kLanes]) { cpu::encodeTexels(t->format, t->data, at, mask, texels); }
void arcturus_cpp_spent(const char* name, uint64_t shaded) { cpu::tile::spent(name, shaded); }
void arcturus_cpp_texels(uint32_t format, const uint8_t* base, const uint64_t* at, uint32_t mask, uint32_t (*out)[cpu::kLanes]) { cpu::decodeTexels(PixelFormat(format), base, at, mask, out); }
void arcturus_cpp_put_texels(uint32_t format, uint8_t* base, const uint64_t* at, uint32_t mask, uint32_t channels, const uint32_t (*texels)[cpu::kLanes]) {
    cpu::encodeTexels(PixelFormat(format), base, at, mask, texels, channels);
}
void arcturus_cpp_planes(const cpu::TextureView* t, cpu::TextureView* two) { cpu::planesOf(*t, two); }
}

namespace cpu::setup {

static_assert(sizeof(Tri) == 160 && offsetof(Tri, x0) == 48 && offsetof(Tri, z) == 88 && offsetof(Tri, at) == 112 && offsetof(Tri, square) == 144 &&
                  sizeof(Draw) == 144 && offsetof(Draw, seen) == 108 && sizeof(Room) == 32 && kMostCorners == 19 && kSub == 256 && kGuard == 16384,
              "rust/src/setup.rs");

uint32_t runRust(const Draw& draw, uint32_t from, uint32_t to, Room* room) { return arcturus_rs_setup(&draw, from, to, room); }
uint32_t run(const Draw& draw, uint32_t from, uint32_t to, Room* room) { return runRust(draw, from, to, room); }

}  // namespace cpu::setup

namespace cpu::blend {

static_assert(sizeof(How) == 52 && offsetof(How, rgbOp) == 12 && offsetof(How, srcRgb) == 20 && offsetof(How, constant) == 36, "rust/src/blend.rs");

void coloursRust(const How& h, const uint32_t color[4][32], const uint32_t (*second)[32], const uint32_t dst[4][32], uint32_t out[4][32]) {
    arcturus_rs_blend_colours(&h, color, second, dst, out);
}
void wordsRust(const How& h, bool bgra, const uint32_t color[4][32], const uint32_t (*second)[32], uint32_t raw[32]) {
    arcturus_rs_blend_words(&h, bgra, color, second, raw);
}
void colours(const How& h, const uint32_t color[4][32], const uint32_t (*second)[32], const uint32_t dst[4][32], uint32_t out[4][32]) {
    coloursRust(h, color, second, dst, out);
}
void words(const How& h, bool bgra, const uint32_t color[4][32], const uint32_t (*second)[32], uint32_t raw[32]) { wordsRust(h, bgra, color, second, raw); }

}  // namespace cpu::blend

namespace cpu::vertices {

static_assert(sizeof(Draw) == 104 && sizeof(Rows) == 39168, "rust/src/ffi.rs: Vertices, VertexRows");

void shadeRust(const Draw& d, uint64_t first, uint64_t last, const Room& r) { arcturus_rs_vertices(&d, first, last, r.slots, r.scratch, r.rows, r.fresh); }
void shade(const Draw& d, uint64_t first, uint64_t last, const Room& r) { shadeRust(d, first, last, r); }

}  // namespace cpu::vertices

namespace cpu::groups {

static_assert(sizeof(Dispatch) == 56 && sizeof(Plan) == 24 && offsetof(Plan, packed) == 20 && offsetof(Room, fresh) == 40, "rust/src/ffi.rs: Dispatch, TeamRoom; rust/src/groups.rs: Plan");

void runRust(const Dispatch& d, const Plan& plan, uint64_t first, uint64_t last, const Room& room) { arcturus_rs_groups(&d, &plan, first, last, &room); }
void run(const Dispatch& d, const Plan& plan, uint64_t first, uint64_t last, const Room& room) { runRust(d, plan, first, last, room); }

}  // namespace cpu::groups

namespace cpu::tile {

static_assert(sizeof(Pass) == 416 && offsetof(Pass, watched) == 413 && sizeof(Item) == 16, "rust/src/ffi.rs: Pass, Item");
static_assert(sizeof(Draw) == 560 && offsetof(Draw, blend) == 56 && offsetof(Draw, hides) == 556, "rust/src/ffi.rs: Draw");
static_assert(kSysFragX == 6 && kSysBaryZ == 19 && kSysLane == 35 && kSysLanes == 37 && kOutDualSource == 32 && kOutDepth == 36, "rust/src/tile.rs: system; rust/src/ffi.rs: Outputs, Stage");

void paintRust(const Pass& p, uint32_t tx, uint32_t ty, const Item* list, size_t count, const Room& room) { arcturus_rs_tile(&p, tx, ty, list, count, room.slots, room.scratch); }
void paint(const Pass& p, uint32_t tx, uint32_t ty, const Item* list, size_t count, const Room& room) { paintRust(p, tx, ty, list, count, room); }

}  // namespace cpu::tile

namespace cpu::assemble {

static_assert(sizeof(Indices) == 32 && offsetof(Indices, wide) == 24, "rust/src/ffi.rs: Indices");

bool readRust(const Indices& in, uint32_t* out, uint32_t range[2]) { return arcturus_rs_read_indices(&in, out, range); }
uint32_t onceRust(uint32_t* index, uint32_t count, uint32_t restart, const uint32_t range[2], uint32_t* places, size_t room, uint32_t* vertices) {
    return arcturus_rs_once(index, count, restart, range, places, room, vertices);
}
size_t primitivesRust(Primitive kind, const uint32_t* index, uint32_t count, uint32_t restart, uint32_t* out) {
    return arcturus_rs_primitives(uint32_t(kind), index, count, restart, out, mostWords(kind, count));
}
void keepRust(const uint32_t (*from)[32], uint32_t channels, uint32_t count, uint32_t* to) { arcturus_rs_keep(from, channels, count, to); }
bool read(const Indices& in, uint32_t* out, uint32_t range[2]) { return readRust(in, out, range); }
uint32_t once(uint32_t* index, uint32_t count, uint32_t restart, const uint32_t range[2], uint32_t* places, size_t room, uint32_t* vertices) {
    return onceRust(index, count, restart, range, places, room, vertices);
}
size_t primitives(Primitive kind, const uint32_t* index, uint32_t count, uint32_t restart, uint32_t* out) { return primitivesRust(kind, index, count, restart, out); }
void keep(const uint32_t (*from)[32], uint32_t channels, uint32_t count, uint32_t* to) { keepRust(from, channels, count, to); }

}  // namespace cpu::assemble

namespace cpu::target {

static_assert(sizeof(Target) == 40 && offsetof(Target, bytes) == 32 && sizeof(Wash) == 1060 && offsetof(Wash, value) == 20, "rust/src/ffi.rs: Surface; rust/src/target.rs: Wash");

void layRust(const Target& t, const How& h, const Quads& q, uint32_t samples, uint32_t s, uint32_t mask, const uint32_t color[4][kLanes], const uint32_t (*second)[kLanes]) {
    arcturus_rs_lay(&t, &h, &q, samples, s, mask, color, second);
}
void heldRust(const Target& t, const Quads& q, uint32_t samples, uint32_t s, uint32_t mask, uint32_t out[4][kLanes]) { arcturus_rs_held(&t, &q, samples, s, mask, out); }
uint32_t testRust(const Target& depth, const Target& stencil, const depth::Tests& t, bool writes, const Quads& q, uint32_t samples, uint32_t s, uint32_t mask, const float z[kLanes]) {
    return arcturus_rs_test(&depth, &stencil, &t, writes, &q, samples, s, mask, z);
}
void mixRust(const Target& t, const How& h, const uint32_t color[4][kLanes], Wash* w) { arcturus_rs_mix(&t, &h, color, w); }
void washRust(const Target& t, const Wash& w, const cover::Rect& r) { arcturus_rs_wash(&t, &w, &r); }
void lay(const Target& t, const How& h, const Quads& q, uint32_t samples, uint32_t s, uint32_t mask, const uint32_t color[4][kLanes], const uint32_t (*second)[kLanes]) {
    layRust(t, h, q, samples, s, mask, color, second);
}
void held(const Target& t, const Quads& q, uint32_t samples, uint32_t s, uint32_t mask, uint32_t out[4][kLanes]) { heldRust(t, q, samples, s, mask, out); }
uint32_t test(const Target& depth, const Target& stencil, const depth::Tests& t, bool writes, const Quads& q, uint32_t samples, uint32_t s, uint32_t mask, const float z[kLanes]) {
    return testRust(depth, stencil, t, writes, q, samples, s, mask, z);
}
void mix(const Target& t, const How& h, const uint32_t color[4][kLanes], Wash* w) { mixRust(t, h, color, w); }
void wash(const Target& t, const Wash& w, const cover::Rect& r) { washRust(t, w, r); }

}  // namespace cpu::target

namespace cpu::blit {

static_assert(sizeof(Blit) == 72 && offsetof(Blit, fromWidth) == 32 && offsetof(Blit, way) == 64, "rust/src/ffi.rs: Blit");

void rowsRust(const Blit& b, uint32_t first, uint32_t last) { arcturus_rs_blit(&b, first, last); }
void rows(const Blit& b, uint32_t first, uint32_t last) { rowsRust(b, first, last); }

}  // namespace cpu::blit

namespace cpu::attributes {

static_assert(sizeof(Attribute) == 40 && offsetof(Attribute, stride) == 16 && offsetof(Attribute, number) == 32 && offsetof(Attribute, perInstance) == 36, "rust/src/ffi.rs: Attribute");

void fetchRust(const Attribute& f, const uint32_t element[kLanes], uint32_t count, uint32_t out[4][kLanes]) { arcturus_rs_attribute(&f, element, count, out); }
void fetch(const Attribute& f, const uint32_t element[kLanes], uint32_t count, uint32_t out[4][kLanes]) { fetchRust(f, element, count, out); }

}  // namespace cpu::attributes

namespace cpu::pixels {

static_assert(sizeof(Quads) == 136 && sizeof(Values) == 1664 && offsetof(Values, w) == 512 && offsetof(Values, down) == 1152, "rust/src/pixels.rs");

void linesRust(const Quads& q, float sx, float sy, Values* v) { arcturus_rs_pixels_lines(&q, sx, sy, v); }
void depthsRust(const Quads& q, const Values& v, float low, float high, float z[32]) { arcturus_rs_pixels_depths(&q, &v, low, high, z); }
void correctRust(const Quads& q, bool moves, Values* v) { arcturus_rs_pixels_correct(&q, moves, v); }
void lines(const Quads& q, float sx, float sy, Values* v) { linesRust(q, sx, sy, v); }
void depths(const Quads& q, const Values& v, float low, float high, float z[32]) { depthsRust(q, v, low, high, z); }
void correct(const Quads& q, bool moves, Values* v) { correctRust(q, moves, v); }

}  // namespace cpu::pixels

namespace cpu::cover {

static_assert(sizeof(Rect) == 16 && sizeof(Block) == 24 && sizeof(Run) == 8 && kMostBlocks == 128 && kTile == 64, "rust/src/cover.rs");

uint32_t blocksRust(const Tri& t, const Rect& r, uint32_t samples, Block* out) { return arcturus_rs_cover_blocks(&t, &r, samples, out); }
bool runsRust(const Tri& t, const Rect& r, Run* out) { return arcturus_rs_cover_runs(&t, &r, out); }
uint32_t blocks(const Tri& t, const Rect& r, uint32_t samples, Block* out) { return blocksRust(t, r, samples, out); }
bool runs(const Tri& t, const Rect& r, Run* out) { return runsRust(t, r, out); }

}  // namespace cpu::cover

namespace cpu::depth {

static_assert(sizeof(Face) == 28 && sizeof(Tests) == 64 && offsetof(Tests, faces) == 8, "rust/src/depth.rs");

uint32_t runRust(const Tests& t, uint32_t mask, uint32_t front, const float z[32], const float was[32], uint8_t stencil[32]) {
    return arcturus_rs_depth(&t, mask, front, z, was, stencil);
}
uint32_t run(const Tests& t, uint32_t mask, uint32_t front, const float z[32], const float was[32], uint8_t stencil[32]) {
    return runRust(t, mask, front, z, was, stencil);
}

}  // namespace cpu::depth

namespace stage_state {

static_assert(sizeof(State) == 116 && offsetof(State, samplerMask) == 36 && offsetof(State, params) == 56 && offsetof(State, has) == 76 && sizeof(Private) == 24 &&
                  sizeof(Refusal) == 56 && Refusal::kPrefetch == 21 && kMaxSamplerPrefetch == 4 && compute::kMaxIbos == 64 && kMaxVertexBuffers == 31 && kMaxDrawTextureSlots == 16 &&
                  kMaxTextureSlots == 32 && kMaxColorOutputs == 8,
              "rust/src/stage_state.rs");

Refusal checkRust(const State& s) {
    Refusal refused;
    arcturus_rs_stage_check(&s, &refused);
    return refused;
}
Refusal checkPrivateRust(const Private& p) {
    Refusal refused;
    arcturus_rs_private_check(&p, &refused);
    return refused;
}

}  // namespace stage_state

namespace clears {

static_assert(sizeof(Channels) == 8 && Channels::kSmallFloat == 2 && Channels::kSint == 4, "rust/src/clears.rs");

void colourRust(const Channels& of, const double from[4], double to[4]) { arcturus_rs_clear_colour(of, from, to); }

}  // namespace clears

namespace copy_state {

static_assert(sizeof(Side) == 60 && offsetof(Side, at) == 40 && offsetof(render::BlitRect, slice) == 16 && sizeof(State) == 128 && Side::kFarAway == 32 &&
                  State::kTiledDepth == 8 && Refusal::kUnmapped == 15,
              "rust/src/copy_state.rs");

Refusal checkRust(const State& s) { return {arcturus_rs_copy_check(&s)}; }

}  // namespace copy_state

namespace region {

static_assert(sizeof(State) == 80 && offsetof(State, is) == 16 && offsetof(State, x) == 40 && offsetof(State, blockW) == 64 && State::kWholeRows == 16 &&
                  Refusal::kImage == 7,
              "rust/src/region.rs");

Refusal checkRust(const State& s) { return {arcturus_rs_region_check(&s)}; }

}  // namespace region

namespace pass_state {

static_assert(sizeof(Attachment) == 52 && offsetof(Attachment, is) == 48 && sizeof(State) == 40 && offsetof(State, is) == 16 && sizeof(Window) == 12 && sizeof(Refusal) == 8 &&
                  Refusal::kStencilStore == 14 && kDepthAt == 8 && kTextureUsageRenderTarget == 4 && uint32_t(LoadAction::kClear) == 2 && uint32_t(StoreAction::kStore) == 1,
              "rust/src/pass_state.rs");

Refusal checkRust(const State& s, Window* window) {
    Refusal refused;
    arcturus_rs_pass_check(&s, window, &refused);
    return refused;
}

}  // namespace pass_state

namespace texture_state {

static_assert(sizeof(KernelTexture) == 11 && offsetof(KernelTexture, write) == 6 && offsetof(KernelTexture, levelOf) == 9 && kTexImage == 2 && kTexDimMS == 5 &&
                  sizeof(Bound) == 16 && sizeof(Refusal) == 56 && Refusal::kSamples == 7 && kTextureUsageWrite == 2 && uint32_t(TextureType::k3D) == 7,
              "rust/src/texture_state.rs");

Refusal checkRust(const KernelTexture& asked, uint32_t at, const Bound& bound) {
    Refusal refused;
    arcturus_rs_texture_check(&asked, at, &bound, &refused);
    return refused;
}
Refusal checkTargetRust(const KernelTexture& asked, uint32_t samples) {
    Refusal refused;
    arcturus_rs_texture_check_target(&asked, samples, &refused);
    return refused;
}

}  // namespace texture_state

namespace dispatch_state {

static_assert(sizeof(State) == 44 && offsetof(State, shared) == 36 && sizeof(Refusal) == 56 && Refusal::kShared == 6 && compute::kMaxLocalThreads == 1024 &&
                  compute::kMaxSharedBytes == 32 * 1024,
              "rust/src/dispatch_state.rs");

Refusal checkRust(const State& s) {
    Refusal refused;
    arcturus_rs_dispatch_check(&s, &refused);
    return refused;
}

}  // namespace dispatch_state

namespace tile_choice {

static_assert(sizeof(Pass) == 32 && offsetof(Pass, peak) == 20 && sizeof(Times) == 32 && offsetof(Times, runs) == 16 && sizeof(Peak) == 8 && kBoth == 3 &&
                  kRetryEvery == 32 && kHeavyUs == 2000 && sizeof(Touched) == 40 && kColors == kMaxColorOutputs && kLikelyTimes == 8 && sizeof(Colors) == 20 &&
                  sizeof(Share) == 8,
              "rust/src/tile_choice.rs");

uint32_t weightRust(uint32_t draws, uint32_t reading, uint32_t bar) { return arcturus_rs_tile_weight(draws, reading, bar); }
uint32_t barRust(const Pass& p) { return arcturus_rs_tile_bar(&p); }
bool mayPromoteRust(const Pass& p) { return arcturus_rs_tile_may_promote(&p); }
Way wayRust(const Pass& p) { return Way(arcturus_rs_tile_way(&p)); }
bool tilesRust(const Pass& p, uint32_t weight) { return arcturus_rs_tile_tiles(&p, weight); }
uint64_t likeKeyRust(uint64_t kind, uint32_t ordinal, uint32_t weight) { return arcturus_rs_tile_like_key(kind, ordinal, weight); }
bool verdictRust(Times& t) { return arcturus_rs_tile_verdict(&t); }
bool prefersTilesRust(Times& t) { return arcturus_rs_tile_prefers(&t); }
void timedRust(Times& t, bool tiles, double us) { arcturus_rs_tile_timed(&t, tiles, us); }
void weighedRust(Peak& p, uint32_t weight) { arcturus_rs_tile_weighed(&p, weight); }
void touchedRust(Touched& t, uint32_t colors) { arcturus_rs_tile_touched(&t, colors); }
uint32_t likelyRust(const Touched& t) { return arcturus_rs_tile_likely(&t); }
Share shareRust(const Touched& t, const Colors& c, bool keepDead) {
    Share s;
    arcturus_rs_tile_share(&t, &c, keepDead, &s);
    return s;
}

}  // namespace tile_choice

namespace draw_state {

static_assert(sizeof(State) == 200 && offsetof(State, bias) == 64 && offsetof(State, indicesAt) == 80 && offsetof(State, width) == 128 && offsetof(State, faces) == 168 &&
                  sizeof(Window) == 40 && offsetof(Window, indexSize) == 32 && sizeof(Refusal) == 56 && Refusal::kOther == 26 && sizeof(ColorBlend) == 32 &&
                  offsetof(ColorBlend, rgbOp) == 4 && offsetof(ColorBlend, srcRgb) == 12 && offsetof(ColorBlend, writeMask) == 28,
              "rust/src/draw_state.rs");

Refusal checkRust(const State& s, Window* window) {
    Refusal refused;
    arcturus_rs_draw_check(&s, window, &refused);
    return refused;
}
Refusal blendRust(const ColorBlend& b, bool floats, bool given, bool second) {
    Refusal refused;
    arcturus_rs_blend_check(&b, floats, given, second, &refused);
    return refused;
}

}  // namespace draw_state

namespace draw_buffers {

static_assert(sizeof(Bound) == 40 && offsetof(Bound, bytes) == 24 && sizeof(Stage) == 104 && offsetof(Stage, program) == 48 && offsetof(Stage, dataUbo) == 68 &&
                  offsetof(Stage, bases) == 80 && sizeof(Dispatch) == 136 && offsetof(Dispatch, hole) == 120 && sizeof(DispatchTaken) == 3528 &&
                  offsetof(DispatchTaken, rangeCount) == 1528 && offsetof(DispatchTaken, descriptors) == 1544 && sizeof(KernelBuf) == 8 &&
                  sizeof(Vertices) == 64 && offsetof(Vertices, how) == 32 && sizeof(Draw) == 288 && offsetof(Draw, fsStoredFrom) == 272 &&
                  sizeof(Taken) == 5064 && offsetof(Taken, rangeCount) == 3056 && offsetof(Taken, descriptors) == 3080 && sizeof(Refusal) == 56 &&
                  Refusal::kStoredShort == 27 && sizeof(VertexDescriptor) == 744 && offsetof(VertexDescriptor, layouts) == 372 && sizeof(KernelUboRange) == 16 &&
                  kWords == 2048 && kMaxUboRanges == 32 && kMaxVertexBuffers == 31 && kMaxVertexAttributes == 31,
              "rust/src/draw_buffers.rs");

Refusal fetchRust(const Vertices& v, VertexFetch* fetch) {
    Refusal refused;
    arcturus_rs_draw_fetch(&v, fetch, &refused);
    return refused;
}
Refusal dispatchRust(const Dispatch& d, DispatchTaken* out, uint32_t* words) {
    Refusal refused;
    arcturus_rs_dispatch_take(&d, out, words, &refused);
    return refused;
}
Refusal takeRust(const Draw& draw, Taken* out, VertexFetch* fetch, uint32_t* words) {
    Refusal refused;
    arcturus_rs_draw_take(&draw, out, fetch, words, &refused);
    return refused;
}

}  // namespace draw_buffers

namespace dispatch_packets {

static_assert(sizeof(Dispatch) == 192 && offsetof(Dispatch, kernel) == 16 && offsetof(Dispatch, groups) == 136 && offsetof(Dispatch, shared) == 160 &&
                  offsetof(Dispatch, params) == 188,
              "rust/src/dispatch_packets.rs");
static_assert(compute::kTableIbosAt == 0 && compute::kTableTexConstAt == 4096 && compute::kTableTexSampAt == 6144 && compute::kTableTimestampsAt == 6720 &&
                  compute::kTableIndirectAt == 6736 && compute::kTableBorderColorAt == 6784 && a6xx::kThreadsizeBase == 64,
              "rust/src/dispatch_packets.rs");

void writeRust(pm4::Stream& stream, const Dispatch& d) {
    static thread_local std::vector<uint32_t> kept(1024);   // (some 150, and the constants)
    std::vector<uint32_t>& words = kept;
    size_t count = arcturus_rs_dispatch(words.data(), words.size(), &d);
    if (count > words.size()) {
        words.resize(count);
        count = arcturus_rs_dispatch(words.data(), words.size(), &d);
    }
    stream.appendWords(words.data(), count);
}

}  // namespace dispatch_packets

namespace tile_packets {

static_assert(sizeof(Blit) == 36 && sizeof(Clear) == 24 && sizeof(Body) == 16 && sizeof(Tiles) == 136 && offsetof(Tiles, table) == 64 && offsetof(Tiles, is) == 80,
              "rust/src/tile_packets.rs");
static_assert(render::kVscDrawPitch == 0x4000 && render::kVscPrimPitch == 0x20000 && render::kVscSizesBytes == 0x1000 && render::kVscOverflowAt == 0x7f0 &&
                  render::kVscTraceAt == 0x800 && render::kTableBinFlushAt == 76 && render::kBinFlushValue == 12 && render::kTableBlitFlushAt == 72 &&
                  render::kBlitFlushValue == 11 && a6xx::kNumVscPipes == 32 && a6xx::rbCcuCntlGmem() == 0x3c400000,
              "rust/src/tile_packets.rs");

void writeRust(pm4::Stream& stream, const Tiles& t) {
    static thread_local std::vector<uint32_t> kept(4096);   // (some 100 a tile)
    std::vector<uint32_t>& words = kept;
    size_t count = arcturus_rs_tiles(words.data(), words.size(), &t);
    if (count > words.size()) {
        words.resize(count);
        count = arcturus_rs_tiles(words.data(), words.size(), &t);
    }
    stream.appendWords(words.data(), count);
}

}  // namespace tile_packets

void pvrtc::decodeRust(const uint8_t* data, uint32_t w, uint32_t h, uint32_t bpp, uint8_t* rgba) {
    (void)arcturus_rs_pvrtc_decode(data, arcturus_rs_pvrtc_blocks_reached(w, h, bpp), w, h, bpp, rgba, size_t(w) * h);
}
}  // namespace arcturus::engine

#endif

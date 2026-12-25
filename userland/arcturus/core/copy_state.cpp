// SPDX-License-Identifier: MIT
#include "core/copy_state.hpp"

#include "core/refusal.hpp"

namespace arcturus::engine::copy_state {
namespace {

Side sideOf(const Texture& t, uint32_t level, const render::BlitRect& at) {
    const FormatInfo& f = t.info();
    const TextureLevel l = t.level(level);
    auto when = [](bool so, uint32_t bit) { return so ? bit : 0u; };
    return {uint32_t(f.fmt6), uint32_t(f.swap), f.bytesPerPixel, t.samples(), level, t.levels(), t.slices(), l.width, l.height,
            when(f.depth, Side::kDepth) | when(f.twoPlane, Side::kPlanes) | when(f.blockW > 1 || f.blockH > 1, Side::kBlocks) | when(t.compressed(), Side::kCompressed) |
                when(f.element != kElemFloat, Side::kWhole) | when(t.contents() == nullptr, Side::kFarAway),
            at};
}

bool inside(const Side& s) {
    const render::BlitRect& r = s.at;
    return r.w != 0 && r.h != 0 && uint64_t(r.x) + r.w <= s.width && uint64_t(r.y) + r.h <= s.height;
}

}  // namespace

State stateOf(const Texture& from, uint32_t fromLevel, const render::BlitRect& s, const Texture& to, uint32_t toLevel, const render::BlitRect& d, bool linear, uint32_t turn, uint32_t of) {
    const bool same = &from == &to && fromLevel == toLevel && s.slice == d.slice;
    return {sideOf(from, fromLevel, s), sideOf(to, toLevel, d), turn, of | (linear ? State::kLinear : 0u) | (same ? State::kSame : 0u)};
}

Refusal checkCpp(const State& s) {
    using R = Refusal;
    const Side &a = s.from, &b = s.to;
    const render::BlitRect &f = a.at, &t = b.at;
    const uint32_t either = a.is | b.is;
    if ((either & Side::kPlanes) != 0) return {R::kPlanes};
    if ((either & Side::kDepth) != 0 && (s.is & State::kTiledDepth) != 0) return {R::kDepth};
    if (a.format != b.format || a.order != b.order || a.bytes != b.bytes || ((a.is ^ b.is) & Side::kDepth) != 0) return {R::kFormats};
    if (a.level >= a.levels || b.level >= b.levels) return {R::kLevels};
    if (f.slice >= a.slices || t.slice >= b.slices) return {R::kSlices};
    if (!inside(a) || !inside(b)) return {R::kOutside};
    if (s.turn > 5) return {R::kTurn};
    // (a quarter turn lays a W x H rectangle down as H x W: that is the copy's own size, not a scale)
    const bool quarter = s.turn == 1 || s.turn == 3, linear = (s.is & State::kLinear) != 0;
    const bool scaled = quarter ? (f.w != t.h || f.h != t.w) : (f.w != t.w || f.h != t.h);
    // (UBWC is read and written through its flag buffer, turnip's r2d_src and r2d_dst: a copy of one level or a resolve into
    // it. More is asked for by nothing here, and is refused rather than sent unmeasured)
    if ((either & Side::kCompressed) != 0 && (a.level != 0 || b.level != 0 || linear || s.turn != 0 || scaled)) return {R::kCompressed};
    if (s.turn != 0 && (scaled || linear || a.samples != 1)) return {R::kTurnedMore};
    if (b.samples != 1) return {R::kIntoSamples};
    if (a.samples != 1 && scaled) return {R::kScaledResolve};
    if (linear && scaled && (a.is & Side::kWhole) != 0) return {R::kFilteredWhole};
    if ((scaled || s.turn != 0) && (a.is & Side::kBlocks) != 0) return {R::kScaledBlocks};
    if ((s.is & State::kSame) != 0 && f.x < t.x + t.w && t.x < f.x + f.w && f.y < t.y + t.h && t.y < f.y + f.h) return {R::kOverlap};
    if ((s.is & State::kHere) != 0 && (either & Side::kFarAway) != 0) return {R::kUnmapped};
    return {};
}

std::string words(const Refusal& r, const State& s, const char* from, const char* to) {
    using R = Refusal;
    using refusal::n;
    const Side &a = s.from, &b = s.to;
    auto place = [](const Side& x) { return n(x.at.w) + " x " + n(x.at.h) + " at (" + n(x.at.x) + ", " + n(x.at.y) + ") of a " + n(x.width) + " x " + n(x.height) + " level"; };
    switch (r.what) {
    case R::kPlanes: return std::string("a copy of a ") + ((a.is & Side::kPlanes) != 0 ? from : to) + " texture: it is two planes of different sizes";
    case R::kDepth: return std::string("a copy of a ") + ((a.is & Side::kDepth) != 0 ? from : to) + " texture: a depth texture is tiled, the 2D copy is written for linear ones";
    case R::kFormats: return std::string("a copy from ") + from + " to " + to + ": the two must be one pixel format (an sRGB pair is one)";
    case R::kLevels: return "a copy from mip level " + n(a.level) + " of " + n(a.levels) + " into level " + n(b.level) + " of " + n(b.levels);
    case R::kSlices: return "a copy from slice " + n(a.at.slice) + " of " + n(a.slices) + " into slice " + n(b.at.slice) + " of " + n(b.slices);
    case R::kOutside: return "a copy of " + place(a) + " into " + place(b) + ": a rectangle outside its level or empty";
    case R::kTurn: return "a copy turned by rotation " + n(s.turn) + ": there are 0 to 5";
    case R::kCompressed:
        return std::string("a copy ") + ((a.is & Side::kCompressed) != 0 ? "from" : "into") + " a compressed texture: pixel for pixel, unturned, from and into level 0 is what is served";
    case R::kTurnedMore: return "a turned copy that scales, filters or resolves, " + place(a) + " into " + place(b) + ": it is copied pixel for pixel or not at all";
    case R::kIntoSamples: return "a copy into a multisample texture: its samples are drawn, cleared or resolved from, not copied into";
    case R::kScaledResolve: return "a resolve that scales: a multisample source is resolved pixel for pixel";
    case R::kFilteredWhole: return std::string("a linear scale of ") + from + ": an integer format is not filtered";
    case R::kScaledBlocks: return std::string("a scaled or turned copy of ") + from + ": its blocks are copied whole";
    case R::kOverlap: return "a copy within one level whose two rectangles overlap: the same memory is read and written in no order";
    case R::kUnmapped: return "a copy of a texture whose memory is mapped nowhere in this process";
    default: return "";
    }
}

bool check(const Texture& from, uint32_t fromLevel, const render::BlitRect& s, const Texture& to, uint32_t toLevel, const render::BlitRect& d, bool linear, uint32_t turn, uint32_t of,
           std::string* why) {
    const State state = stateOf(from, fromLevel, s, to, toLevel, d, linear, turn, of);
#ifdef ARCTURUS_ENGINE_RUST
    const Refusal r = checkRust(state);
#else
    const Refusal r = checkCpp(state);
#endif
    return r.what == Refusal::kNone || refusal::refuse(why, words(r, state, from.info().name, to.info().name));
}

}  // namespace arcturus::engine::copy_state

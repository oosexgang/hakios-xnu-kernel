// SPDX-License-Identifier: MIT
#include "core/draw_state.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "core/command.hpp"
#include "core/refusal.hpp"

namespace arcturus::engine::draw_state {
namespace {

uint64_t bitsOf(double d) {
    uint64_t u;
    memcpy(&u, &d, 8);
    return u;
}
double doubleOf(uint64_t u) {
    double d;
    memcpy(&d, &u, 8);
    return d;
}
// whether BYTES at AT, a multiple of EACH, are inside LENGTH
bool inside(uint64_t at, uint64_t each, uint64_t bytes, uint64_t length) { return at % each == 0 && at <= length && bytes <= length - at; }

}  // namespace

State stateOf(const Draw& d, uint32_t width, uint32_t height, bool hasStencil) {
    State s;
    s.viewport = d.viewport, s.scissor = d.scissor;
    s.bias[0] = d.bias.constant, s.bias[1] = d.bias.slope, s.bias[2] = d.bias.clamp;
    s.primitive = uint32_t(d.primitive);
    s.indicesAt = d.indexOffset, s.indicesLength = d.indexBuffer != nullptr ? d.indexBuffer->length() : 0;
    s.argumentsAt = d.indirectOffset, s.argumentsLength = d.indirect != nullptr ? d.indirect->length() : 0;
    s.countedAt = d.visibilityOffset, s.countedLength = d.visibility != nullptr ? d.visibility->length() : 0;
    s.width = width, s.height = height, s.count = d.vertexCount, s.instances = d.instanceCount;
    s.indexType = d.indexType, s.counting = d.visibilityMode, s.compare = d.depth.compare, s.cull = d.cullMode, s.winding = d.winding;
    s.is = (d.indexBuffer != nullptr ? State::kIndexed : 0) | (d.indirect != nullptr ? State::kIndirect : 0) | (d.visibility != nullptr ? State::kCounter : 0) |
           (d.stencil.enabled ? State::kStencil : 0) | (hasStencil ? State::kHasStencil : 0);
    for (uint32_t i = 0; i < 2; i++) {
        const StencilFace& f = i == 0 ? d.stencil.front : d.stencil.back;
        s.faces[i][0] = f.compare, s.faces[i][1] = f.stencilFail, s.faces[i][2] = f.depthFail, s.faces[i][3] = f.pass;
    }
    return s;
}

Refusal checkCpp(const State& s, Window* window) {
    using R = Refusal;
    if (s.compare > 7) return {R::kCompare, 0, {s.compare}};
    if ((s.is & State::kStencil) != 0) {
        if ((s.is & State::kHasStencil) == 0) return {R::kNoStencil};
        for (const uint32_t* f : s.faces) {
            if (f[0] > 7 || f[1] > 7 || f[2] > 7 || f[3] > 7) return {R::kFace, 0, {f[0], f[1], f[2], f[3]}};
        }
    }
    if (s.primitive > 4) return {R::kPrimitive, 0, {s.primitive}};
    const bool indexed = (s.is & State::kIndexed) != 0, indirect = (s.is & State::kIndirect) != 0;
    if (indirect) {
        const uint64_t words = indexed ? 5 : 4;
        if (!inside(s.argumentsAt, 4, 4 * words, s.argumentsLength)) return {R::kArguments, 0, {s.argumentsAt, s.argumentsLength, words}};
    } else if (s.count == 0) {
        return {R::kNoVertices};
    } else if (s.instances == 0) {
        return {R::kNoInstances};
    }
    if (s.counting > 2) return {R::kCounting, 0, {s.counting}};
    if (s.counting != 0) {
        if ((s.is & State::kCounter) == 0) return {R::kNoCounter};
        if (!inside(s.countedAt, 8, 8, s.countedLength)) return {R::kCounter, 0, {s.countedAt, s.countedLength}};
    }
    uint32_t size = 0;
    uint64_t held = 0;
    if (indexed) {
        if (s.indexType > 1) return {R::kIndexType, 0, {s.indexType}};
        size = s.indexType == 0 ? 2 : 4;
        if (!inside(s.indicesAt, size, 0, s.indicesLength)) return {R::kIndexOffset, 0, {s.indicesAt, size}};
        held = (s.indicesLength - s.indicesAt) / size;
        if (!indirect && s.count > held) return {R::kFewIndices, 0, {s.count, held}};
    }
    if (s.cull > 2 || s.winding > 1) return {R::kCull, 0, {s.cull, s.winding}};
    for (float f : s.bias) {
        if (!std::isfinite(f)) return {R::kBias};
    }
    const Viewport& v = s.viewport;
    for (double f : {v.x, v.y, v.width, v.height, v.znear, v.zfar}) {
        if (!std::isfinite(f)) return {R::kNotFinite};
    }
    if (!(v.width > 0.0) || !(v.height > 0.0)) return {R::kSides, 0, {bitsOf(v.width), bitsOf(v.height)}};
    // A viewport may reach past the target, as Metal's may (sokol's sgl sample draws through a 406 x 406 one into a 375 x 812
    // drawable): what falls outside is cut off. One that covers no pixel would need an empty scissor, which not every way has
    const double W = s.width, H = s.height;
    if (v.x >= W || v.y >= H || v.x + v.width <= 0.0 || v.y + v.height <= 0.0) {
        return {R::kOutside, 0, {bitsOf(v.x), bitsOf(v.y), bitsOf(v.width), bitsOf(v.height), s.width, s.height}};
    }
    Scissor sc = s.scissor;
    if (sc.width == 0) {
        sc = Scissor{0, 0, s.width, s.height};
    } else if (sc.height == 0) {
        return {R::kNoHeight, 0, {sc.width}};
    } else if (uint64_t(sc.x) + sc.width > s.width || uint64_t(sc.y) + sc.height > s.height) {
        return {R::kPastTarget, 0, {sc.x, sc.y, sc.width, sc.height, s.width, s.height}};
    }
    // (the pixels the viewport touches of the scissor)
    auto part = [](double from, double length, uint32_t at, uint32_t size, double most, uint32_t* to, uint32_t* covered) {
        const uint32_t end = std::min(at + size, uint32_t(std::ceil(std::min(most, from + length))));
        *to = std::max(at, uint32_t(std::max(0.0, from)));
        *covered = end > *to ? end - *to : 0;
    };
    Scissor drawn;
    part(v.x, v.width, sc.x, sc.width, W, &drawn.x, &drawn.width);
    part(v.y, v.height, sc.y, sc.height, H, &drawn.y, &drawn.height);
    *window = Window{sc, drawn, size, uint32_t(std::min<uint64_t>(held, 0xffffffff))};
    return {};
}

bool givesWhole(const Stage& s, uint32_t i) {
    for (uint32_t k = 0; k < s.numOutputs && k < kMaxStageOutputs; k++) {
        if (s.outputs[k].slot == kFragResultData0 + i) return s.outputs[k].element != kElemFloat;
    }
    return false;
}

Refusal blendCpp(const ColorBlend& b, bool floats, bool given, bool second) {
    using R = Refusal;
    // (the hardware takes the stage's word as the format says, so another class is no colour at all, and no error either)
    if (floats != given) return {R::kOther, 0, {given}};
    if (b.writeMask > 0xf) return {R::kWriteMask, 0, {b.writeMask}};
    if (!b.enabled) return {};
    if (!floats) return {R::kWholeNumbers};
    const uint32_t factors[4] = {b.srcRgb, b.dstRgb, b.srcAlpha, b.dstAlpha};
    for (uint32_t i = 0; i < 4; i++) {
        if (factors[i] > 18) return {R::kFactor, 0, {i, factors[i]}};
        if (factors[i] >= 15 && !second) return {R::kNoSecond, 0, {i, factors[i]}};   // (Source1Color and on: nothing to read)
    }
    for (uint32_t op : {b.rgbOp, b.alphaOp}) {
        if (op > 4) return {R::kOperation, 0, {op}};
    }
    return {};
}

std::string words(const Refusal& r, const char* format, const char* stage) {
    using refusal::n;
    using R = Refusal;
    const std::string a = n(r.n[0]), b = n(r.n[1]), c = n(r.n[2]), d = n(r.n[3]);
    static const char* const kWhich[4] = {"source RGB", "destination RGB", "source alpha", "destination alpha"};
    const std::string factor = std::string("the ") + kWhich[r.n[0] & 3] + " blend factor " + b;
    auto real = [&](uint32_t i) { return doubleOf(r.n[i]); };
    auto side = [&](uint32_t i) { return n(uint64_t(std::min(std::max(real(i), 0.0), 1e18))); };
    switch (r.what) {
    case R::kCompare: return "depth compare function " + a + ": MTLCompareFunction runs Never 0 to Always 7";
    case R::kNoStencil: return "a stencil test with no stencil attachment";
    case R::kFace: return "a stencil face of compare " + a + " and operations " + b + " / " + c + " / " + d + ": MTLCompareFunction and MTLStencilOperation run 0 to 7";
    case R::kPrimitive: return "primitive " + a + ": MTLPrimitiveType is Point (0), Line (1), LineStrip (2), Triangle (3) or TriangleStrip (4)";
    case R::kArguments: return "an indirect draw's arguments at " + a + " of a " + b + "-byte buffer: " + c + " words inside it, at a multiple of 4";
    case R::kNoVertices: return "a draw of 0 vertices";
    case R::kNoInstances: return "a draw of 0 instances";
    case R::kCounting: return "visibility result mode " + a + ": MTLVisibilityResultMode is Disabled (0), Boolean (1) or Counting (2)";
    case R::kNoCounter: return "a visibility result mode and no visibility result buffer in the pass";
    case R::kCounter: return "a visibility result at offset " + a + ": a multiple of 8 with its 8 bytes inside the " + b + "-byte buffer";
    case R::kIndexType: return "index type " + a + ": MTLIndexType is UInt16 (0) or UInt32 (1)";
    case R::kIndexOffset: return "an index buffer offset of " + a + ": a multiple of the index size (" + b + ") inside the buffer";
    case R::kFewIndices: return "a draw of " + a + " indices from an index buffer holding " + b + " past its offset";
    case R::kCull: return "cull mode " + a + ", winding " + b + ": MTLCullMode is 0 to 2, MTLWinding 0 or 1";
    case R::kBias: return "a depth bias that is not a finite number";
    case R::kNotFinite: return "a viewport with a non-finite value";
    case R::kSides: return "a viewport of " + side(0) + " x " + side(1) + " pixels: both sides must be positive";
    case R::kOutside:
        return "viewport (" + std::to_string(real(0)) + ", " + std::to_string(real(1)) + ", " + std::to_string(real(2)) + ", " + std::to_string(real(3)) +
               ") covers no pixel of the " + n(r.n[4]) + " x " + n(r.n[5]) + " target";
    case R::kNoHeight: return "a scissor of " + a + " x 0 pixels: an empty scissor draws nothing (width 0 means the whole target)";
    case R::kPastTarget: return "scissor (" + a + ", " + b + ", " + c + ", " + d + ") lies outside the " + n(r.n[4]) + " x " + n(r.n[5]) + " target";
    case R::kOther: return std::string(stage) + " returns " + (r.n[0] != 0 ? "floats" : "integers") + " into " + format + ", which holds " + (r.n[0] != 0 ? "integers" : "floats");
    case R::kWriteMask: return "a colour write mask of " + a + ": MTLColorWriteMask has the four bits Red 8, Green 4, Blue 2, Alpha 1";
    case R::kWholeNumbers: return std::string("blending into ") + format + ": an integer format has no blend (Metal refuses the pipeline too)";
    case R::kFactor: return factor + ": MTLBlendFactor runs 0 to 18";
    case R::kOperation: return "blend operation " + a + ": MTLBlendOperation runs Add 0 to Max 4";
    case R::kNoSecond: return factor + " reads a second source colour, and " + stage + " writes none ([[color(0), index(1)]])";
    default: return "a draw refused for no reason";
    }
}

#ifdef ARCTURUS_ENGINE_RUST
Refusal check(const State& s, Window* window) { return checkRust(s, window); }
Refusal blend(const ColorBlend& b, bool floats, bool given, bool second) { return blendRust(b, floats, given, second); }
#else
Refusal check(const State& s, Window* window) { return checkCpp(s, window); }
Refusal blend(const ColorBlend& b, bool floats, bool given, bool second) { return blendCpp(b, floats, given, second); }
#endif

}  // namespace arcturus::engine::draw_state

// What lies around a pass's draws: which attachments it has and whether they can be drawn into, the state a pass starts
// from, its Clears, its tail; and the 2D engine's own passes, a clear with no draw, a blit, a copy of bytes. A draw's
// packets are render.cpp's.
//
// SPDX-License-Identifier: MIT
#include "render_pass.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "arcturus-engine/command.hpp"
#include "colour.hpp"
#include "command_render.hpp"
#include "packets.hpp"
#include "refusal.hpp"

namespace arcturus::engine::render {

using namespace a6xx;
using namespace colour;
using namespace packets;
using refusal::n;
using refusal::refuse;

// The pass's window: the smallest of its colour attachments at their levels, as Metal's render target size is when they
// differ -- QuartzCore's variable blur draws into a 576 x 80 target beside a 1152 x 160 one it does not write. Each
// attachment keeps its own pitch and base; the window scissor keeps every write inside the smallest.
std::pair<uint32_t, uint32_t> windowOf(const RenderPass& pass) {
    uint32_t w = ~0u, h = ~0u;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture == nullptr || a.level >= a.texture->levels()) continue;
        const TextureLevel L = a.texture->level(a.level);
        w = std::min(w, L.width);
        h = std::min(h, L.height);
    }
    // a pass of depth alone (a shadow map's) is the depth attachment's size; beside colour it is the same size (checkTarget)
    if (pass.depth != nullptr) {
        w = std::min(w, pass.depth->level(pass.depthLevel).width);
        h = std::min(h, pass.depth->level(pass.depthLevel).height);
    }
    return {w, h};
}

// the first attachment the pass has, colour before depth: what a draw's defaults (viewport, the LRZ's format) take
const Texture* firstAttachment(const RenderPass& pass) {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (attachmentOf(pass, i).texture != nullptr) return attachmentOf(pass, i).texture;
    }
    return pass.depth;
}

// The colour targets and the pass's actions, for a draw and for a pass with no draw alike; the colour of a Clear is
// packed apart (clearWords), since only a Clear has one. Every attachment set is held to the same rules, and those past
// 0 to attachment 0's size: the window is one rectangle for all of them.
bool checkTarget(const RenderPass& pass, std::string* why) {
    if (firstAttachment(pass) == nullptr) {
        return refuse(why, "a render pass with no attachment at all: nothing to draw into");
    }
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture == nullptr) continue;
        const Texture& t = *a.texture;
        const FormatInfo& f = t.info();
        // (attachment 0's sentences are the ones a single target always had; a later one's name its index)
        // (made only for a refusal: three strings for each attachment were three allocations every draw)
        const auto which = [&] { return "colour attachment " + n(i); };
        const auto of = [&] { return i == 0 ? std::string() : " of " + which(); };
        const auto at = [&] { return i == 0 ? std::string() : which() + ": "; };
        if ((t.usage() & kTextureUsageRenderTarget) == 0) {
            return refuse(why, "the " + n(t.width()) + " x " + n(t.height()) + " " + f.name + " texture" + of() +
                                   " was made without render-target usage (MTLTextureUsageRenderTarget, 4); a draw needs it");
        }
        if (t.type() != TextureType::k2D && t.type() != TextureType::k2DMultisample && t.type() != TextureType::k2DArray && t.type() != TextureType::kCube &&
            t.type() != TextureType::k3D && t.type() != TextureType::kCubeArray) {
            return refuse(why, at() + "a colour attachment of texture type " + n(uint32_t(t.type())) +
                                   ": 2D (2), 2D multisample (4), a 2D array's layer (3), a cube's or cube array's face (5, 6) and a 3D texture's plane (7) are served");
        }
        // a slice of a 2D array, a cube (array) or a 3D texture (Texture::depth() counts them all: layers, faces, planes)
        const uint32_t slices = (t.type() == TextureType::k2DArray || t.type() == TextureType::kCube || t.type() == TextureType::kCubeArray ||
                                 t.type() == TextureType::k3D) ? t.depth() : 1;
        if (a.slice >= slices) {
            return refuse(why, at() + "slice " + n(a.slice) + " of a texture of " + n(slices));
        }
        if (!rbMrtPitchValid(uint32_t(t.bytesPerRow())) || t.buffer()->length() >= (1ull << 32)) {
            return refuse(why, at() + "the target's pitch of " + n(t.bytesPerRow()) + " bytes or its " + n(t.buffer()->length()) +
                                   " bytes do not fit RB_MRT_PITCH / RB_MRT_ARRAY_PITCH");
        }
        if (a.load != LoadAction::kLoad && a.load != LoadAction::kDontCare && a.load != LoadAction::kClear) {
            return refuse(why, at() + "load action " + n(uint32_t(a.load)) + ": MTLLoadAction is DontCare (0), Load (1) or Clear (2)");
        }
        // DontCare is served as a Store: in sysmem the RB writes the target's memory as it draws, and what DontCare
        // allows -- the contents undefined after the pass -- includes keeping them
        if (a.store != StoreAction::kStore && a.store != StoreAction::kDontCare) {
            return refuse(why, at() + "store action " + n(uint32_t(a.store)) + ": Store (1) and DontCare (0) are served");
        }
        if (f.depth) {
            return refuse(why, std::string("a ") + f.name + " texture as " + which() + ": a depth format is the depth attachment's");
        }
        if (a.level >= t.levels()) {
            return refuse(why, which() + " names mip level " + n(a.level) + " of a texture of " + n(t.levels()));
        }
        if (t.samples() != firstAttachment(pass)->samples()) {
            return refuse(why, which() + " has " + n(t.samples()) + " sample(s) beside another attachment's " + n(firstAttachment(pass)->samples()) +
                                   ": a pass's attachments share one sample count");
        }
        // (attachments of different sizes are Metal's to allow: the window is the smallest of them, windowOf below)
    }
    if (pass.depth != nullptr) {
        const Texture& d = *pass.depth;
        if (!d.info().depth) {
            return refuse(why, std::string("a ") + d.info().name + " texture as the depth attachment: Depth32Float (252) is served");
        }
        if (d.samples() != firstAttachment(pass)->samples()) {
            return refuse(why, "a depth attachment of " + n(d.samples()) + " sample(s) beside colour of " + n(firstAttachment(pass)->samples()) +
                                   ": a pass's attachments share one sample count");
        }
        if ((d.usage() & kTextureUsageRenderTarget) == 0) {
            return refuse(why, "the depth texture was made without render-target usage (MTLTextureUsageRenderTarget, 4)");
        }
        const Attachment c = attachmentOf(pass, 0).texture != nullptr ? attachmentOf(pass, 0) : Attachment{nullptr, 0, LoadAction::kLoad, StoreAction::kStore, nullptr, 0};
        if (pass.depthLevel >= d.levels()) {
            return refuse(why, "the depth attachment names mip level " + n(pass.depthLevel) + " of a texture of " + n(d.levels()));
        }
        if (pass.stencil != nullptr && pass.depthLevel != 0) {
            return refuse(why, "a stencil attachment at mip level " + n(pass.depthLevel) + ": a depth-stencil texture's S8 plane is laid out for level 0 "
                               "alone (texture.cpp, textureBytes)");
        }
        const TextureLevel DL = d.level(pass.depthLevel);
        // a depth larger than the colour is drawn in the colour's window (windowOf: the smallest attachment): Metal's
        // validation asks for one size, and sokol hands Apple's Metal a level-0 depth beside a smaller colour level
        // (its depth attachment never names a level), which Apple's GPUs draw. A smaller depth would leave pixels of
        // the window without one.
        if (c.texture != nullptr && (DL.width < c.texture->level(c.level).width || DL.height < c.texture->level(c.level).height)) {
            return refuse(why, "a " + n(DL.width) + " x " + n(DL.height) + " depth attachment (level " + n(pass.depthLevel) + ") beside a " +
                                   n(c.texture->level(c.level).width) + " x " + n(c.texture->level(c.level).height) + " colour attachment (level " + n(c.level) +
                                   "): a depth attachment smaller than the colour leaves pixels without one");
        }
        if ((d.bytesPerRow() >> A6XX_RB_DEPTH_BUFFER_PITCH__SCALE) > A6XX_RB_DEPTH_BUFFER_PITCH__MASK || d.buffer()->length() >= (1ull << 32)) {
            return refuse(why, "the depth texture's pitch of " + n(d.bytesPerRow()) + " bytes or its " + n(d.buffer()->length()) +
                                   " bytes do not fit RB_DEPTH_BUFFER_PITCH / ARRAY_PITCH");
        }
        // (a depth array's layer, one of its own; anything else has the one)
        const uint32_t depthLayers = d.type() == TextureType::k2DArray ? d.depth() : 1;
        if (pass.depthSlice >= depthLayers) {
            return refuse(why, "depth slice " + n(pass.depthSlice) + " of a depth texture of " + n(depthLayers) + " layer(s)");
        }
        if (pass.depthLoad != LoadAction::kLoad && pass.depthLoad != LoadAction::kDontCare && pass.depthLoad != LoadAction::kClear) {
            return refuse(why, "depth load action " + n(uint32_t(pass.depthLoad)) + ": MTLLoadAction is DontCare (0), Load (1) or Clear (2)");
        }
        if (pass.depthStore != StoreAction::kStore && pass.depthStore != StoreAction::kDontCare) {
            return refuse(why, "depth store action " + n(uint32_t(pass.depthStore)) + ": DontCare (0) and Store (1) are served");
        }
        if (pass.depthLoad == LoadAction::kClear && !(pass.clearDepth >= 0.0 && pass.clearDepth <= 1.0)) {
            return refuse(why, "a clear depth of " + std::to_string(pass.clearDepth) + ": Metal's clearDepth is 0 to 1");
        }
    }
    if (pass.stencil != nullptr) {
        if (pass.stencil != pass.depth || !pass.stencil->info().stencil) {
            return refuse(why, "a stencil attachment that is not the depth attachment's own Depth32Float_Stencil8 texture: the S8 plane of that one texture is what is served");
        }
        if (pass.stencilLoad != LoadAction::kLoad && pass.stencilLoad != LoadAction::kDontCare && pass.stencilLoad != LoadAction::kClear) {
            return refuse(why, "stencil load action " + n(uint32_t(pass.stencilLoad)) + ": MTLLoadAction is DontCare (0), Load (1) or Clear (2)");
        }
        if (pass.stencilStore != StoreAction::kStore && pass.stencilStore != StoreAction::kDontCare) {
            return refuse(why, "stencil store action " + n(uint32_t(pass.stencilStore)) + ": DontCare (0) and Store (1) are served");
        }
    }
    return true;
}

namespace {

// What the 2D engine works in between reading a format and writing it (turnip's format_to_ifmt, tu_clear_blit.cc: the size
// of the red channel, and whether it is an integer), and how a format's channels hold a colour.
struct Between {
    uint32_t ifmt;
    uint32_t channels;
    enum Holds : uint8_t { kUnorm, kSnorm, kFloat, kUint, kSint } holds;
    uint8_t bits;   // a channel's; of the red one, where they differ
};
bool betweenOf(const FormatInfo& f, Between* out) {
    using B = Between;
    switch (f.fmt6) {
    // (5- and 6-bit channels go through the 8-bit unorm too)
    case FMT6_A8_UNORM: case FMT6_8_8_8_8_UNORM: case FMT6_5_5_5_1_UNORM: *out = {R2D_UNORM8, 4, B::kUnorm, 8}; return true;
    case FMT6_8_UNORM: *out = {R2D_UNORM8, 1, B::kUnorm, 8}; return true;
    case FMT6_8_8_UNORM: *out = {R2D_UNORM8, 2, B::kUnorm, 8}; return true;
    case FMT6_5_6_5_UNORM: *out = {R2D_UNORM8, 3, B::kUnorm, 8}; return true;
    case FMT6_8_SNORM: *out = {R2D_UNORM8, 1, B::kSnorm, 8}; return true;
    case FMT6_8_8_SNORM: *out = {R2D_UNORM8, 2, B::kSnorm, 8}; return true;
    case FMT6_8_8_8_8_SNORM: *out = {R2D_UNORM8, 4, B::kSnorm, 8}; return true;
    // (10- and 11-bit ones through the 16-bit float)
    case FMT6_16_FLOAT: *out = {R2D_FLOAT16, 1, B::kFloat, 16}; return true;
    case FMT6_16_16_FLOAT: *out = {R2D_FLOAT16, 2, B::kFloat, 16}; return true;
    case FMT6_16_16_16_16_FLOAT: case FMT6_10_10_10_2_UNORM: *out = {R2D_FLOAT16, 4, B::kFloat, 16}; return true;
    case FMT6_11_11_10_FLOAT: *out = {R2D_FLOAT16, 3, B::kFloat, 16}; return true;
    // (16-bit unorm and snorm through the 32-bit float, which holds every value of theirs)
    case FMT6_32_FLOAT: case FMT6_16_UNORM: case FMT6_16_SNORM: *out = {R2D_FLOAT32, 1, B::kFloat, 32}; return true;
    case FMT6_32_32_FLOAT: case FMT6_16_16_UNORM: case FMT6_16_16_SNORM: *out = {R2D_FLOAT32, 2, B::kFloat, 32}; return true;
    case FMT6_32_32_32_32_FLOAT: case FMT6_16_16_16_16_UNORM: case FMT6_16_16_16_16_SNORM: *out = {R2D_FLOAT32, 4, B::kFloat, 32}; return true;
    case FMT6_8_UINT: *out = {R2D_INT8, 1, B::kUint, 8}; return true;
    case FMT6_8_8_UINT: *out = {R2D_INT8, 2, B::kUint, 8}; return true;
    case FMT6_8_8_8_8_UINT: *out = {R2D_INT8, 4, B::kUint, 8}; return true;
    case FMT6_16_UINT: *out = {R2D_INT16, 1, B::kUint, 16}; return true;
    case FMT6_16_16_UINT: *out = {R2D_INT16, 2, B::kUint, 16}; return true;
    case FMT6_16_16_16_16_UINT: *out = {R2D_INT16, 4, B::kUint, 16}; return true;
    case FMT6_32_UINT: *out = {R2D_INT32, 1, B::kUint, 32}; return true;
    case FMT6_32_32_UINT: *out = {R2D_INT32, 2, B::kUint, 32}; return true;
    case FMT6_32_32_32_32_UINT: *out = {R2D_INT32, 4, B::kUint, 32}; return true;
    case FMT6_8_SINT: *out = {R2D_INT8, 1, B::kSint, 8}; return true;
    case FMT6_8_8_SINT: *out = {R2D_INT8, 2, B::kSint, 8}; return true;
    case FMT6_8_8_8_8_SINT: *out = {R2D_INT8, 4, B::kSint, 8}; return true;
    case FMT6_16_SINT: *out = {R2D_INT16, 1, B::kSint, 16}; return true;
    case FMT6_16_16_SINT: *out = {R2D_INT16, 2, B::kSint, 16}; return true;
    case FMT6_16_16_16_16_SINT: *out = {R2D_INT16, 4, B::kSint, 16}; return true;
    case FMT6_32_SINT: *out = {R2D_INT32, 1, B::kSint, 32}; return true;
    case FMT6_32_32_SINT: *out = {R2D_INT32, 2, B::kSint, 32}; return true;
    case FMT6_32_32_32_32_SINT: *out = {R2D_INT32, 4, B::kSint, 32}; return true;
    default: return false;
    }
}

// whether a copy of F, pixel for pixel, was seen to move its bits when the engine is told what it is; the others go as
// a format of their size
bool movesBitsAsThemselves(const FormatInfo& f) {
    switch (f.fmt6) {
    case FMT6_A8_UNORM: case FMT6_8_UNORM: case FMT6_8_8_UNORM: case FMT6_8_8_8_8_UNORM: case FMT6_5_6_5_UNORM: case FMT6_5_5_5_1_UNORM:
    case FMT6_16_FLOAT: case FMT6_16_16_FLOAT: case FMT6_16_16_16_16_FLOAT: case FMT6_11_11_10_FLOAT: case FMT6_10_10_10_2_UNORM:
    case FMT6_32_FLOAT: case FMT6_32_32_FLOAT: case FMT6_32_32_32_32_FLOAT: case FMT6_32_UINT: case FMT6_32_32_32_32_UINT: return true;
    default: return false;
    }
}

bool clearWords(const FormatInfo& f, const double colour[4], ClearWords* out, std::string* why) {
    for (int i = 0; i < 4; i++) {
        if (!std::isfinite(colour[i])) {
            return refuse(why, std::string("a clear colour with a non-finite channel (") + "channel " + n(uint32_t(i)) + ") into " + f.name);
        }
    }
    *out = ClearWords{};
    Between b;
    if (!betweenOf(f, &b)) return refuse(why, std::string("a Clear of ") + f.name + ": the 2D engine's intermediate format for it is not worked out here");
    out->ifmt = f.srgb ? uint32_t(R2D_UNORM8_SRGB) : b.ifmt;
    // (A8's one channel is alpha, its swizzle 0, 0, 0, X: r2d_clear_value fills only the channels a swizzle names)
    for (uint32_t i = f.fmt6 == FMT6_A8_UNORM ? 3 : 0; i < b.channels; i++) {
        const float v = float(colour[i]);
        switch (b.holds) {
        case Between::kUnorm: out->value[i] = unorm8Of(f.srgb && i < 3 ? linearToSrgb(v) : v); break;
        case Between::kSnorm: out->value[i] = snorm8Of(v); break;
        case Between::kFloat: out->value[i] = b.ifmt == R2D_FLOAT16 ? halfOf(v) : fui(v); break;
        case Between::kUint: case Between::kSint: {
            const bool sign = b.holds == Between::kSint;
            const double c = colour[i], least = sign ? -std::ldexp(1.0, b.bits - 1) : 0.0, most = std::ldexp(1.0, b.bits - (sign ? 1 : 0)) - 1.0;
            if (c < least || c > most || c != std::floor(c)) {
                return refuse(why, "a clear colour of " + std::to_string(c) + " in channel " + n(i) + " of " + f.name + ": an integer target takes whole numbers " +
                                       std::to_string(int64_t(least)) + " to " + std::to_string(int64_t(most)));
            }
            out->value[i] = uint32_t(int64_t(c));
            break;
        }
        }
    }
    return true;
}

// The fill itself, between the pass begin and the draw state (clear_sysmem_attachment, tu_clear_blit.cc:4402-4444,
// with r2d_setup_common :455-521, r2d_coords :145-163, r2d_clear_value, r2d_dst :396-413, r2d_run :551-570): the
// render area is the whole target, as a Metal Clear covers the attachment whatever the scissor. Then what
// tu_clear_sysmem_attachment does after it (:4480-4489): the colour CCU cleaned (PC_CCU_FLUSH_COLOR_TS in the
// 4-word form, waited for, as the tail does it) and invalidated, a WFI -- so that the draw's colour writes, which go
// through the same CCU, start after the fill landed.
void fillStream(pm4::Stream& stream, const Texture& target, const ClearWords& c, a6xx_tile_mode tile, uint32_t level = 0, uint32_t slice = 0) {
    const FormatInfo& f = target.info();
    const TextureLevel L = target.level(level);
    // (a multisample target is filled as the wider texture its memory is: every sample of every pixel the colour. A tiled
    // one -- a multisample depth -- whole rows of its pitch and its rows to 16: the fill is one value, so covering every
    // byte of the layout is right however its tiles order the samples)
    const bool wholeLayout = tile != TILE6_LINEAR && target.samples() > 1;
    const uint32_t W = wholeLayout ? uint32_t(L.pitch / f.bytesPerPixel) : L.width * target.samples();
    const uint32_t H = wholeLayout ? (L.height + 15) / 16 * 16 : L.height;
    const uint64_t at = target.levelAddress(level) + (slice != 0 ? uint64_t(slice) * target.sliceBytes() : 0);
    const uint32_t blit = rb2dBlitCntlClear(colorFmt(f), c.ifmt);
    reg(stream, REG_A6XX_RB_2D_UNKNOWN_8C01, 0);
    reg(stream, REG_A6XX_RB_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_GRAS_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_SP_2D_DST_FORMAT, sp2dDstFormat(colorFmt(f), f.element == kElemInt, f.element == kElemUint, f.srgb));
    regs(stream, REG_A6XX_GRAS_2D_DST_TL, {regXY(0, 0), regXY(W - 1, H - 1)});
    regs(stream, REG_A6XX_RB_2D_SRC_SOLID_C0, {c.value[0], c.value[1], c.value[2], c.value[3]});
    if (target.compressed()) {
        // a UBWC target filled as turnip clears one in sysmem (clear_sysmem_attachment through r2d_dst, tu_clear_blit.cc:
        // 396-413, over fdl6_view_init's RB_2D_DST_INFO): TILE6_3, WZYX, FLAGS, and its flag buffer, which the 2D engine
        // writes with the data
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(colorFmt(f), TILE6_3, WZYX, f.srgb) | A6XX_RB_2D_DST_INFO_FLAGS, uint32_t(at), uint32_t(at >> 32),
                                                A6XX_RB_2D_DST_PITCH(uint32_t(L.pitch))});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {uint32_t(target.flagAddress()), uint32_t(target.flagAddress() >> 32), A6XX_RB_2D_DST_FLAGS_PITCH(target.flagPitch())});
    } else {
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(colorFmt(f), tile, f.swap, f.srgb), uint32_t(at), uint32_t(at >> 32), A6XX_RB_2D_DST_PITCH(uint32_t(L.pitch))});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {0, 0, 0});
    }
    command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
}

void clearStream(pm4::Stream& stream, const Texture& target, const ClearWords& c, uint64_t ts, uint32_t level = 0, uint32_t slice = 0) {
    fillStream(stream, target, c, TILE6_LINEAR, level, slice);
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, ts, kClearFlushValue, false);
    waitForWord(stream, ts, kClearFlushValue);
    event(stream, PC_CCU_INVALIDATE_COLOR);
    stream.waitForIdle();
}

// A depth Clear: the same fill into the depth texture as Z32_FLOAT is cleared (r2d_clear_value's R2D_FLOAT32 branch:
// the depth's float bits in SOLID_C0; the 2D engine sees FMT6_32_FLOAT, TILE6_3 as the image is laid out), then what
// tu_clear_sysmem_attachment does after a depth clear (tu_clear_blit.cc:4480-4483): the colour CCU cleaned -- the 2D
// engine writes through it -- and the depth CCU cleaned and invalidated, so the draw's depth test reads the fill
void depthClearStream(pm4::Stream& stream, const Texture& depth, double clearDepth, uint64_t table, uint32_t level = 0, uint32_t slice = 0) {
    ClearWords c{};
    c.ifmt = R2D_FLOAT32;
    c.value[0] = fui(float(clearDepth));
    fillStream(stream, depth, c, TILE6_3, level, slice);
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableDepthClearFlushAt, kDepthClearFlushValue, false);
    waitForWord(stream, table + kTableDepthClearFlushAt, kDepthClearFlushValue);
    eventTimestamp(stream, PC_CCU_FLUSH_DEPTH_TS, table + kTableDepthClearDepthFlushAt, kDepthClearDepthFlushValue, false);
    waitForWord(stream, table + kTableDepthClearDepthFlushAt, kDepthClearDepthFlushValue);
    event(stream, PC_CCU_INVALIDATE_DEPTH);
    stream.waitForIdle();
}

// A stencil Clear: the S8 plane filled as an 8-bit integer image (r2d_clear_value's S8_UINT branch: the value in
// SOLID_C0, FMT6_8_UINT through R2D_INT8, TILE6_3 as the plane is laid out), then the colour CCU and the depth CCU
// cleaned -- the depth CCU holds stencil -- and the depth one invalidated, as depthClearStream does
void stencilClearStream(pm4::Stream& stream, const Texture& t, uint32_t value, uint64_t table) {
    // (a multisample plane is filled whole, as fillStream fills a multisample depth: every byte of its pitch, its rows to 16
    // -- one value, so however its tiles order the samples)
    const bool whole = t.samples() > 1;
    const uint32_t W = whole ? uint32_t(t.stencilPitch()) : t.width(), H = whole ? (t.height() + 15) / 16 * 16 : t.height();
    const uint32_t blit = rb2dBlitCntlClear(FMT6_8_UINT, R2D_INT8);
    const uint64_t at = t.gpuAddress() + t.stencilOffset();
    reg(stream, REG_A6XX_RB_2D_UNKNOWN_8C01, 0);
    reg(stream, REG_A6XX_RB_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_GRAS_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_SP_2D_DST_FORMAT, sp2dDstFormat(FMT6_8_UINT, false, true, false));
    regs(stream, REG_A6XX_GRAS_2D_DST_TL, {regXY(0, 0), regXY(W - 1, H - 1)});
    regs(stream, REG_A6XX_RB_2D_SRC_SOLID_C0, {value & 0xffu, 0, 0, 0});
    regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(FMT6_8_UINT, TILE6_3, WZYX, false), uint32_t(at), uint32_t(at >> 32), A6XX_RB_2D_DST_PITCH(uint32_t(t.stencilPitch()))});
    regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {0, 0, 0});
    command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableStencilClearFlushAt, kStencilClearFlushValue, false);
    waitForWord(stream, table + kTableStencilClearFlushAt, kStencilClearFlushValue);
    eventTimestamp(stream, PC_CCU_FLUSH_DEPTH_TS, table + kTableStencilClearDepthFlushAt, kStencilClearDepthFlushValue, false);
    waitForWord(stream, table + kTableStencilClearDepthFlushAt, kStencilClearDepthFlushValue);
    event(stream, PC_CCU_INVALIDATE_DEPTH);
    stream.waitForIdle();
}

// the table word attachment I's Clear waits on (render.hpp: kTableMoreClearFlushAt says why each has its own)
uint64_t clearFlushAt(uint64_t table, uint32_t i) { return table + (i == 0 ? kTableClearFlushAt : kTableMoreClearFlushAt + 4 * (i - 1)); }

bool anyColorClear(const RenderPass& pass) {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture != nullptr && a.load == LoadAction::kClear) return true;
    }
    return false;
}

}  // namespace

// the depth attachment's Clear and the stencil attachment's, each when asked for (tu_clear_sysmem_attachment, each aspect in turn)
// (SKIP's bits kGmemClearDepthBit and kGmemClearStencilBit: cleared in the tiles instead, encodeGmem)
void zsClears(pm4::Stream& stream, const RenderPass& pass, uint64_t table, uint32_t skip) {
    if (pass.depth != nullptr && pass.depthLoad == LoadAction::kClear && !((skip >> kGmemClearDepthBit) & 1)) {
        depthClearStream(stream, *pass.depth, pass.clearDepth, table, pass.depthLevel, pass.depthSlice);
    }
    if (pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear && !((skip >> kGmemClearStencilBit) & 1)) {
        stencilClearStream(stream, *pass.stencil, pass.clearStencil, table);
    }
}

// the Clear words of every set attachment that asks for a Clear (the rest left zero)
bool clearsOf(const RenderPass& pass, ClearWords out[kMaxColorOutputs], std::string* why) {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        out[i] = ClearWords{};
        if (a.texture != nullptr && a.load == LoadAction::kClear && !clearWords(a.texture->info(), a.clearColor, &out[i], why)) {
            return i == 0 ? false : refuse(why, "colour attachment " + n(i) + ": " + *why);
        }
    }
    return true;
}

// the fills, attachment by attachment as turnip clears them (tu_clear_sysmem_attachment per attachment), each waited for
// on its own word
void clearAll(pm4::Stream& stream, const RenderPass& pass, const ClearWords c[kMaxColorOutputs], uint64_t table, uint32_t skip) {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture != nullptr && a.load == LoadAction::kClear && !((skip >> i) & 1)) clearStream(stream, *a.texture, c[i], clearFlushAt(table, i), a.level, a.slice);
    }
}

// the table's words the stream addresses, zeroed before the GPU sees them
void tableStart(uint8_t* tableCpu) {
    memset(tableCpu + kTableTimestampsAt, 0, kTableZeroedBytes);   // the tail's and the clears' values: 0 until the events write them
    writeBorderColors(tableCpu + kTableBorderColorAt);     // the entries a sampler's BCOLOR names (the batch start points the TP here)
    memset(tableCpu + kTableHoleAt, 0, 64);
}

// steps 1 to 3 of a pass: the batch start, the CCU set to sysmem, the pass begin -- what a draw and a Clear without a
// draw both need before the 2D engine or the 3D pipe writes the target
void passStart(pm4::Stream& stream, uint32_t W, uint32_t H, uint64_t table, const Options& o) {
    // 1. batch start: fd6_emit_restore (fd6_emit.cc:1090-1160) with turnip's tu6_init_hw as the second witness
    // (tu_cmd_buffer.cc:1584-1660): CP_SET_MODE 0; the three invalidates (fd6_cache_inv, fd6_emit.h:271-276; turnip's A6XX
    // path has CACHE_INVALIDATE alone, the kernel already emits both CCU invalidates per submit); HLSQ_INVALIDATE_CMD;
    // a WFI; the static tables a6xx.hpp documents, in Gallium's order; CP_SET_DRAW_STATE disable-all (no state
    // group is left pending by a previous owner of the GPU, and r3d needs none active: tu_clear_blit.cc:3960-3967); the
    // 32 VFD_FETCH sizes zeroed so a stale BASE is never fetched; the two border colour bases at the table's zero entry.
    // Where the two witnesses' tables differ the table keeps fd6's (SP_FLOAT_CNTL F16_NO_INF, GRAS_UNKNOWN_8110 2);
    // both are --bisect items the lead must run.
    if (o.batchStart && !o.batchQuick) {
        command1(stream, CP_SET_MODE, 0);
        event(stream, PC_CCU_INVALIDATE_COLOR);
        event(stream, PC_CCU_INVALIDATE_DEPTH);
        event(stream, CACHE_INVALIDATE);
        reg(stream, REG_A6XX_HLSQ_INVALIDATE_CMD, hlsqInvalidateCmdAll());
        stream.waitForIdle();
        for (const RegWrite& w : kStaticState) reg(stream, w.reg, w.value);
        {
            uint32_t w[3] = {setDrawState0(0, CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS, 0), 0, 0};
            stream.packet(CP_SET_DRAW_STATE, w, 3);
        }
        for (const RegWrite& w : kStaticStateAfterDrawState) reg(stream, w.reg, w.value);
        for (uint32_t i = 0; i < kVfdFetchCount; i++) reg(stream, vfdFetchSize(i), 0);
        reg64(stream, REG_A6XX_SP_TP_BORDER_COLOR_BASE_ADDR, table + kTableBorderColorAt);
        reg64(stream, REG_A6XX_SP_PS_TP_BORDER_COLOR_BASE_ADDR, table + kTableBorderColorAt);
        for (const RegWrite& w : kStaticStateTail) reg(stream, w.reg, w.value);
    } else if (o.batchStart && o.batchQuick) {
        event(stream, PC_CCU_INVALIDATE_COLOR);
        event(stream, PC_CCU_INVALIDATE_DEPTH);
        event(stream, CACHE_INVALIDATE);
    }
    // 2. RB_CCU_CNTL for sysmem after a WFI ("isn't pipelined", tu_cmd_buffer.cc:373-377; fd6_emit.cc:828 "early a6xx
    // needed this"): 0x10000000 in both witnesses (rbCcuCntlSysmem); bit 2, CONCURRENT_RESOLVE, is what darwin's kernel
    // wrote at boot (darwin.adreno.c:2904) and Mesa never sets for this chip -- the switch is the bisect's
    if (o.ccuCntl) {
        stream.waitForIdle();
        reg(stream, REG_A6XX_RB_CCU_CNTL, rbCcuCntlSysmem() | (o.ccuConcurrentResolve ? A6XX_RB_CCU_CNTL_CONCURRENT_RESOLVE : 0u));
    }
    // fd6's LRZ_FLUSH at the start of a sysmem pass (fd6_gmem.cc:2001); turnip has none here. Under lrzOff with the LRZ
    // registers below, since it is the LRZ it flushes
    if (o.lrzOff) {
        event(stream, LRZ_FLUSH);
    }
    // 3. pass begin (tu6_sysmem_render_begin, tu_cmd_buffer.cc:2093-2142; fd6_emit_sysmem_prep, fd6_gmem.cc:2020-2056):
    // the window scissor is the whole target (BR inclusive: tu6_emit_window_scissor :736-747), GRAS_2D_RESOLVE_CNTL_1/2
    // beside it (:745-746), the four A6XX window offsets 0 (set_window_offset, fd6_gmem.cc:1223-1235; turnip's
    // A7XX_SP_PS_2D_WINDOW_OFFSET is not copied), GRAS/RB_BIN_CONTROL with BUFFERS_IN_SYSMEM and no bins (0x00c00000 as
    // fd6 and r3d; 0x03c00000 with turnip's LRZ feedback mask under binControlLrzFeedback), RB_BIN_CONTROL2 0, the
    // RM6_DIRECT_RENDER marker, CP_SKIP_IB2_ENABLE_GLOBAL 0, CP_SET_VISIBILITY_OVERRIDE 1 (what makes a draw without a
    // visibility stream legal), CP_SET_MODE 0. VPC_SO_DISABLE stays at the static table's 1 (turnip's; fd6 writes 0
    // here, fd6_gmem.cc:2053): not switchable in render::Options, named for the lead.
    if (o.passBegin) {
        regs(stream, REG_A6XX_GRAS_SC_WINDOW_SCISSOR_TL, {regXY(0, 0), regXY(W - 1, H - 1)});
        regs(stream, REG_A6XX_GRAS_2D_RESOLVE_CNTL_1, {regXY(0, 0), regXY(W - 1, H - 1)});
        reg(stream, REG_A6XX_RB_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_RB_WINDOW_OFFSET2, regXY(0, 0));
        reg(stream, REG_A6XX_SP_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_SP_TP_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_GRAS_BIN_CONTROL, binControlSysmem(o.binControlLrzFeedback));
        reg(stream, REG_A6XX_RB_BIN_CONTROL, binControlSysmem(o.binControlLrzFeedback));
        reg(stream, REG_A6XX_RB_BIN_CONTROL2, 0);
    }
    if (o.marker) {
        command1(stream, CP_SET_MARKER, setMarker0(RM6_DIRECT_RENDER));
    }
    if (o.passBegin) {
        command1(stream, CP_SKIP_IB2_ENABLE_GLOBAL, 0);
        command1(stream, CP_SET_VISIBILITY_OVERRIDE, 1);
        command1(stream, CP_SET_MODE, 0);
    }
}

void seedBatchStaticRegs(CommandBuffer::RegShadow& regs, const Options& o) {
    if (o.batchStart && o.batchQuick) {
        // CP_SET_DRAW_STATE in batchStart clears RegShadow after kStaticState; only the writes after it remain in regs.
        for (const RegWrite& w : kStaticStateAfterDrawState) regs.hold(w.reg, w.value);
        for (uint32_t i = 0; i < kVfdFetchCount; i++) regs.hold(vfdFetchSize(i), 0);
        for (const RegWrite& w : kStaticStateTail) regs.hold(w.reg, w.value);
    }
    if (!o.ccuCntl) {
        regs.hold(REG_A6XX_RB_CCU_CNTL, rbCcuCntlSysmem() | (o.ccuConcurrentResolve ? A6XX_RB_CCU_CNTL_CONCURRENT_RESOLVE : 0u));
    }
}

void passTail(pm4::Stream& stream, uint64_t table, const Options& o, bool depth) {
    // 19. the tail: a WFI (as compute's), then what puts the colour in memory -- PC_CCU_FLUSH_COLOR_TS as a 4-word event
    // writing 1 (turnip's form, tu_cmd_buffer.cc:48-70, with a value where turnip writes a dummy) and a wait for it
    // (neither witness waits: both let the kernel's fence follow; the kernel's own fence here has no CCU flush,
    // darwin.adreno.c:3496-3516, so the wait is cheap insurance); LRZ_FLUSH as both witnesses end a pass (tu_lrz.cc:465,
    // fd6_gmem.cc:2114); RB_DONE_TS only under tailRbDone (in neither witness's render end); CACHE_FLUSH_TS writing 2 and
    // CP_WAIT_MEM_GTE for it, compute's measured tail
    stream.waitForIdle();
    {
        const uint64_t ts = table + kTableTimestampsAt;
        if (o.tailCcuFlush) {
            eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, ts, 1, o.tailTimestampBit);
            waitForWord(stream, ts, 1);
        }
        // with a depth attachment its CCU too (tu6_emit_flushes' FD_CCU_CLEAN_DEPTH, the 4-word PC_CCU_FLUSH_DEPTH_TS on
        // A6XX): every draw is a pass of its own here, so the next draw's depth test must find this one's depth in memory
        if (depth && o.tailDepthFlush) {
            eventTimestamp(stream, PC_CCU_FLUSH_DEPTH_TS, table + kTableDepthFlushAt, kDepthFlushValue, false);
            waitForWord(stream, table + kTableDepthFlushAt, kDepthFlushValue);
        }
        if (o.tailLrzFlush) {
            event(stream, LRZ_FLUSH);
        }
        if (o.tailRbDone) {
            eventTimestamp(stream, RB_DONE_TS, ts + 8, 3, o.tailTimestampBit);
            waitForWord(stream, ts + 8, 3);
        }
        if (o.tailCacheFlush) {
            eventTimestamp(stream, CACHE_FLUSH_TS, ts + 4, 2, o.tailTimestampBit);
            waitForWordAtLeast(stream, ts + 4, 2);
        }
    }
}

bool encodeBegin(pm4::Stream& stream, const RenderPass& pass, uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o, uint32_t skipClears) {
    if (!checkTarget(pass, why)) {
        return false;
    }
    ClearWords clears[kMaxColorOutputs];
    if (!clearsOf(pass, clears, why)) {
        return false;
    }
    tableStart(tableCpu);
    passStart(stream, windowOf(pass).first, windowOf(pass).second, table, o);
    clearAll(stream, pass, clears, table, skipClears);
    zsClears(stream, pass, table, skipClears);
    return true;
}

void encodeEnd(pm4::Stream& stream, const RenderPass& pass, uint64_t table, const Options& o) { passTail(stream, table, o, pass.depth != nullptr); }

void flushCcu(pm4::Stream& stream, uint64_t table, bool cacheFlush) {
    stream.waitForIdle();
    const uint64_t ts = table + kTableTimestampsAt;
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, ts, 1, false);
    waitForWord(stream, ts, 1);
    if (cacheFlush) {
        eventTimestamp(stream, CACHE_FLUSH_TS, ts + 4, 2, false);
        waitForWordAtLeast(stream, ts + 4, 2);
    } else {
        event(stream, CACHE_INVALIDATE);
    }
}

bool encodeClear(pm4::Stream& stream, const RenderPass& pass, uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o) {
    if (!checkTarget(pass, why)) {
        return false;
    }
    const bool depthClear = (pass.depth != nullptr && pass.depthLoad == LoadAction::kClear) || (pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear);
    if (!anyColorClear(pass) && !depthClear) {
        return refuse(why, "a pass without a draw and with load action " + n(uint32_t(pass.load)) + ": only a Clear writes anything then");
    }
    ClearWords clears[kMaxColorOutputs];
    if (!clearsOf(pass, clears, why)) {
        return false;
    }
    tableStart(tableCpu);
    passStart(stream, windowOf(pass).first, windowOf(pass).second, table, o);
    clearAll(stream, pass, clears, table);
    zsClears(stream, pass, table);
    passTail(stream, table, o, pass.depth != nullptr);
    return true;
}

uint32_t halfBitsOf(float f) { return halfOf(f); }

bool encodeBlit(pm4::Stream& stream, const Texture& src, uint32_t srcLevel, BlitRect s, const Texture& dst, uint32_t dstLevel, BlitRect d, bool linear,
                uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o) {
    const FormatInfo &sf = src.info(), &df = dst.info();
    if (sf.depth || df.depth) {
        return refuse(why, std::string("a copy of a ") + (sf.depth ? sf.name : df.name) + " texture: a depth texture is tiled, the 2D copy is written for linear ones");
    }
    // A compressed texture on either side (UBWC, read and written by the 2D engine through its flag buffer as turnip's
    // r2d_src and r2d_dst do over a UBWC view): a copy of its own format, pixel for pixel, of its one level -- or a
    // multisample attachment's resolve into one, which turnip's resolve_sysmem sends through the same r2d_dst. A scale, a
    // filter or a turn into or out of one is nothing anything here asks for, and is refused rather than sent unmeasured
    if ((src.compressed() || dst.compressed()) &&
        (sf.fmt6 != df.fmt6 || sf.swap != df.swap || srcLevel != 0 || dstLevel != 0 || linear || o.rotate2d != 0 || s.w != d.w || s.h != d.h)) {
        return refuse(why, std::string("a copy ") + (src.compressed() ? "from" : "into") + " a compressed texture: of its own format, pixel for pixel, unturned, " +
                               "from and into level 0 is what is served");
    }
    if (sf.fmt6 != df.fmt6 || sf.swap != df.swap) {
        return refuse(why, std::string("a copy from ") + sf.name + " to " + df.name + ": the two must be one pixel format (an sRGB pair is one)");
    }
    if (srcLevel >= src.levels() || dstLevel >= dst.levels()) {
        return refuse(why, "a copy from mip level " + n(srcLevel) + " of " + n(src.levels()) + " into level " + n(dstLevel) + " of " + n(dst.levels()));
    }
    if (s.slice >= src.slices() || d.slice >= dst.slices()) {
        return refuse(why, "a copy from slice " + n(s.slice) + " of " + n(src.slices()) + " into slice " + n(d.slice) + " of " + n(dst.slices()));
    }
    const TextureLevel SL = src.level(srcLevel), DL = dst.level(dstLevel);
    auto inside = [](const BlitRect& r, const TextureLevel& l) { return r.w != 0 && r.h != 0 && uint64_t(r.x) + r.w <= l.width && uint64_t(r.y) + r.h <= l.height; };
    if (!inside(s, SL) || !inside(d, DL)) {
        return refuse(why, "a copy of " + n(s.w) + " x " + n(s.h) + " at (" + n(s.x) + ", " + n(s.y) + ") of a " + n(SL.width) + " x " + n(SL.height) + " level into " +
                               n(d.w) + " x " + n(d.h) + " at (" + n(d.x) + ", " + n(d.y) + ") of a " + n(DL.width) + " x " + n(DL.height) + " one: a rectangle outside its level or empty");
    }
    // a quarter turn (ROTATE_90, ROTATE_270) lays a W x H rectangle down as H x W: that is the copy's own size, not a
    // scale, and the engine is asked for nothing it has not been measured doing (the probe's rotations), so it is copied
    // pixel for pixel or refused
    if (o.rotate2d > 5) {
        return refuse(why, "a copy turned by rotation " + n(o.rotate2d) + ": a6xx_rotation has 0 to 5");
    }
    const bool quarter = o.rotate2d == 1 || o.rotate2d == 3;
    const bool scaled = quarter ? (s.w != d.h || s.h != d.w) : (s.w != d.w || s.h != d.h);
    if (o.rotate2d != 0 && (scaled || linear || src.samples() != 1)) {
        return refuse(why, "a turned copy that scales, filters or resolves: " + n(s.w) + " x " + n(s.h) + " into " + n(d.w) + " x " + n(d.h) +
                               " by rotation " + n(o.rotate2d) + " is copied pixel for pixel or not at all");
    }
    // A multisample source is a resolve (turnip's resolve_sysmem through r2d): the engine reads its SAMPLES samples a
    // pixel and, for a float or unorm format, averages them (fdl6_view_init's samples_average); an integer one takes
    // sample 0, as Metal's resolve of an integer attachment does. Nothing is written into a multisample texture here.
    if (dst.samples() != 1) {
        return refuse(why, "a copy into a multisample texture: its samples are drawn, cleared or resolved from, not copied into");
    }
    if (src.samples() != 1 && (scaled || linear)) {
        return refuse(why, "a resolve that scales or filters: a multisample source is resolved pixel for pixel");
    }
    if (linear && scaled && sf.element != kElemFloat) {
        return refuse(why, std::string("a linear scale of ") + sf.name + ": an integer format is not filtered");
    }
    if (&src == &dst && srcLevel == dstLevel && s.slice == d.slice && s.x < d.x + d.w && d.x < s.x + s.w && s.y < d.y + d.h && d.y < s.y + s.h) {
        return refuse(why, "a copy within one level whose two rectangles overlap: the engine reads and writes the same memory in no order");
    }
    // The formats the engine is given: the texture's own, or -- for a copy of a format whose intermediate is not worked
    // out below, pixel for pixel and unscaled -- a format of the same size that moves the bits as they are: 8-bit unorm
    // for 1, 2 and 4 bytes (a unorm8 copy is exact), 32-bit uint pairs and quads for 8 and 16. RGBA8Snorm and
    // RGBA16Unorm, which Resident Evil 4 uploads, go that way; nothing about them is converted, so nothing can be wrong.
    a6xx_format srcFmt = sf.fmt6, dstFmt = colorFmt(df);
    a3xx_color_swap srcSwap = sf.swap, dstSwap = df.swap;
    bool dstInt = df.element == kElemInt, dstUint = df.element == kElemUint;
    Between between;
    const bool known = betweenOf(df, &between);
    uint32_t ifmt = known ? between.ifmt : 0;
    if (!known || !movesBitsAsThemselves(df)) {
        const uint32_t bpp = df.bytesPerPixel;
        if (!scaled && !linear && src.samples() == 1 && sf.bytesPerPixel == bpp && df.blockW == 1 && sf.blockW == 1 &&
            (bpp == 1 || bpp == 2 || bpp == 4 || bpp == 8 || bpp == 16)) {
            srcFmt = dstFmt = bpp == 1 ? FMT6_8_UNORM : bpp == 2 ? FMT6_8_8_UNORM : bpp == 4 ? FMT6_8_8_8_8_UNORM : bpp == 8 ? FMT6_32_32_UINT : FMT6_32_32_32_32_UINT;
            srcSwap = dstSwap = WZYX;
            dstInt = false;
            dstUint = bpp >= 8;
            ifmt = bpp >= 8 ? R2D_INT32 : R2D_UNORM8;
        } else if (!known) {
            return refuse(why, std::string("a copy of ") + df.name + ": the 2D engine's intermediate format for it is not worked out here, and the copy " +
                                   "is not one of the same size pixel for pixel that could move the bits as they are");
        }
    }
    // an sRGB format filtered in linear space reads and writes through the sRGB conversion (and the UNORM8_SRGB
    // intermediate, r2d_setup_common); a copy, scaled or not, otherwise moves the stored bytes as they are
    const bool srgb = linear && scaled && sf.srgb;
    if (srgb) ifmt = R2D_UNORM8_SRGB;
    tableStart(tableCpu);
    passStart(stream, DL.width, DL.height, table, o);
    const uint32_t blit = rb2dBlitCntlCopy(dstFmt, ifmt) | (o.rotate2d & A6XX_RB_2D_BLIT_CNTL_ROTATE__MASK);
    reg(stream, REG_A6XX_RB_2D_UNKNOWN_8C01, 0);
    reg(stream, REG_A6XX_RB_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_GRAS_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_SP_2D_DST_FORMAT, sp2dDstFormat(dstFmt, dstInt, dstUint, srgb));
    // the source rectangle then the destination one: six consecutive registers (BR inclusive in both)
    regs(stream, REG_A6XX_GRAS_2D_SRC_TL_X, {gras2dSrc(s.x), gras2dSrc(s.x + s.w - 1), gras2dSrc(s.y), gras2dSrc(s.y + s.h - 1), regXY(d.x, d.y),
                                            regXY(d.x + d.w - 1, d.y + d.h - 1)});
    const uint64_t from = src.levelAddress(srcLevel) + s.slice * src.sliceBytes(), to = dst.levelAddress(dstLevel) + d.slice * dst.sliceBytes();
    const a3xx_msaa_samples srcSamples = src.samples() == 4 ? MSAA_FOUR : src.samples() == 2 ? MSAA_TWO : MSAA_ONE;
    const uint32_t srcInfo = sp2dSrcInfo(srcFmt, srcSwap, srgb, linear && scaled) | A6XX_SP_PS_2D_SRC_INFO_SAMPLES(srcSamples) |
                             (srcSamples != MSAA_ONE && sf.element == kElemFloat ? A6XX_SP_PS_2D_SRC_INFO_SAMPLES_AVERAGE : 0u);
    if (src.compressed()) {
        // out of a UBWC layout (r2d_src over a UBWC view, tu_clear_blit.cc:268-301; fdl6_view_init's SP_PS_2D_SRC_INFO,
        // fd6_view.c:320-332): TILE6_3, WZYX (the layout's order; the destination's swap puts a BGRA texture's back),
        // FLAGS, and the flag buffer in SP_PS_2D_SRC_FLAGS
        const uint32_t tiled = (srcInfo & ~(A6XX_SP_PS_2D_SRC_INFO_TILE_MODE__MASK | A6XX_SP_PS_2D_SRC_INFO_COLOR_SWAP__MASK)) |
                               field(TILE6_3, A6XX_SP_PS_2D_SRC_INFO_TILE_MODE__SHIFT, A6XX_SP_PS_2D_SRC_INFO_TILE_MODE__MASK) |
                               field(WZYX, A6XX_SP_PS_2D_SRC_INFO_COLOR_SWAP__SHIFT, A6XX_SP_PS_2D_SRC_INFO_COLOR_SWAP__MASK) | A6XX_SP_PS_2D_SRC_INFO_FLAGS;
        regs(stream, REG_A6XX_SP_PS_2D_SRC_INFO, {tiled, sp2dSrcSize(SL.width, SL.height), uint32_t(from), uint32_t(from >> 32), sp2dSrcPitch(uint32_t(SL.pitch))});
        regs(stream, REG_A6XX_SP_PS_2D_SRC_FLAGS, {uint32_t(src.flagAddress()), uint32_t(src.flagAddress() >> 32), A6XX_SP_PS_2D_SRC_FLAGS_PITCH(src.flagPitch())});
    } else {
        regs(stream, REG_A6XX_SP_PS_2D_SRC_INFO, {srcInfo, sp2dSrcSize(SL.width, SL.height), uint32_t(from),
                                                  uint32_t(from >> 32), sp2dSrcPitch(uint32_t(SL.pitch))});
        regs(stream, REG_A6XX_SP_PS_2D_SRC_FLAGS, {0, 0, 0});
    }
    if (dst.compressed()) {
        // into a UBWC layout (r2d_dst over a UBWC view, tu_clear_blit.cc; fdl6_view_init's RB_2D_DST_INFO): TILE6_3, WZYX
        // (the layout's order, the source's swap reordering a BGRA texture's bytes into it), FLAGS, and its flag buffer
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(dstFmt, TILE6_3, WZYX, srgb) | A6XX_RB_2D_DST_INFO_FLAGS, uint32_t(to), uint32_t(to >> 32),
                                                A6XX_RB_2D_DST_PITCH(uint32_t(DL.pitch))});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {uint32_t(dst.flagAddress()), uint32_t(dst.flagAddress() >> 32), A6XX_RB_2D_DST_FLAGS_PITCH(dst.flagPitch())});
    } else {
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(dstFmt, TILE6_LINEAR, dstSwap, srgb), uint32_t(to), uint32_t(to >> 32), A6XX_RB_2D_DST_PITCH(uint32_t(DL.pitch))});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {0, 0, 0});
    }
    command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
    // what a Clear's fill does after it, and then the pass's tail: the copy is in memory when the next thing reads it
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableClearFlushAt, kClearFlushValue, false);
    waitForWord(stream, table + kTableClearFlushAt, kClearFlushValue);
    event(stream, PC_CCU_INVALIDATE_COLOR);
    stream.waitForIdle();
    // Already flushed & invalidated CCU above; passTail only needs LRZ/cache tail without a duplicate CCU flush+WFI.
    Options blitEnd = o;
    blitEnd.tailCcuFlush = false;
    passTail(stream, table, blitEnd, false);
    return true;
}

namespace {
// a format of BYTES a texel whose copy gives every bit back as it was, and the intermediate it goes through (what
// encodeBlit falls back to): 8-bit unorm up to 4 bytes, 32-bit uint for 8 and 16
struct RawFormat {
    a6xx_format fmt;
    uint32_t ifmt;
    bool uint;
};
RawFormat rawOf(uint32_t bytes) {
    switch (bytes) {
    case 1: return {FMT6_8_UNORM, R2D_UNORM8, false};
    case 2: return {FMT6_8_8_UNORM, R2D_UNORM8, false};
    case 4: return {FMT6_8_8_8_8_UNORM, R2D_UNORM8, false};
    case 8: return {FMT6_32_32_UINT, R2D_INT32, true};
    default: return {FMT6_32_32_32_32_UINT, R2D_INT32, true};
    }
}
}  // namespace

void encodeRows(pm4::Stream& stream, const Rows* copies, size_t count, uint64_t table, uint8_t* tableCpu, const Options& o) {
    constexpr uint32_t kSide = 0x4000;   // the widest and the highest piece: GRAS_2D_*'s 14-bit coordinates, and the size turnip keeps x + width under
    uint32_t height = 1;
    // (rows apart by what both pitch registers can say go down together; others one at a time, as turnip's
    // copy_buffer_to_image and copy_image_to_buffer take a buffer whose rows are not 64-aligned)
    // -- and rows that, counted from the 64 bytes below their start, would reach past their own stride
    auto strides = [](uint64_t at, uint64_t pitch, uint64_t row) { return pitch % 64 == 0 && pitch < 0x200000 && (at & 63) + row <= pitch; };
    auto together = [&](const Rows& r) { return r.height > 1 && strides(r.from, r.fromPitch, r.width * r.bytes) && strides(r.to, r.toPitch, r.width * r.bytes); };
    for (size_t i = 0; i < count; i++) {
        if (together(copies[i])) height = std::max(height, std::min(copies[i].height, kSide));
    }
    tableStart(tableCpu);
    passStart(stream, kSide, height, table, o);
    uint32_t bytes = 0;   // the texel the registers are set for
    RawFormat raw{};
    auto piece = [&](uint64_t from, uint64_t to, uint32_t w, uint32_t h, uint64_t fromPitch, uint64_t toPitch) {
        const uint32_t sx = uint32_t(from & 63) / bytes, dx = uint32_t(to & 63) / bytes;
        const uint64_t sbase = from & ~uint64_t(63), dbase = to & ~uint64_t(63);
        // one row's pitch is the row rounded up to 64 bytes (never stepped past, but it still says how wide a row is)
        const uint32_t spitch = h > 1 ? uint32_t(fromPitch) : ((sx + w) * bytes + 63) & ~63u;
        const uint32_t dpitch = h > 1 ? uint32_t(toPitch) : ((dx + w) * bytes + 63) & ~63u;
        regs(stream, REG_A6XX_GRAS_2D_SRC_TL_X, {gras2dSrc(sx), gras2dSrc(sx + w - 1), gras2dSrc(0), gras2dSrc(h - 1), regXY(dx, 0), regXY(dx + w - 1, h - 1)});
        regs(stream, REG_A6XX_SP_PS_2D_SRC_INFO, {sp2dSrcInfo(raw.fmt, WZYX, false, false), sp2dSrcSize(sx + w, h), uint32_t(sbase),
                                                  uint32_t(sbase >> 32), sp2dSrcPitch(spitch)});
        regs(stream, REG_A6XX_SP_PS_2D_SRC_FLAGS, {0, 0, 0});
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(raw.fmt, TILE6_LINEAR, WZYX, false), uint32_t(dbase), uint32_t(dbase >> 32), A6XX_RB_2D_DST_PITCH(dpitch)});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {0, 0, 0});
        command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
    };
    for (size_t i = 0; i < count; i++) {
        Rows r = copies[i];
        // (an address or a stride that is no whole number of texels: the same bytes, one a texel)
        if ((r.from | r.to | (r.height > 1 ? r.fromPitch | r.toPitch : 0)) % r.bytes != 0) r.width *= r.bytes, r.bytes = 1;
        if (r.bytes != bytes) {
            bytes = r.bytes;
            raw = rawOf(bytes);
            const uint32_t blit = rb2dBlitCntlCopy(raw.fmt, raw.ifmt);
            reg(stream, REG_A6XX_RB_2D_UNKNOWN_8C01, 0);
            reg(stream, REG_A6XX_RB_2D_BLIT_CNTL, blit);
            reg(stream, REG_A6XX_GRAS_2D_BLIT_CNTL, blit);
            reg(stream, REG_A6XX_SP_2D_DST_FORMAT, sp2dDstFormat(raw.fmt, false, raw.uint, false));
        }
        const uint32_t down = together(r) ? kSide : 1;
        for (uint32_t y = 0; y < r.height; y += down) {
            const uint32_t h = std::min(r.height - y, down);
            uint64_t from = r.from + y * r.fromPitch, to = r.to + y * r.toPitch;
            for (uint64_t left = r.width; left != 0;) {
                const uint32_t w = uint32_t(std::min<uint64_t>(left, kSide - uint32_t(std::max(from & 63, to & 63)) / bytes));
                piece(from, to, w, h, r.fromPitch, r.toPitch);
                from += uint64_t(w) * bytes;
                to += uint64_t(w) * bytes;
                left -= w;
            }
        }
    }
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableClearFlushAt, kClearFlushValue, false);
    waitForWord(stream, table + kTableClearFlushAt, kClearFlushValue);
    event(stream, PC_CCU_INVALIDATE_COLOR);
    stream.waitForIdle();
    // Already flushed & invalidated CCU above; passTail only needs LRZ/cache tail without a duplicate CCU flush+WFI.
    Options blitEnd = o;
    blitEnd.tailCcuFlush = false;
    passTail(stream, table, blitEnd, false);
}

void encodeBytes(pm4::Stream& stream, uint64_t from, uint64_t to, uint64_t length, uint64_t table, uint8_t* tableCpu, const Options& o) {
    Rows r;
    r.from = from, r.to = to, r.width = length;
    encodeRows(stream, &r, 1, table, tableCpu, o);
}

}  // namespace arcturus::engine::render

// SPDX-License-Identifier: MIT
#include "core/job_checks.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "adreno/a6xx.hpp"
#include "core/refusal.hpp"
#include "core/render_shared.hpp"

namespace arcturus::engine::check {

using refusal::n;
using refusal::refuse;

namespace {

const char* nameOf(const Kernel& k) { return k.name != nullptr ? k.name : "a stage"; }

const char* dimOf(const KernelTexture& t) {
    static const char* const kNames[] = {"no", "a 1D", "a 2D", "a 3D", "a cube", "a 2D multisample"};
    return t.dim < 6 ? kNames[t.dim] : "an unknown";
}

uint32_t samplesOf(const RenderPass& pass) {
    if (pass.depth != nullptr) return pass.depth->samples();
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (const Texture* t = render::attachmentOf(pass, i).texture) return t->samples();
    }
    return 1;
}

}  // namespace

bool draw(const Program& program, const RenderPass& pass, const Draw& d, const Bindings& vsb, Window* window, std::string* why) {
    const Stage& fs = program.fs;
    if (d.depth.compare > 7) return refuse(why, "depth compare function " + n(d.depth.compare) + ": MTLCompareFunction runs Never 0 to Always 7");
    if (d.stencil.enabled && pass.stencil == nullptr) return refuse(why, "a stencil test with no stencil attachment");
    for (const StencilFace* f : {&d.stencil.front, &d.stencil.back}) {
        if (d.stencil.enabled && (f->compare > 7 || f->stencilFail > 7 || f->depthFail > 7 || f->pass > 7)) {
            return refuse(why, "a stencil face outside MTLCompareFunction and MTLStencilOperation, which run 0 to 7");
        }
    }
    if (uint32_t(d.primitive) > 4) return refuse(why, "primitive " + n(uint32_t(d.primitive)) + ": MTLPrimitiveType runs Point 0 to TriangleStrip 4");
    if (!std::isfinite(d.bias.constant) || !std::isfinite(d.bias.slope) || !std::isfinite(d.bias.clamp)) return refuse(why, "a depth bias that is not a finite number");
    if (d.cullMode > 2 || d.winding > 1) return refuse(why, "cull mode " + n(d.cullMode) + ", winding " + n(d.winding) + ": MTLCullMode is 0 to 2, MTLWinding 0 or 1");
    if (d.indirect != nullptr) {
        const uint64_t bytes = d.indexBuffer != nullptr ? 20 : 16;
        if (d.indirectOffset % 4 != 0 || d.indirectOffset > d.indirect->length() || bytes > d.indirect->length() - d.indirectOffset) {
            return refuse(why, "an indirect draw's arguments at " + n(d.indirectOffset) + " of a " + n(d.indirect->length()) + "-byte buffer: inside it, at a multiple of 4");
        }
    } else if (d.vertexCount == 0) {
        return refuse(why, "a draw of 0 vertices");
    } else if (d.instanceCount == 0) {
        return refuse(why, "a draw of 0 instances");
    }
    if (d.indexBuffer != nullptr) {
        if (d.indexType > 1) return refuse(why, "index type " + n(d.indexType) + ": MTLIndexType is UInt16 (0) or UInt32 (1)");
        const uint32_t size = d.indexType == 0 ? 2 : 4;
        if (d.indexOffset % size != 0 || d.indexOffset > d.indexBuffer->length()) {
            return refuse(why, "an index buffer offset of " + n(d.indexOffset) + ": a multiple of the index size (" + n(size) + ") inside the buffer");
        }
        const uint64_t held = (d.indexBuffer->length() - d.indexOffset) / size;
        if (d.indirect == nullptr && d.vertexCount > held) {
            return refuse(why, "a draw of " + n(d.vertexCount) + " indices from an index buffer holding " + n(held) + " past its offset");
        }
    }
    if (d.visibilityMode > 2) return refuse(why, "visibility result mode " + n(d.visibilityMode) + ": MTLVisibilityResultMode is 0 to 2");
    if (d.visibilityMode != 0) {
        if (d.visibility == nullptr) return refuse(why, "a visibility result mode and no visibility result buffer in the pass");
        if (d.visibilityOffset % 8 != 0 || d.visibilityOffset > d.visibility->length() || 8 > d.visibility->length() - d.visibilityOffset) {
            return refuse(why, "a visibility result at offset " + n(d.visibilityOffset) + ": a multiple of 8 with its 8 bytes inside the buffer");
        }
    }
    if (!render::checkTarget(pass, why)) return false;
    const uint32_t samples = samplesOf(pass);
    const auto [w, h] = render::windowOf(pass);
    if (program.samples != samples) {
        return refuse(why, "a pipeline of " + n(program.samples) + " sample(s) a pixel in a pass of " + n(samples));
    }
    // --- the window ---
    const Viewport& vp = d.viewport;
    if (!std::isfinite(vp.x) || !std::isfinite(vp.y) || !std::isfinite(vp.width) || !std::isfinite(vp.height) || !std::isfinite(vp.znear) || !std::isfinite(vp.zfar)) {
        return refuse(why, "a viewport with a non-finite value");
    }
    const double W = w, H = h;
    if (!(vp.width > 0) || !(vp.height > 0)) return refuse(why, "a viewport with a side that is not positive");
    if (vp.x >= W || vp.y >= H || vp.x + vp.width <= 0 || vp.y + vp.height <= 0) return refuse(why, "a viewport that covers no pixel of the target");
    const Scissor whole{0, 0, w, h};
    const Scissor& sc = d.scissor.width == 0 ? whole : d.scissor;
    if (sc.height == 0 || uint64_t(sc.x) + sc.width > w || uint64_t(sc.y) + sc.height > h) {
        return refuse(why, "a scissor of " + n(sc.width) + " x " + n(sc.height) + " at (" + n(sc.x) + ", " + n(sc.y) + ") in a target of " + n(w) + " x " + n(h));
    }
    const uint32_t x0 = std::max(sc.x, uint32_t(std::max(0.0, std::floor(vp.x)))), y0 = std::max(sc.y, uint32_t(std::max(0.0, std::floor(vp.y))));
    const uint32_t x1 = std::min(sc.x + sc.width, uint32_t(std::min(W, std::ceil(vp.x + vp.width))));
    const uint32_t y1 = std::min(sc.y + sc.height, uint32_t(std::min(H, std::ceil(vp.y + vp.height))));
    *window = Window{w, h, sc, Scissor{x0, y0, x1 - x0, y1 - y0}};
    if (!render::checkAttributes(program.vs, program.vertexDescriptor, d, vsb, why)) return false;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Texture* t = render::attachmentOf(pass, i).texture;
        if (fs.colorRegid[i] == a6xx::kRegidNone || t == nullptr) continue;
        const ColorBlend& b = i == 0 ? program.blend : program.moreBlend[i - 1];
        if (b.writeMask > 0xf) return refuse(why, "a colour write mask of " + n(b.writeMask) + ": MTLColorWriteMask has the four bits Red 8, Green 4, Blue 2, Alpha 1");
        if (b.enabled && t->info().element != kElemFloat) return refuse(why, "blending into an integer format, which has no blend (Metal refuses the pipeline too)");
        if (b.enabled && (b.srcRgb > 18 || b.dstRgb > 18 || b.srcAlpha > 18 || b.dstAlpha > 18 || b.rgbOp > 4 || b.alphaOp > 4)) {
            return refuse(why, "a blend factor past 18 or an operation past 4");
        }
    }
    return true;
}

bool dispatch(const Kernel& k, const uint32_t* groups, const uint32_t local[3], const Bindings& b, uint32_t* shared, std::string* why) {
    const std::string name = nameOf(k);
    uint64_t threads = 1;
    for (uint32_t i = 0; i < 3; i++) {
        if (groups != nullptr && groups[i] == 0) return refuse(why, std::string("a grid of 0 work groups along ") + "xyz"[i]);
        if (local[i] == 0 || local[i] > compute::kMaxLocalThreads) {
            return refuse(why, "a threadgroup of " + n(local[i]) + " along " + "xyz"[i] + ": 1 to " + n(compute::kMaxLocalThreads));
        }
        if (!k.localSizeVariable && local[i] != k.localSize[i]) return refuse(why, name + " fixes its threadgroup size, and the dispatch asks for another");
        threads *= local[i];
    }
    if (threads > compute::kMaxLocalThreads) return refuse(why, "a threadgroup of " + n(threads) + " threads: " + n(compute::kMaxLocalThreads) + " is the most");
    *shared = std::max(k.sharedSize, b.sharedBytes);
    if (*shared > compute::kMaxSharedBytes) return refuse(why, name + " with " + n(*shared) + " bytes of threadgroup memory: " + n(compute::kMaxSharedBytes) + " is the most");
    // what the caller binds, held as a GPU's descriptors are: a device buffer left out is refused where the kernel names it
    for (uint32_t i = 0; i < k.numSsbos && i < 32; i++) {
        if ((i >= b.buffers.size() || b.buffers[i].buffer == nullptr) && (k.ssboUndeclared >> i & 1) == 0) return refuse(why, name + ": no buffer bound at index " + n(i));
    }
    if (b.threadgroupBases.size() > 8 + 2 * 16) return refuse(why, name + ": " + n(b.threadgroupBases.size()) + " words of threadgroup bases");
    return true;
}

bool blit(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear, uint32_t rotation,
          std::string* why) {
    const FormatInfo &sf = src.info(), &df = dst.info();
    if (sf.twoPlane || df.twoPlane) return refuse(why, std::string("a copy of a ") + (sf.twoPlane ? sf.name : df.name) + " texture: it is two planes of different sizes");
    // (one memory layout: an sRGB format and its plain one are)
    if (sf.bytesPerPixel != df.bytesPerPixel || sf.swap != df.swap || sf.fmt6 != df.fmt6 || sf.depth != df.depth) {
        return refuse(why, std::string("a copy from ") + sf.name + " to " + df.name + ": the two must be one pixel format (an sRGB pair is one)");
    }
    if (srcLevel >= src.levels() || dstLevel >= dst.levels()) {
        return refuse(why, "a copy from mip level " + n(srcLevel) + " of " + n(src.levels()) + " into level " + n(dstLevel) + " of " + n(dst.levels()));
    }
    if (s.slice >= src.slices() || d.slice >= dst.slices()) {
        return refuse(why, "a copy from slice " + n(s.slice) + " of " + n(src.slices()) + " into slice " + n(d.slice) + " of " + n(dst.slices()));
    }
    const TextureLevel SL = src.level(srcLevel), DL = dst.level(dstLevel);
    auto inside = [](const render::BlitRect& r, const TextureLevel& l) { return r.w != 0 && r.h != 0 && uint64_t(r.x) + r.w <= l.width && uint64_t(r.y) + r.h <= l.height; };
    if (!inside(s, SL) || !inside(d, DL)) {
        return refuse(why, "a copy of " + n(s.w) + " x " + n(s.h) + " at (" + n(s.x) + ", " + n(s.y) + ") into " + n(d.w) + " x " + n(d.h) + " at (" + n(d.x) + ", " + n(d.y) +
                               "): a rectangle outside its level or empty");
    }
    if (rotation > 5) return refuse(why, "a copy turned by rotation " + n(rotation) + ": there are 0 to 5");
    const bool quarter = rotation == 1 || rotation == 3;
    const bool scaled = quarter ? (s.w != d.h || s.h != d.w) : (s.w != d.w || s.h != d.h);
    if (rotation != 0 && (scaled || linear || src.samples() != 1)) return refuse(why, "a turned copy that scales, filters or resolves: it is copied pixel for pixel or not at all");
    if (dst.samples() != 1) return refuse(why, "a copy into a multisample texture: its samples are drawn, cleared or resolved from, not copied into");
    if (src.samples() != 1 && scaled) return refuse(why, "a resolve that scales: a multisample source is resolved pixel for pixel");
    if (linear && scaled && sf.element != kElemFloat) return refuse(why, std::string("a linear scale of ") + sf.name + ": an integer format is not filtered");
    if ((scaled || rotation != 0) && (sf.blockW > 1 || sf.blockH > 1)) return refuse(why, std::string("a scaled or turned copy of ") + sf.name + ": its blocks are copied whole");
    if (src.contents() == nullptr || dst.contents() == nullptr) return refuse(why, "a copy of a texture whose memory is mapped nowhere in this process");
    return true;
}

bool texture(const Kernel& k, uint32_t slot, const Bindings& b, bool nulls, const Texture** bound, std::string* why) {
    *bound = nullptr;
    const KernelTexture& t = k.textures[slot];
    if (t.kind == kTexNone || t.fbTarget != 0) return true;
    const std::string name = nameOf(k);
    const uint32_t of = t.kind == kTexImage && t.levelOf != 0 ? t.levelOf - 1u : slot;
    const Texture* x = of < b.textures.size() ? b.textures[of] : nullptr;
    if (t.isNull || (b.nullMask >> slot & 1) != 0) return true;   // (an empty view: zeros)
    if (x == nullptr) return nulls || refuse(why, name + ": no texture bound at index " + n(of));
    if (!x->isShaped(t)) {
        return refuse(why, name + " reads texture " + n(of) + " as " + dimOf(t) + (t.isArray ? " array" : "") + " texture, and it is of type " + n(uint32_t(x->type())));
    }
    if (t.element != x->info().element) return refuse(why, name + " reads texture " + n(of) + ", a " + x->info().name + ", as a texture of another kind of number");
    if (t.kind == kTexImage && t.write && (x->usage() & kTextureUsageWrite) == 0) {
        return refuse(why, "texture " + n(of) + " was made without shader-write usage; " + name + " writes it");
    }
    if (x->contents() == nullptr) return refuse(why, "texture " + n(of) + "'s memory is mapped nowhere in this process");
    *bound = x;
    return true;
}

}  // namespace arcturus::engine::check

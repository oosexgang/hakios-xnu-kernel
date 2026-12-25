// SPDX-License-Identifier: MIT
#include "core/job_checks.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "adreno/a6xx.hpp"
#include "core/draw_state.hpp"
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
    if (!render::checkTarget(pass, why)) return false;
    const auto [w, h] = render::windowOf(pass);
    draw_state::Window seen;
    const draw_state::Refusal r = draw_state::check(draw_state::stateOf(d, w, h, pass.stencil != nullptr), &seen);
    if (r.what != draw_state::Refusal::kNone) return refuse(why, draw_state::words(r));
    // A pipeline of another sample count than its pass is drawn at the pass's: see render.cpp. One that reads its target was
    // compiled for a count of samples and reads no other
    const uint32_t samples = samplesOf(pass);
    *window = Window{w, h, samples, seen.scissor, seen.drawn};
    for (uint32_t i = 0; fs.fbRead && i < kMaxTextureSlots; i++) {
        const KernelTexture& t = fs.k.textures[i];
        if (t.fbTarget != 0 && (t.dim == kTexDimMS) != (samples > 1)) {
            return refuse(why, std::string(nameOf(fs.k)) + " reads its target as one of " + (samples > 1 ? "one sample" : "several samples") + " a pixel, and it has " + n(samples));
        }
    }
    if (!render::checkAttributes(program.vs, program.vertexDescriptor, d, vsb, why)) return false;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Texture* t = render::attachmentOf(pass, i).texture;
        if (fs.colorRegid[i] == a6xx::kRegidNone || t == nullptr) continue;
        const draw_state::Refusal no = draw_state::blend(i == 0 ? program.blend : program.moreBlend[i - 1], t->info().element == kElemFloat, fs.dualSrcBlend != 0);
        if (no.what != draw_state::Refusal::kNone) return refuse(why, draw_state::words(no, t->info().name, nameOf(fs.k)));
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

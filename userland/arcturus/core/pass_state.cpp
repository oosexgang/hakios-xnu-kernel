// SPDX-License-Identifier: MIT
#include "core/pass_state.hpp"

#include <algorithm>

#include "adreno/a6xx.hpp"
#include "core/refusal.hpp"
#include "core/render_shared.hpp"
#include "core/texture.hpp"

namespace arcturus::engine::pass_state {
namespace {

// how many layers, faces or planes one is of (Texture::depth() counts them all)
uint32_t slicesOf(const Texture& t) {
    switch (t.type()) {
    case TextureType::k2DArray: case TextureType::kCube: case TextureType::kCubeArray: case TextureType::k3D: return t.depth();
    default: return 1;
    }
}

bool pastRegisters(const Texture& t) {
    if (t.buffer()->length() >= (1ull << 32)) return true;
    return t.info().depth ? (t.bytesPerRow() >> a6xx::A6XX_RB_DEPTH_BUFFER_PITCH__SCALE) > a6xx::A6XX_RB_DEPTH_BUFFER_PITCH__MASK : !a6xx::rbMrtPitchValid(uint32_t(t.bytesPerRow()));
}

Attachment describe(const Texture& t, uint32_t at, uint32_t level, uint32_t slice, LoadAction load, StoreAction store, bool adreno) {
    const TextureLevel l = t.level(level);
    using A = Attachment;
    return {at, uint32_t(t.type()), t.usage(), l.width, l.height, slicesOf(t), t.levels(), t.samples(), level, slice, uint32_t(load), uint32_t(store),
            (t.info().depth ? A::kDepth : 0u) | (t.info().stencil ? A::kStencil : 0u) | (adreno && pastRegisters(t) ? A::kPastRegisters : 0u)};
}

}  // namespace

State stateOf(const RenderPass& pass, bool adreno, Attachment room[kDepthAt + 1]) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const render::Attachment a = render::attachmentOf(pass, i);
        if (a.texture != nullptr) room[count++] = describe(*a.texture, i, a.level, a.slice, a.load, a.store, adreno);
    }
    if (pass.depth != nullptr) room[count++] = describe(*pass.depth, kDepthAt, pass.depthLevel, pass.depthSlice, pass.depthLoad, pass.depthStore, adreno);
    const uint32_t is = pass.stencil == nullptr ? 0u : State::kStencil | (pass.stencil != pass.depth ? State::kApart : 0u);
    return {room, count, is, uint32_t(pass.stencilLoad), uint32_t(pass.stencilStore), pass.width, pass.height};
}

Refusal checkCpp(const State& s, Window* window) {
    using R = Refusal;
    using A = Attachment;
    constexpr uint32_t kColours = 1u << uint32_t(TextureType::k2D) | 1u << uint32_t(TextureType::k2DArray) | 1u << uint32_t(TextureType::k2DMultisample) |
                                  1u << uint32_t(TextureType::kCube) | 1u << uint32_t(TextureType::kCubeArray) | 1u << uint32_t(TextureType::k3D);
    if (s.count == 0) return {R::kNothing};
    Window w{s.width != 0 ? s.width : ~0u, s.height != 0 ? s.height : ~0u, s.attachments[0].samples};
    for (const A* a = s.attachments; a != s.attachments + s.count; a++) {
        const bool depth = a->at == kDepthAt;
        const auto no = [&](R::What what) { return R{what, a->at}; };
        if (((a->is & A::kDepth) != 0) != depth) return no(R::kFormat);
        if ((a->usage & kTextureUsageRenderTarget) == 0) return no(R::kUsage);
        if (a->type > 7 || (kColours >> a->type & 1) == 0) return no(R::kType);
        if (a->level >= a->levels) return no(R::kLevel);
        if (a->slice >= a->slices) return no(R::kSlice);
        if ((a->is & A::kPastRegisters) != 0) return no(R::kRegisters);
        if (a->load > uint32_t(LoadAction::kClear)) return no(R::kLoad);
        // (DontCare is kept all the same in memory: what it allows, the contents undefined after the pass, includes that)
        if (a->store > uint32_t(StoreAction::kStore)) return no(R::kStore);
        if (a->samples != w.samples) return no(R::kSamples);
        w.width = std::min(w.width, a->width), w.height = std::min(w.height, a->height);
    }
    if ((s.is & State::kStencil) != 0) {
        const A& d = s.attachments[s.count - 1];
        if ((s.is & State::kApart) != 0 || (d.is & A::kStencil) == 0) return {R::kApart, kDepthAt};
        if (d.level != 0) return {R::kStencilLevel, kDepthAt};
        if (s.stencilLoad > uint32_t(LoadAction::kClear)) return {R::kStencilLoad, kDepthAt};
        if (s.stencilStore > uint32_t(StoreAction::kStore)) return {R::kStencilStore, kDepthAt};
    }
    *window = w;
    return {};
}

std::string words(const Refusal& r, const RenderPass& pass) {
    using R = Refusal;
    using refusal::n;
    if (r.what == R::kNothing) return "a render pass with no attachment at all: nothing to draw into";
    const bool depth = r.at == kDepthAt;
    const render::Attachment a = depth ? render::Attachment{pass.depth, pass.depthLevel, pass.depthLoad, pass.depthStore, nullptr, pass.depthSlice} : render::attachmentOf(pass, r.at);
    const std::string which = depth ? "the depth attachment" : "colour attachment " + n(r.at);
    const std::string at = depth ? "the depth attachment: " : r.at == 0 ? "" : which + ": ";   // (0's sentences are the ones a single target always had)
    const std::string loads = ": MTLLoadAction is DontCare (0), Load (1) or Clear (2)", stores = ": Store (1) and DontCare (0) are served";
    if (r.what < R::kApart && a.texture == nullptr) return which;
    switch (r.what) {
    case R::kFormat:
        return std::string("a ") + a.texture->info().name + " texture as " + which + (depth ? ": Depth32Float (252) is served" : ": a depth format is the depth attachment's");
    case R::kUsage:
        return "the " + n(a.texture->width()) + " x " + n(a.texture->height()) + " " + a.texture->info().name + " texture" + (r.at == 0 ? "" : " of " + which) +
               " was made without render-target usage (MTLTextureUsageRenderTarget, 4); a draw needs it";
    case R::kType:
        return at + "an attachment of texture type " + n(uint32_t(a.texture->type())) +
               ": 2D (2), 2D multisample (4), a 2D array's layer (3), a cube's or cube array's face (5, 6) and a 3D texture's plane (7) are served";
    case R::kLevel: return which + " names mip level " + n(a.level) + " of a texture of " + n(a.texture->levels());
    case R::kSlice: return at + "slice " + n(a.slice) + " of a texture of " + n(slicesOf(*a.texture));
    case R::kRegisters:
        return at + "the target's pitch of " + n(a.texture->bytesPerRow()) + " bytes or its " + n(a.texture->buffer()->length()) + " bytes do not fit this GPU's registers";
    case R::kLoad: return at + "load action " + n(uint32_t(a.load)) + loads;
    case R::kStore: return at + "store action " + n(uint32_t(a.store)) + stores;
    case R::kSamples: return which + " has " + n(a.texture->samples()) + " sample(s), and the one before it another count: a pass's attachments share one sample count";
    case R::kApart:
        return "a stencil attachment that is not the depth attachment's own Depth32Float_Stencil8 texture: the S8 plane of that one texture is what is served";
    case R::kStencilLevel:
        return "a stencil attachment at mip level " + n(pass.depthLevel) + ": a depth-stencil texture's S8 plane is laid out for level 0 alone (texture.cpp, textureBytes)";
    case R::kStencilLoad: return "stencil load action " + n(uint32_t(pass.stencilLoad)) + loads;
    case R::kStencilStore: return "stencil store action " + n(uint32_t(pass.stencilStore)) + stores;
    default: return "";
    }
}

bool check(const RenderPass& pass, bool adreno, Window* window, std::string* why) {
    Attachment room[kDepthAt + 1];
#ifdef ARCTURUS_ENGINE_RUST
    const Refusal r = checkRust(stateOf(pass, adreno, room), window);
#else
    const Refusal r = checkCpp(stateOf(pass, adreno, room), window);
#endif
    return r.what == Refusal::kNone || refusal::refuse(why, words(r, pass));
}

}  // namespace arcturus::engine::pass_state

// SPDX-License-Identifier: MIT
#include "core/job_checks.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "adreno/a6xx.hpp"
#include "core/dispatch_state.hpp"
#include "core/draw_state.hpp"
#include "core/pass_state.hpp"
#include "core/refusal.hpp"
#include "core/render_shared.hpp"
#include "core/texture_state.hpp"

namespace arcturus::engine::check {

using refusal::n;
using refusal::refuse;

namespace {

const char* nameOf(const Kernel& k) { return k.name != nullptr ? k.name : "a stage"; }

}  // namespace

bool draw(const Program& program, const RenderPass& pass, const Draw& d, const Bindings& vsb, Window* window, std::string* why) {
    const Stage& fs = program.fs;
    pass_state::Window whole;
    if (!pass_state::check(pass, false, &whole, why)) return false;
    const auto [w, h, samples] = whole;
    draw_state::Window seen;
    const draw_state::Refusal r = draw_state::check(draw_state::stateOf(d, w, h, pass.stencil != nullptr), &seen);
    if (r.what != draw_state::Refusal::kNone) return refuse(why, draw_state::words(r));
    // A pipeline of another sample count than its pass is drawn at the pass's: see render.cpp. One that reads its target was
    // compiled for a count of samples and reads no other
    *window = Window{w, h, samples, seen.scissor, seen.drawn};
    for (uint32_t i = 0; fs.fbRead && i < kMaxTextureSlots; i++) {
        const KernelTexture& t = fs.k.textures[i];
        if (t.fbTarget == 0) continue;
        const Texture* target = render::attachmentOf(pass, t.fbTarget - 1u).texture;
        const texture_state::Refusal no = texture_state::checkTarget(t, target != nullptr ? samples : 0);
        if (no.what != texture_state::Refusal::kNone) return refuse(why, texture_state::words(no, nameOf(fs.k), target));
    }
    if (!render::checkAttributes(program.vs, program.vertexDescriptor, d, vsb, why)) return false;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Texture* t = render::attachmentOf(pass, i).texture;
        if (fs.colorRegid[i] == a6xx::kRegidNone || t == nullptr) continue;
        const draw_state::Refusal no = draw_state::blend(i == 0 ? program.blend : program.moreBlend[i - 1], t->info().element == kElemFloat, !draw_state::givesWhole(fs, i), fs.dualSrcBlend != 0);
        if (no.what != draw_state::Refusal::kNone) return refuse(why, draw_state::words(no, t->info().name, nameOf(fs.k)));
    }
    return true;
}

bool dispatch(const Kernel& k, const uint32_t* groups, const uint32_t local[3], const Bindings& b, uint32_t* shared, std::string* why) {
    const std::string name = nameOf(k);
    const dispatch_state::State state = dispatch_state::stateOf(k, groups, local, b);
    if (const auto refused = dispatch_state::check(state); refused.what != 0) return refuse(why, dispatch_state::words(refused, name.c_str()));
    *shared = state.shared;
    // what the caller binds, held as a GPU's descriptors are: a device buffer left out is refused where the kernel names it
    for (uint32_t i = 0; i < k.numSsbos && i < 32; i++) {
        if ((i >= b.buffers.size() || b.buffers[i].buffer == nullptr) && (k.ssboUndeclared >> i & 1) == 0) return refuse(why, name + ": no buffer bound at index " + n(i));
    }
    if (b.threadgroupBases.size() > 8 + 2 * 16) return refuse(why, name + ": " + n(b.threadgroupBases.size()) + " words of threadgroup bases");
    return true;
}

bool texture(const Kernel& k, uint32_t slot, const Bindings& b, bool nulls, const Texture** bound, std::string* why) {
    *bound = nullptr;
    const KernelTexture& t = k.textures[slot];
    if (t.kind == kTexNone || t.fbTarget != 0) return true;
    const uint32_t of = texture_state::placeOf(t, slot);
    const Texture* x = of < b.textures.size() ? b.textures[of] : nullptr;
    if (t.isNull || (b.nullMask >> slot & 1) != 0 || (x == nullptr && nulls)) return true;   // (an empty view: zeros)
    const texture_state::Refusal r = texture_state::check(t, of, texture_state::boundOf(x, texture_state::Bound::kFarAway));
    if (r.what != texture_state::Refusal::kNone) return refuse(why, texture_state::words(r, nameOf(k), x));
    *bound = x;
    return true;
}

}  // namespace arcturus::engine::check

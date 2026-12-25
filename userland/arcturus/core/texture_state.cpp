// SPDX-License-Identifier: MIT
#include "core/texture_state.hpp"

#include "core/refusal.hpp"

namespace arcturus::engine::texture_state {
namespace {

struct Shape {
    uint8_t dim;
    bool array, flat;   // FLAT: Bound::kFlatImages has it
};
// by TextureType
constexpr Shape kShapes[] = {{kTexDim1D, false, true},  {kTexDim1D, true, true},     {kTexDim2D, false, true},  {kTexDim2D, true, true},
                             {kTexDimMS, false, false}, {kTexDimCube, false, false}, {kTexDimCube, true, false}, {kTexDim3D, false, true}};

const char* elementName(uint64_t e) { return e == kElemFloat ? "float" : e == kElemUint ? "uint" : e == kElemInt ? "int" : "?"; }
const char* dimName(uint64_t d) {
    static const char* const names[] = {"no", "1D", "2D", "3D", "cube", "2D multisample"};
    return d < 6 ? names[d] : "unknown";
}

}  // namespace

Bound boundOf(const Texture* t, uint32_t of) {
    if (t == nullptr) return {};
    if ((of & Bound::kFarAway) != 0 && t->contents() != nullptr) of &= ~uint32_t(Bound::kFarAway);
    return {uint32_t(t->type()), t->info().element, t->usage(), of | Bound::kThere | (t->compressed() ? Bound::kCompressed : 0u)};
}

Refusal checkCpp(const KernelTexture& asked, uint32_t at, const Bound& b) {
    using R = Refusal;
    if ((b.is & Bound::kThere) == 0) return {R::kNothing, 0, {at}};
    const bool image = asked.kind == kTexImage;
    const Shape* s = b.type < std::size(kShapes) ? &kShapes[b.type] : nullptr;
    // (a 3D texture is one whatever the stage says of arrays)
    const bool same = s != nullptr && asked.dim == s->dim && ((asked.isArray != 0) == s->array || s->dim == kTexDim3D);
    const bool flat = same && (asked.levelOf != 0 ? b.type == uint32_t(TextureType::k2D) : s->flat);
    if (!same || (image && (b.is & Bound::kFlatImages) != 0 && !flat)) return {R::kShape, 0, {at, b.type, asked.dim, asked.isArray, image}};
    if (asked.element != b.element) return {R::kElement, 0, {at, b.element, asked.element, image}};
    if (image && (b.is & Bound::kCompressed) != 0) return {R::kRows, 0, {at}};
    // (only what is written is held to the usage: Apple's driver reads a texture made without shader-read usage all the same --
    // PosterBoard's downsample_4_frag_lph samples what it made as a render target alone -- and Metal's validation layer alone minds)
    if (image && asked.write != 0 && (b.usage & kTextureUsageWrite) == 0) return {R::kReadOnly, 0, {at}};
    if ((b.is & Bound::kFarAway) != 0) return {R::kUnmapped, 0, {at}};
    return {};
}

Refusal checkTargetCpp(const KernelTexture& asked, uint32_t samples) {
    // (a multisample target's samples lie side by side: read as a plain one, a pixel is another place of the picture)
    const bool several = asked.dim == kTexDimMS;
    if (samples != 0 && several != (samples > 1)) return {Refusal::kSamples, 0, {asked.fbTarget - 1u, samples, several}};
    return {};
}

std::string words(const Refusal& r, const char* name, const Texture* t) {
    using R = Refusal;
    using refusal::n;
    const std::string who = name, texture = "texture " + n(r.n[0]);
    switch (r.what) {
    case R::kNothing: return who + ": no texture bound at index " + n(r.n[0]);
    case R::kShape:
        return who + " addresses " + texture + " as " + dimName(r.n[2]) + (r.n[3] != 0 ? " array" : "") + (r.n[4] != 0 ? " image" : "") + "; " + texture + " is of type " +
               n(r.n[1]) + (r.n[4] != 0 ? ": stored into are 1D, 2D and 3D textures and arrays of the first two, each as itself" : ": each is read as itself");
    case R::kElement:
        return texture + " is " + (t != nullptr ? t->info().name : "?") + " (" + elementName(r.n[1]) + "); " + who +
               (r.n[3] != 0 ? " stores through it as texture2d<" : " reads it as texture2d<") + elementName(r.n[2]) + ">";
    // (before A7XX nothing stores or loads UBWC through an IBO: turnip's ubwc_possible, tu_image.cc:376-387)
    case R::kRows:
        return who + " addresses " + texture + " as an image, and it is compressed: an image is loaded and stored through linear rows alone on this GPU";
    case R::kReadOnly: return texture + " was made without shader-write usage; " + who + " writes it";
    case R::kUnmapped: return texture + "'s memory is mapped nowhere in this process";
    case R::kSamples:
        return who + " reads [[color(" + n(r.n[0]) + ")]] through framebuffer fetch compiled for " + (r.n[2] != 0 ? "a multisample" : "a single-sample") +
               " target, and the attachment has " + n(r.n[1]) + " sample(s): the program is made for the pass's count (arcturus_engine_program_new_bitcode_samples)";
    default: return "";
    }
}

#ifdef ARCTURUS_ENGINE_RUST
Refusal check(const KernelTexture& asked, uint32_t at, const Bound& bound) { return checkRust(asked, at, bound); }
Refusal checkTarget(const KernelTexture& asked, uint32_t samples) { return checkTargetRust(asked, samples); }
#else
Refusal check(const KernelTexture& asked, uint32_t at, const Bound& bound) { return checkCpp(asked, at, bound); }
Refusal checkTarget(const KernelTexture& asked, uint32_t samples) { return checkTargetCpp(asked, samples); }
#endif

}  // namespace arcturus::engine::texture_state

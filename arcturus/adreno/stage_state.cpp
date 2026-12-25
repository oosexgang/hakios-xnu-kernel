// SPDX-License-Identifier: MIT
#include "adreno/stage_state.hpp"

#include <algorithm>

#include "adreno/a6xx.hpp"
#include "core/refusal.hpp"

namespace arcturus::engine::stage_state {
namespace {

constexpr uint32_t kKernelConstants = 256;   // vec4 a compute stage can have

uint32_t lowest(uint32_t bits) { return uint32_t(__builtin_ctz(bits)); }
// the bits of 32 from N on
uint32_t from(uint32_t n) { return n < 32 ? ~0u << n : 0; }

}  // namespace

State stateOf(const Kernel& k) {
    State s{};
    s.as = State::kKernel;
    s.words = k.numWords, s.units = k.instrlen, s.constants = k.constlen, s.samplers = k.numSamp;
    s.stored = std::max(k.numBufs, k.numIbos), s.buffers = k.numSsbos, s.ubos = k.numUbos;
    s.slots = k.numTextureSlots, s.samplerMask = k.samplerMask;
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        s.sampled |= uint32_t(k.textures[i].kind == kTexSampled) << i;
        s.images |= uint32_t(k.textures[i].kind == kTexImage) << i;
    }
    s.immediatesAt = k.immediatesOffsetVec4, s.immediates = uint32_t((uint64_t(k.numImmediates) + 3) / 4), s.params = k.driverParamsOffsetVec4;
    s.dataUbo = k.constantDataUbo, s.dataAt = k.constantDataOffset, s.dataBytes = k.constantDataSize;
    return s;
}

State stateOf(const Stage& stage) {
    State s = stateOf(stage.k);
    s.stored = stage.k.numIbos;
    if (stage.kind == kStageVertex) {
        s.as = State::kVertex;
        s.has = (stage.clipMask != 0 || stage.cullMask != 0 ? State::kClips : 0) | (stage.writesLayer || stage.writesViewport ? State::kPicks : 0);
        return s;
    }
    auto is = [](uint32_t reg) { return reg != a6xx::kRegidNone; };
    s.prefetches = stage.numSamplerPrefetch;
    std::copy_n(stage.prefetch, kMaxSamplerPrefetch, s.prefetch);
    s.as = State::kFragment;
    s.colours = stage.numColorOutputs;
    s.has = (is(stage.stencilRefRegid) || stage.writesStencilref ? State::kStencilRef : 0) | (is(stage.sampleMaskRegid) || stage.writesSmask ? State::kSampleMask : 0) |
            (is(stage.sampleMaskInRegid) ? State::kReadsMask : 0) | (stage.readsPrimid ? State::kPrimitiveId : 0);
    for (uint32_t i : {a6xx::IJ_PERSP_SAMPLE, a6xx::IJ_PERSP_CENTROID, a6xx::IJ_LINEAR_SAMPLE, a6xx::IJ_LINEAR_CENTROID}) {
        if (a6xx::validReg(stage.ijRegid[i])) s.has |= State::kBarycentrics;
    }
    return s;
}

Private privateOf(const Kernel& k, const PrivateMemory& bound) {
    return {bound.address, k.pvtmemSize, bound.perFiber, k.pvtmemPerWave != 0, bound.perWave};
}

Refusal checkCpp(const State& s) {
    using R = Refusal;
    const bool kernel = s.as == State::kKernel;
    if (s.units == 0 || s.words / 32 < s.units) return {R::kShort, 0, {s.words, s.units}};
    if (kernel && s.constants > kKernelConstants) return {R::kConstants, 0, {s.constants}};
    // (SP_CS_CONFIG.NTEX has 8 bits, SP_xS_CONFIG.NSAMP 5, and a field() is cut to its bits without a word)
    const uint32_t most = kernel ? 255 : 31;
    if (s.samplers > most) return {R::kSamplers, 0, {s.samplers, most}};
    // a device buffer is an IBO, of the 3D pipe's table in a draw, its slot the buffer's index; an image is one after them, and
    // only a dispatch has those
    if (kernel && s.stored > compute::kMaxIbos) return {R::kStored, 0, {s.stored}};
    if (!kernel && (s.stored > s.buffers || s.buffers > kMaxVertexBuffers)) return {R::kStoredImages, 0, {s.stored, s.buffers}};
    if (s.ubos > kMaxVertexBuffers) return {R::kUbos, 0, {s.ubos}};
    if (!kernel && s.images != 0) return {R::kImage, 0, {lowest(s.images)}};
    const uint32_t held = kernel ? kMaxTextureSlots : kMaxDrawTextureSlots;
    if (s.slots > held || (s.samplerMask & from(held)) != 0) return {R::kSlots, 0, {held}};
    if (const uint32_t stray = s.sampled & from(s.slots); stray != 0) return {R::kStray, 0, {lowest(stray), s.slots}};
    if (s.params >= 0) {
        // (subgroup sizes and the density of fragments, a fragment stage's, are worked out by nobody here)
        if (s.as == State::kFragment) return {R::kNoParams, 0, {uint32_t(s.params)}};
        if (uint64_t(uint32_t(s.params)) + (kernel ? 4 : 1) > s.constants) return {R::kParams, 0, {uint32_t(s.params), s.constants}};
    }
    if (s.dataBytes != 0 && ((!kernel && s.dataUbo == 0) || uint64_t(s.dataAt) + s.dataBytes > 4ull * s.words)) return {R::kData, 0, {s.dataBytes}};
    if (s.immediates != 0 && uint64_t(s.immediatesAt) + s.immediates > s.constants) return {R::kImmediates, 0, {s.immediates, s.immediatesAt, s.constants}};
    if (s.colours > kMaxColorOutputs) return {R::kColours, 0, {s.colours}};
    if (s.has != 0) return {R::kHas, 0, {s.has & (0 - s.has)}};
    if (s.prefetches > kMaxSamplerPrefetch) return {R::kPrefetches, 0, {s.prefetches}};
    for (uint32_t i = 0; i < s.prefetches; i++) {
        const SamplerPrefetch& p = s.prefetch[i];
        if (p.bindless != 0) return {R::kBindless, 0, {i}};
        if (p.cmd != a6xx::TEX_PREFETCH_SAM) return {R::kNotASample, 0, {i}};
        // (it reads a stale descriptor where the stage has none)
        if (p.texId > 31 || (s.sampled >> p.texId & 1) == 0 || p.sampId > 31 || (s.samplerMask >> p.sampId & 1) == 0) return {R::kPrefetch, 0, {i, p.texId, p.sampId}};
    }
    return {};
}

Refusal checkPrivateCpp(const Private& p) {
    using R = Refusal;
    if (p.wants == 0) return {};
    if (p.at == 0) return {R::kNoPrivate, 0, {p.wants}};
    // (one too small, or laid out the other way, has one fiber's spills land in the next one's)
    if (p.perFiber < p.wants || p.waves != p.wantsWaves || p.at % 32 != 0) return {R::kPrivate, 0, {p.wants, p.wantsWaves, p.perFiber, p.waves, p.at}};
    return {};
}

std::string words(const Refusal& r, const char* name) {
    using R = Refusal;
    using refusal::n;
    const std::string who = name;
    auto a = [&](uint32_t i) { return n(r.n[i]); };
    auto waves = [&](uint32_t i) { return r.n[i] != 0 ? " laid out a wave" : ""; };
    switch (r.what) {
    case R::kShort: return who + ": " + a(0) + " words do not hold its instrlen of " + a(1) + " units";
    case R::kConstants: return who + " wants " + a(0) + " vec4 of constants: compute has " + n(kKernelConstants) + " on this GPU";
    case R::kSamplers:
        return who + ": numSamp " + a(0) + " does not fit " + (r.n[1] == 255 ? "SP_CS_CONFIG.NTEX's 8" : "SP_xS_CONFIG.NSAMP's 5") + " bits (" + a(1) + " at most)";
    case R::kStored: return who + " has " + a(0) + " buffer slots: the descriptor table holds " + n(compute::kMaxIbos);
    case R::kStoredImages: return who + " has " + a(0) + " IBO slots for " + a(1) + " device buffer(s): images in a draw are not served";
    case R::kUbos: return who + " indexes " + a(0) + " constant buffers: Metal's buffer table has " + n(kMaxVertexBuffers);
    case R::kImage: return who + " stores through texture " + a(0) + " as an image: images in a draw (the 3D IBO table) are not served";
    case R::kSlots: return who + " names texture or sampler indices past " + n(r.n[0] - 1) + ": the tables hold " + a(0);
    case R::kStray: return who + " samples texture " + a(0) + " past its numTextureSlots of " + a(1) + ": the stage's tables disagree";
    case R::kNoParams: return who + " reads driver params at vec4 " + a(0) + ": only a vertex stage's are served";
    case R::kParams: return who + ": its driver params at vec4 " + a(0) + " run past its constlen of " + a(1);
    case R::kData: return who + " carries " + a(0) + " bytes of constant data that no UBO of ir3's reads, or outside its words";
    case R::kImmediates: return who + ": " + a(0) + " vec4 of constants at " + a(1) + " run past its constlen of " + a(2);
    case R::kColours: return who + " writes " + a(0) + " colour output(s): " + n(kMaxColorOutputs) + " at most are served";
    case R::kHas:
        switch (r.n[0]) {
        case State::kClips: return who + " writes clip or cull distances: not served";
        case State::kPicks: return who + " writes a layer or viewport index: not served";
        case State::kStencilRef: return who + " writes a stencil reference: no stencil attachment is served";
        case State::kSampleMask: return who + " writes a sample mask: no multisampling is served";
        case State::kReadsMask: return who + " reads the sample mask: not served";
        case State::kBarycentrics: return who + " reads centroid or per-sample barycentrics: no multisampling is served";
        default: return who + " reads the primitive id: not served";
        }
    case R::kNoPrivate: return who + " wants " + a(0) + " bytes of private memory a fiber and none is bound";
    case R::kPrivate: return who + " wants " + a(0) + " bytes of private memory a fiber" + waves(1) + ": the private memory bound has " + a(2) + waves(3) + " at " + a(4);
    case R::kPrefetches: return who + " has " + a(0) + " texture prefetches: ir3 makes at most " + n(kMaxSamplerPrefetch);
    case R::kBindless: return who + "'s prefetch " + a(0) + " is bindless: the textures here are SB6_FS_TEX tables";
    case R::kNotASample: return who + "'s prefetch " + a(0) + " is not a plain sample (TEX_PREFETCH_SAM): no other prefetch is written here";
    case R::kPrefetch: return who + "'s prefetch " + a(0) + " samples texture " + a(1) + " with sampler " + a(2) + ": not a texture and a sampler the FS declares";
    default: return "";
    }
}

#ifdef ARCTURUS_ENGINE_RUST
Refusal check(const State& s) { return checkRust(s); }
Refusal checkPrivate(const Private& p) { return checkPrivateRust(p); }
#else
Refusal check(const State& s) { return checkCpp(s); }
Refusal checkPrivate(const Private& p) { return checkPrivateCpp(p); }
#endif

}  // namespace arcturus::engine::stage_state

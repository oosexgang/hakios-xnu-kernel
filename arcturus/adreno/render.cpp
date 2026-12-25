// A draw checked and made into numbers (render.hpp's encode and encodeInPass), and a pass's draws run tile by tile
// (encodeGmem), as compute.cpp encodes a dispatch: the refusals first, by name, then the table, then what draw_packets.hpp
// writes the packets from. On this machine the fake GPU (fake_gpu.cpp) holds the stream together; on a phone
// arcturus-engine-probe measures it.
//
// SPDX-License-Identifier: MIT
#include "core/render.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "adreno/a6xx.hpp"
#include "adreno/draw_buffers.hpp"
#include "adreno/draw_packets.hpp"
#include "core/texture.hpp"
#include "adreno/packets.hpp"
#include "core/refusal.hpp"
#include "adreno/render_pass.hpp"
#include "adreno/tile_packets.hpp"

namespace arcturus::engine::render {

namespace {

using namespace a6xx;
using namespace packets;
using draw_packets::kCopiesAt;
using draw_packets::kFsSamplersAt;
using draw_packets::kFsTexturesAt;
using draw_packets::kIbosAt;
using draw_packets::kVsSamplersAt;
using draw_packets::kVsTexturesAt;
using draw_packets::VertexFetch;
using refusal::n;
using refusal::refuse;

constexpr uint32_t when(bool on, uint32_t bits) { return on ? bits : 0u; }

const char* stageName(const Stage& s) {
    return s.k.name != nullptr ? s.k.name : s.kind == kStageVertex ? "the vertex stage" : s.kind == kStageTessEval ? "the post-tessellation stage" : "the fragment stage";
}

// a stage's name at the head of a refusal's sentence, its string made only when one is (a std::string of it at the top
// of vertexFetch and stageTextures was an allocation for each, every draw)
struct StageNameOf {
    const Stage& s;
};
std::string operator+(StageNameOf a, const char* b) { return std::string(stageName(a.s)) + b; }
std::string operator+(const std::string& a, StageNameOf b) { return a + stageName(b.s); }

// The colour target as RB_MRT[0], SP_FS_MRT_REG[0] and the sRGB registers name it, off the Texture's own fields: the
// format's .rb column is its .tex one for every served format (fd6_format_table.c's VTC rows: RGBA8 :163, BGRA8 :174,
// R32Uint :132, R32Float :136, RGBA16F :249, RGBA32F :284, so FormatInfo::fmt6 and swap are the colour ones too), the
// pitch is the layout's (texturePitch), the layer size the buffer's length (layerBytes2d, 4096-aligned, fdl6_view_init's
// layer_size at fd6_view.c:192), the base the buffer's address (64-aligned by the layout), BASE_GMEM 0 in sysmem
// (r3d_dst, tu_clear_blit.cc:1400). COLOR_UINT/SINT for the pure-integer formats (fd6_view.c:415-418). (texture.hpp
// declares no method for this; texture_test holds the same fields through the same encoders to the 64x64 literals.)
struct MrtWords {
    draw_packets::Colour words;
    bool srgb;
};

// (at mip level LEVEL: its address and its pitch -- fdl6_view_init's base_miplevel, the RB told the level alone)
MrtWords mrtWords(const Texture& t, uint32_t level, uint32_t slice = 0) {
    const FormatInfo& f = t.info();
    const TextureLevel L = t.level(level);
    MrtWords m{};
    // (a layer, a face or a depth plane: the slices are one 2D layout each, sliceBytes apart -- fd6_layout.c's layer_size)
    const uint64_t base = t.levelAddress(level) + (slice != 0 ? uint64_t(slice) * t.sliceBytes() : 0);
    // (a compressed one tiled, its components WZYX whatever the format's swap: "CCU ignores swap and always uses WZYX
    // when tiled", fd6_pipe2swap in fd6_format_table.c:370-375, which is what the sampled view reads it with)
    m.words.info = rbMrtBufInfo(colorFmt(f), t.compressed() ? TILE6_3 : TILE6_LINEAR, t.compressed() ? WZYX : f.swap);
    if (t.compressed()) {
        // its flag buffer, as tu6_emit_mrt / fd6 emit_mrt write it (fd6_view.c's FLAG_BUFFER_PITCH: the pitch, the layer
        // size over 4); RB_RENDER_CNTL.FLAG_MRTS turns its use on -- in a tile too, where turnip writes the same words
        // (tu6_emit_mrt and tu6_emit_render_cntl serve both modes)
        m.words.flagLo = uint32_t(t.flagAddress());
        m.words.flagHi = uint32_t(t.flagAddress() >> 32);
        m.words.flagPitch = A6XX_RB_MRT_FLAG_BUFFER_PITCH_PITCH(t.flagPitch()) | A6XX_RB_MRT_FLAG_BUFFER_PITCH_ARRAY_PITCH(t.flagLayerSize() >> 2);
    }
    m.words.pitch = rbMrtPitch(uint32_t(L.pitch));
    m.words.layer = rbMrtArrayPitch(uint32_t(t.buffer()->length()));
    m.words.lo = uint32_t(base);
    m.words.hi = uint32_t(base >> 32);
    m.words.shader = spFsMrtReg(colorFmt(f), f.element == kElemInt, f.element == kElemUint);
    m.srgb = f.srgb;
    return m;
}

// what both stages share with a compute Kernel, refused as compute.cpp refuses it, plus what the first draw does not
// serve in either stage (render.hpp's list)
bool checkStage(const Stage& s, std::string* why) {
    const Kernel& k = s.k;
    auto name = [&s]() { return std::string(stageName(s)); };   // (built only for a refusal: a string a draw is an allocation a draw)
    if (k.instrlen == 0 || uint64_t(k.numWords) * 4 < uint64_t(k.instrlen) * 128) {
        return refuse(why, name() + ": " + n(k.numWords) + " words do not hold its instrlen of " + n(k.instrlen) + " units");
    }
    if (k.numSamp > 31) {
        return refuse(why, name() + ": numSamp " + n(k.numSamp) + " does not fit SP_xS_CONFIG.NSAMP's 5 bits (31 at most)");
    }
    // A `constant` buffer is a range ir3 pushes or an ldc through a UBO descriptor (uboDescriptors); a `device` one an
    // SSBO through the 3D pipeline's IBO table (gfxIbos), its slots the Metal buffer indices; images there are not served
    if (k.numIbos > k.numSsbos || k.numSsbos > kMaxVertexBuffers) {
        return refuse(why, name() + " has " + n(k.numIbos) + " IBO slots for " + n(k.numSsbos) + " device buffer(s): images in a draw are not served");
    }
    if (k.numUbos > kMaxVertexBuffers) {
        return refuse(why, name() + " indexes " + n(k.numUbos) + " constant buffers: Metal's buffer table has " + n(kMaxVertexBuffers));
    }
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        if (k.textures[i].kind == kTexImage) {
            // an image is an IBO of the 3D pipe, the same table a device buffer needs (above)
            return refuse(why, name() + " stores through texture " + n(i) + " as an image: images in a draw (the 3D IBO table) are not served");
        }
    }
    if (k.numTextureSlots > kMaxDrawTextureSlots || (k.samplerMask >> kMaxDrawTextureSlots) != 0) {
        return refuse(why, name() + " names texture or sampler indices past " + n(kMaxDrawTextureSlots - 1) + ": the tables hold " + n(kMaxDrawTextureSlots));
    }
    for (uint32_t i = k.numTextureSlots; i < kMaxTextureSlots; i++) {
        if (k.textures[i].kind == kTexSampled) {
            return refuse(why, name() + " samples texture " + n(i) + " past its numTextureSlots of " + n(k.numTextureSlots) + ": the stage's tables disagree");
        }
    }
    if (k.driverParamsOffsetVec4 >= 0 && s.kind != kStageVertex) {
        // an FS's driver params (subgroup size, the fragment density words) are not worked out here
        return refuse(why, name() + " reads driver params at vec4 " + n(uint32_t(k.driverParamsOffsetVec4)) + ": only a vertex stage's are served");
    }
    if (k.driverParamsOffsetVec4 >= 0 && uint32_t(k.driverParamsOffsetVec4) + 1 > k.constlen) {
        return refuse(why, name() + ": its driver params at vec4 " + n(uint32_t(k.driverParamsOffsetVec4)) + " run past its constlen of " + n(k.constlen));
    }
    if (k.constantDataSize != 0 && (k.constantDataUbo == 0 || uint64_t(k.constantDataOffset) + k.constantDataSize > 4ull * k.numWords)) {
        return refuse(why, name() + " carries " + n(k.constantDataSize) + " bytes of constant data that no UBO of ir3's reads, or outside its words");
    }
    uint32_t immUnits = (k.numImmediates + 3) / 4;
    if (immUnits != 0 && k.immediatesOffsetVec4 + immUnits > k.constlen) {
        return refuse(why, name() + ": " + n(immUnits) + " vec4 of constants at " + n(k.immediatesOffsetVec4) + " run past its constlen of " + n(k.constlen));
    }
    return true;
}

// A stage's buffers as they are bound, as numbers: TO has kMaxVertexBuffers
draw_buffers::Span<draw_buffers::Bound> boundOf(const Bindings& b, draw_buffers::Bound* to) {
    const size_t count = std::min<size_t>(b.buffers.size(), kMaxVertexBuffers);
    for (size_t i = 0; i < count; i++) {
        const Binding& x = b.buffers[i];
        if (x.buffer == nullptr) {
            to[i].at = 0;
            continue;
        }
        to[i] = {x.buffer->gpuAddress(), x.offset, x.buffer->length(), static_cast<const uint8_t*>(x.buffer->contents()), x.buffer->bo().size()};
    }
    return {to, count};
}

draw_buffers::Vertices verticesOf(const Stage& vs, const VertexDescriptor& vd, const Draw& draw, draw_buffers::Span<draw_buffers::Bound> bound) {
    draw_buffers::Vertices v;
    v.bound = bound;
    v.inputs = {vs.inputs, std::min(vs.numInputs, kMaxStageInputs)};
    v.how = &vd;
    v.first = draw.vertexStart, v.count = draw.vertexCount;
    v.firstInstance = draw.baseInstance, v.instances = draw.instanceCount;
    v.is = when(draw.indexBuffer != nullptr, draw_buffers::Vertices::kIndexed) | when(draw.indirect != nullptr, draw_buffers::Vertices::kIndirect);
    return v;
}

draw_buffers::Stage constantsOf(const Stage& s, uint64_t program, draw_buffers::Span<draw_buffers::Bound> bound) {
    draw_buffers::Stage c;
    c.bound = bound;
    c.ranges = {s.k.uboRanges, std::min(s.k.numUboRanges, kMaxUboRanges)};
    c.words = {s.k.words, s.k.numWords};
    c.program = program;
    c.constants = s.k.constlen, c.ubos = s.k.numUbos, c.stored = s.k.numSsbos;
    c.dataUbo = s.k.constantDataUbo, c.dataAt = s.k.constantDataOffset, c.dataBytes = s.k.constantDataSize;
    return c;
}

}  // namespace

bool checkAttributes(const Stage& vs, const VertexDescriptor& vd, const Draw& draw, const Bindings& b, std::string* why) {
    static thread_local VertexFetch f;
    draw_buffers::Bound bound[kMaxVertexBuffers];
    const draw_buffers::Refusal r = draw_buffers::fetch(verticesOf(vs, vd, draw, boundOf(b, bound)), &f);
    return r.what == draw_buffers::Refusal::kNone || refuse(why, draw_buffers::words(r, stageName(vs), vs.k.constlen));
}

namespace {

// The FS's texture and sampler tables, Gallium's FS_TEX group (fd6_texture.cc:575-687 with SB6_FS_TEX, SP_FS_TEX_*):
// the descriptors of the sampled textures at their Metal indices (64 bytes each; a slot the FS does not sample a zero
// descriptor, Gallium's dummy_view), and at least one sampler descriptor whenever a texture is loaded (16 bytes each, a
// slot without a sampler zeros, dummy_sampler) -- compute's rule (compute.cpp), the table in the pass's kTableFsAt.
// Every prefetch's slots must name a loaded texture and a bound sampler: the prefetch reads them before the FS's
// first instruction, and a slot past the count would be a stale descriptor.
// The VS's, the same group into SB6_VS_TEX by CP_LOAD_STATE6_GEOM with SP_VS_TEX_* (fd6_texture.cc's VS_TEX): past the
// FS's, as the VS's own part of the table is the 3D IBO table's (kIbosAt) and full with it.
static_assert(kVsTexturesAt % 64 == 0 && kVsSamplersAt + kMaxDrawTextureSlots * 16 <= kTableFsAt + 4096, "the two stages' tables fit the FS's part of the pass's table");
// ...and past them the copies of the constant ranges bound where the command processor cannot load from (shader_packets::Range)
constexpr uint32_t kCopiesEnd = kTableFsAt + 4096;
static_assert(kCopiesAt % 16 == 0 && kCopiesAt < kCopiesEnd, "room for the constant copies, 16-aligned");

struct StageTextures {
    uint32_t numTex = 0, numSamp = 0;
    uint32_t texWords[kMaxDrawTextureSlots][16] = {};
    uint32_t sampWords[kMaxDrawTextureSlots][4] = {};
};

const char* elementOf(uint8_t e) { return e == kElemFloat ? "float" : e == kElemUint ? "uint" : e == kElemInt ? "int" : "?"; }

bool stageTextures(const Stage& fs, const Bindings& b, const RenderPass& pass, StageTextures* out, std::string* why, const GmemPlan* gmem = nullptr) {
    const Kernel& k = fs.k;
    const StageNameOf name{fs};
    out->numTex = k.numTextureSlots;
    out->numSamp = 0;
    if (out->numTex == 0) {
        if (fs.numSamplerPrefetch != 0) {
            return refuse(why, name + " prefetches a texture and loads none: ir3's tables disagree");
        }
        return true;
    }
    for (uint32_t t = 0; t < out->numTex; t++) {
        const KernelTexture& kt = k.textures[t];
        if (kt.kind != kTexSampled) {
            std::memset(out->texWords[t], 0, sizeof(out->texWords[t]));
            continue;
        }
        if (kt.fbTarget != 0) {
            // a framebuffer fetch's slot (compiler.cpp: lowerFbRead): the attachment it reads, at the level the pass draws
            const Attachment a = attachmentOf(pass, kt.fbTarget - 1u);
            if (a.texture == nullptr) {
                return refuse(why, name + " reads [[color(" + n(kt.fbTarget - 1u) + ")]] through framebuffer fetch and the pass has no colour attachment " +
                                       n(kt.fbTarget - 1u));
            }
            if (a.slice != 0) {
                return refuse(why, name + " reads [[color(" + n(kt.fbTarget - 1u) + ")]] through framebuffer fetch from slice " + n(a.slice) +
                                       ": a fetch from a layer, face or plane past the first is not served");
            }
            // A multisample attachment is read a sample at a time, as the 2D multisample texture it is (its samples side by
            // side in its tiles: a 2D texel fetch at the pixel reads another place of the picture), by a stage compiled
            // for it (compiler.cpp lowerFbRead: kTexDimMS, txf_ms of the sample the stage runs for)
            const bool msFetch = kt.dim == kTexDimMS;
            if (msFetch != (a.texture->samples() > 1)) {
                return refuse(why, name + " reads [[color(" + n(kt.fbTarget - 1u) + ")]] through framebuffer fetch compiled for " +
                                       (msFetch ? "a multisample" : "a single-sample") + " target, and the attachment has " + n(a.texture->samples()) +
                                       " sample(s): the program is made for the pass's count (arcturus_engine_program_new_bitcode_samples)");
            }
            TexConst d = msFetch ? a.texture->sampledDescriptor() : a.texture->levelDescriptor(a.level);
            if (gmem != nullptr) {
                // In a tile the attachment is its bin in GMEM, which the fetch reads where the draws before it in the
                // tile left it (tu_emit_input_attachments' patch for GMEM): GMEM's layout, the bin's width a row, the bin
                // at GMEM's base (0 on this chip: the kernel's GMEM_BASE, as Linux answers for the A650 family) plus the
                // attachment's place; the TP takes the tile's corner off the coordinates (SP_TP_WINDOW_OFFSET). No
                // swap: GMEM holds the components in the RB's order, and the store puts the swap back.
                // A multisample one keeps its descriptor's sample count, its row the bin's width of all its samples
                // (turnip's cpp: the format's bytes times the samples), and is read a sample at a time as in memory.
                d.dword[0] &= ~(A6XX_TEX_CONST_0_TILE_MODE__MASK | A6XX_TEX_CONST_0_SWAP__MASK);
                d.dword[0] |= A6XX_TEX_CONST_0_TILE_MODE(TILE6_2);
                d.dword[2] = A6XX_TEX_CONST_2_TYPE(A6XX_TEX_2D) | A6XX_TEX_CONST_2_PITCH(gmem->binW * a.texture->info().bytesPerPixel * a.texture->samples());
                d.dword[3] = 0;
                d.dword[4] = gmem->base[kt.fbTarget - 1u];
                d.dword[5] &= A6XX_TEX_CONST_5_DEPTH__MASK;
                for (uint32_t w = 6; w < 16; w++) d.dword[w] = 0;
            }
            memcpy(out->texWords[t], d.dword, sizeof d.dword);
            continue;
        }
        if (t >= b.textures.size() || b.textures[t] == nullptr) {
            return refuse(why, name + ": no texture bound at index " + n(t));
        }
        const Texture* tex = b.textures[t];
        if (kt.isNull || ((b.nullMask >> t) & 1) != 0) {
            // The null texture's slot, bound by the draw (CommandQueue::nullTexture), and sampled in whatever dimension
            // and class the shader asked for it in -- fixed_frag_lph_cph asks as 2D and as 3D through the one slot, and
            // the table has no 17th for a second descriptor. One 2D 1x1 descriptor serves both: on the phone a 3D sample
            // through it reads its one texel as the 2D sample does (probe 9s), so whatever is in that texel is what both read.
            TexConst d = tex->sampledDescriptor();
            memcpy(out->texWords[t], d.dword, sizeof d.dword);
            continue;
        }
        if (!tex->isShaped(kt)) {
            return refuse(why, name + " samples texture " + n(t) + " as " +
                                   (kt.dim == kTexDim1D ? "1D" : kt.dim == kTexDim2D ? "2D" : kt.dim == kTexDim3D ? "3D" : kt.dim == kTexDimCube ? "a cube" : kt.dim == kTexDimMS ? "2D multisample" : "another kind") +
                                   (kt.isArray ? " array" : "") + " and texture " + n(t) + " is of type " + n(uint32_t(tex->type())) +
                                   ": 1D, 2D, 2D array, 2D multisample, cube and 3D, each as itself, are served in a draw");
        }
        if (kt.element != tex->info().element) {
            return refuse(why, "texture " + n(t) + " is " + tex->info().name + " (" + elementOf(tex->info().element) + "); " + name + " reads it as texture2d<" +
                                   elementOf(kt.element) + ">");
        }
        // (a texture made without shader-read usage is sampled all the same, as Apple's driver samples it -- Metal's
        // tests layer alone holds a draw to the usage: PosterBoard's downsample_4_frag_lph samples a target it made
        // as a render target only, and the draw was refused; a colour texture's layout here is the same whatever its usage)
        TexConst d = tex->sampledDescriptor();
        memcpy(out->texWords[t], d.dword, sizeof d.dword);
    }
    out->numSamp = 1;
    for (uint32_t m = 0; m < kMaxDrawTextureSlots; m++) {
        if ((k.samplerMask >> m) & 1) out->numSamp = m + 1;
    }
    for (uint32_t m = 0; m < out->numSamp; m++) {
        if (((k.samplerMask >> m) & 1) == 0) {
            std::memset(out->sampWords[m], 0, sizeof(out->sampWords[m]));
            continue;
        }
        if (m >= b.samplers.size() || b.samplers[m] == nullptr) {
            // nothing bound: Metal leaves a sample through it undefined, and an uber shader declares samplers a draw does
            // not reach. All-zero words are a valid sampler (nearest, repeat), so what such a slot reads is defined here.
            memset(out->sampWords[m], 0, 16);
            continue;
        }
        memcpy(out->sampWords[m], b.samplers[m]->words, 16);
    }
    if (fs.numSamplerPrefetch > kMaxSamplerPrefetch) {
        return refuse(why, name + " has " + n(fs.numSamplerPrefetch) + " texture prefetches: ir3 makes at most " + n(kMaxSamplerPrefetch));
    }
    for (uint32_t i = 0; i < fs.numSamplerPrefetch; i++) {
        const SamplerPrefetch& pf = fs.prefetch[i];
        if (pf.bindless != 0) {
            return refuse(why, name + "'s prefetch " + n(i) + " is bindless: the textures here are SB6_FS_TEX tables");
        }
        if (pf.cmd != TEX_PREFETCH_SAM) {
            return refuse(why, name + "'s prefetch " + n(i) + " is not a plain sample (TEX_PREFETCH_SAM): no other prefetch is written here");
        }
        if (pf.texId >= out->numTex || k.textures[pf.texId].kind != kTexSampled || ((k.samplerMask >> pf.sampId) & 1) == 0) {
            return refuse(why, name + "'s prefetch " + n(i) + " samples texture " + n(pf.texId) + " with sampler " + n(pf.sampId) +
                                   ": not a texture and a sampler the FS declares");
        }
    }
    return true;
}

static_assert((kTableFsAt - kTableVsAt) / 64 >= kMaxVertexBuffers, "the table holds an IBO per Metal buffer index");

// Colour attachment 0's blend as RB_MRT_CONTROL[0] and RB_MRT_BLEND_CONTROL[0] hold it (tu6_emit_blend,
// tu_pipeline.cc:2975-3063): MTLBlendOperation's numbers are VkBlendOp's, which turnip passes through as the opcode
// (tu6_blend_op, tu_util.h:288-291); MTLBlendFactor goes through the table below onto adreno_rb_blend_factor, the
// way tu6_blend_factor maps Vulkan's (tu_util.h:246-271); MTLColorWriteMask's bits run Red 8 .. Alpha 1, the
// component enable's Red 1 .. Alpha 8.
bool blendWords(const ColorBlend& b, const FormatInfo& f, draw_packets::Blend* out, std::string* why) {
    static const adreno_rb_blend_factor kFactor[] = {
        FACTOR_ZERO, FACTOR_ONE, FACTOR_SRC_COLOR, FACTOR_ONE_MINUS_SRC_COLOR, FACTOR_SRC_ALPHA, FACTOR_ONE_MINUS_SRC_ALPHA,
        FACTOR_DST_COLOR, FACTOR_ONE_MINUS_DST_COLOR, FACTOR_DST_ALPHA, FACTOR_ONE_MINUS_DST_ALPHA, FACTOR_SRC_ALPHA_SATURATE,
        FACTOR_CONSTANT_COLOR, FACTOR_ONE_MINUS_CONSTANT_COLOR, FACTOR_CONSTANT_ALPHA, FACTOR_ONE_MINUS_CONSTANT_ALPHA,
        // 15 to 18, the second source colour of dual-source blending ([[color(0), index(1)]]), as tu6_blend_factor maps them
        FACTOR_SRC1_COLOR, FACTOR_ONE_MINUS_SRC1_COLOR, FACTOR_SRC1_ALPHA, FACTOR_ONE_MINUS_SRC1_ALPHA,
    };
    if (b.writeMask > 0xf) {
        return refuse(why, "a colour write mask of " + n(b.writeMask) + ": MTLColorWriteMask has the four bits Red 8, Green 4, Blue 2, Alpha 1");
    }
    uint32_t components = 0;
    for (uint32_t c = 0; c < 4; c++) {
        if (b.writeMask & (8u >> c)) components |= 1u << c;
    }
    out->control = rbMrtControl(components);
    if (!b.enabled) {
        return true;   // RB_MRT_BLEND_CONTROL 0 as turnip writes it for an attachment that does not blend
    }
    if (f.element != kElemFloat) {
        return refuse(why, std::string("blending into ") + f.name + ": an integer format has no blend (Metal refuses the pipeline too)");
    }
    const uint32_t factors[4] = {b.srcRgb, b.dstRgb, b.srcAlpha, b.dstAlpha};
    static const char* const kWhich[4] = {"source RGB", "destination RGB", "source alpha", "destination alpha"};
    for (int i = 0; i < 4; i++) {
        if (factors[i] > 18) {
            return refuse(why, std::string("the ") + kWhich[i] + " blend factor " + n(factors[i]) + ": MTLBlendFactor runs 0 to 18");
        }
    }
    if (b.rgbOp > 4 || b.alphaOp > 4) {
        return refuse(why, "blend operation " + n(b.rgbOp > 4 ? b.rgbOp : b.alphaOp) + ": MTLBlendOperation runs Add 0 to Max 4");
    }
    out->control |= A6XX_RB_MRT_CONTROL_BLEND | A6XX_RB_MRT_CONTROL_BLEND2;
    out->factors = A6XX_RB_MRT_BLEND_CONTROL_RGB_SRC_FACTOR(kFactor[b.srcRgb]) |
                           A6XX_RB_MRT_BLEND_CONTROL_RGB_BLEND_OPCODE(a3xx_rb_blend_opcode(b.rgbOp)) |
                           A6XX_RB_MRT_BLEND_CONTROL_RGB_DEST_FACTOR(kFactor[b.dstRgb]) |
                           A6XX_RB_MRT_BLEND_CONTROL_ALPHA_SRC_FACTOR(kFactor[b.srcAlpha]) |
                           A6XX_RB_MRT_BLEND_CONTROL_ALPHA_BLEND_OPCODE(a3xx_rb_blend_opcode(b.alphaOp)) |
                           A6XX_RB_MRT_BLEND_CONTROL_ALPHA_DEST_FACTOR(kFactor[b.dstAlpha]);
    return true;
}

// A stage's numbers for the packets: WHICH of TAKEN's is it, 1 for the fragment stage
void shaderOf(const Stage& s, const Bindings& b, const draw_buffers::Taken& taken, uint32_t which, uint64_t code, const StageTextures& textures,
              draw_packets::Shader* out) {
    using draw_packets::Shader;
    out->code = code;
    if (s.k.pvtmemSize != 0) {
        const PrivateMemory& pm = b.privateMemory;
        out->privateAt = pm.address;
        out->privatePerFiber = pm.perFiber;
        out->privatePerSp = pm.perSp;
        out->privatePerWave = pm.perWave;
    }
    out->immediates = {s.k.immediates, s.k.numImmediates};
    out->immediatesAt = s.k.immediatesOffsetVec4;
    out->ranges = {taken.ranges[which], taken.rangeCount[which]};
    out->ubos = {taken.ubos[which], taken.uboWords[which]};
    out->instructions = s.k.instrlen;
    out->constants = s.k.constlen;
    out->samplers = s.k.numSamp;
    out->buffers = s.k.numSsbos;
    out->full = uint32_t(s.k.maxReg + 1);
    out->half = uint32_t(s.k.maxHalfReg + 1);
    out->branches = s.k.branchstackHw;
    out->is = (s.k.mergedRegs ? Shader::kMerged : 0u) | (s.k.earlyPreamble ? Shader::kEarlyPreamble : 0u) | (s.k.doubleThreadsize ? Shader::kDoubled : 0u) |
              (s.needFullQuad ? Shader::kWholeQuads : 0u) | (s.needPixlod ? Shader::kLods : 0u);
    out->textures = textures.numTex;
    out->textureSamplers = textures.numSamp;
}

// A draw as numbers and all they name, kept for the thread's next with its memory: one variable of the thread, as each is a
// call to find
struct Scratch {
    draw_buffers::Bound vsBound[kMaxVertexBuffers], fsBound[kMaxVertexBuffers];
    draw_buffers::Taken taken;
    uint32_t words[draw_buffers::kWords];   // (of TAKEN's ranges)
    VertexFetch fetch;
    StageTextures vsTex, fsTex;
    Linkage link;
    draw_packets::Colour colours[kMaxColorOutputs];
    draw_packets::Blend blends[kMaxColorOutputs];
    draw_packets::Fragment fragment;
    draw_packets::Depth depth;
    draw_packets::Draw draw;
};

// A draw checked and made into numbers, SCRATCH.draw: either a WHOLE pass (the batch start, the pass begin and the clears
// go to it, and the draw and the tail are to follow) or inside a pass encodeBegin opened (TABLE is then the draw's own,
// holding only its descriptors; the pass's table, which the batch start pointed the border colours at and the tail writes,
// is the pass's). SHARES: what the program and pass alone decide is to go apart (draw_packets::Draw's apart).
bool prepare(Scratch& scratch, const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings,
             const Bindings& fsBindings, uint64_t vsProgram, uint64_t fsProgram, uint64_t table, uint8_t* tableCpu, std::string* why,
             const Options& oIn, pm4::Stream* whole, const GmemPlan* gmem = nullptr, bool afterFetch = false, bool shares = false,
             bool staticsCached = false) {
    const Options& o = oIn;
    // The blocks this draw writes. What the program and pass alone decide goes apart when it SHARES it, and is not written
    // at all when it is a group already (encodeInPass), but for the blocks the bisect took out of the static groups (01.12),
    // which stay with the draw's own words
    using namespace draw_packets;
    constexpr uint32_t kShared = kDepth | kColours | kSamples | kRenderControl | kLrz | kConfig | kVsCode | kFsCode | kVaryings | kFsInputs | kFsOutputs;
    static_assert(kDepth == kStaticsZs && kColours == kStaticsMrt && kSamples == kStaticsMsaa && kRenderControl == kStaticsRenderCntl && kLrz == kStaticsLrz &&
                  kConfig == kStaticsProgramConfig && kVsCode == kStaticsPrograms && kVaryings == kStaticsVpc && kFsInputs == kStaticsFsInputs &&
                  kFsOutputs == kStaticsFsOutputs);
    uint32_t kept = uint32_t(oIn.staticsExcludeLo) | uint32_t(oIn.staticsExcludeHi) << 8;
    if (kept & kVsCode) kept |= kFsCode;
    const uint32_t apart = shares ? kShared & ~kept : 0u;
    uint32_t blocks = when(o.zsNone || pass.depth != nullptr, kDepth) | when(o.mrt, kColours) | when(o.msaaOff, kSamples) | when(o.renderCntl, kRenderControl) |
                      when(o.lrzOff, kLrz) | when(o.programConfig, kConfig | kBuffers) | when(o.programVs, kVsCode | kVsConstants) |
                      when(o.programFs, kFsCode | kFsConstants) | when(o.fsTextures, kFsTextures) | when(o.vsTextures, kVsTextures) | when(o.vfd, kFetch) |
                      when(o.vpc, kVaryings) | when(o.fsInputs, kFsInputs) | when(o.fsOutputs, kFsOutputs) | when(o.rast, kRaster) |
                      when(o.viewportScissor, kViewport) | when(o.blendZsa, kBlending);
    if (staticsCached) blocks &= ~(kShared & ~kept);
    const Stage& vs = program.vs;
    const Stage& fs = program.fs;
    // A [[color(n)]] the pass has no attachment n for is written nowhere: Metal leaves that pipeline slot's format Invalid
    // and discards the output (CoreAnimation's fixed_frag_lph_cpf writes three into passes of one). Track live outputs
    // in a bitmask instead of copying the entire ~1.6 KB Stage struct on every draw call.
    uint32_t activeColorMask = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (fs.colorRegid[i] == kRegidNone) continue;
        if ((i == 1 && fs.dualSrcBlend) || (attachmentOf(pass, i).texture != nullptr && !((o.deadMrt >> i) & 1))) {
            activeColorMask |= 1u << i;
        }
    }
    // --- the two stages ---
    if (vs.kind != kStageVertex) {
        return refuse(why, std::string(stageName(vs)) + " is not a vertex stage");
    }
    if (fs.kind != kStageFragment) {
        return refuse(why, std::string(stageName(fs)) + " is not a fragment stage");
    }
    // (the stages, the target and the link checked by the draw that made the static group this one sets: the same program
    // and pass -- encodeInPass's STATICS_CACHED)
    if (!staticsCached && (!checkStage(vs, why) || !checkStage(fs, why))) {
        return false;
    }
    auto& [vsBound, fsBound, taken, words, fetch, vsTex, fsTex, link, colours, blends, fragment, depth, d] = scratch;
    if (vs.k.constlen + fs.k.constlen > kMaxConstPipeline) {
        // ir3_compiler.c:185-188 max_const_pipeline = 512 vec4 for gen 6; ir3_trim_constlen (tu_pipeline.cc:2207) trims
        // a pipeline over it, here the sum is refused instead
        return refuse(why, "the two stages need " + n(vs.k.constlen + fs.k.constlen) + " vec4 of constants together (" + n(vs.k.constlen) + " + " +
                               n(fs.k.constlen) + "): the pipeline has " + n(kMaxConstPipeline) + " (ir3_compiler.c max_const_pipeline)");
    }
    // each stage's constants and device buffers out of its own [[buffer(n)]] table (Metal's setVertexBuffer /
    // setFragmentBuffer), and the VS's [[stage_in]] attributes through the pipeline's vertex descriptor
    {
        const auto vsb = boundOf(vsBindings, vsBound), fsb = boundOf(fsBindings, fsBound);
        const draw_buffers::Draw of{constantsOf(vs, vsProgram, vsb), constantsOf(fs, fsProgram, fsb), verticesOf(vs, program.vertexDescriptor, draw, vsb),
                                    program.fsIboBase, kCopiesAt, kCopiesEnd};
        const draw_buffers::Refusal r = draw_buffers::take(of, &taken, &fetch, words);
        if (r.what != draw_buffers::Refusal::kNone) {
            const Stage& s = r.stage != 0 ? fs : vs;
            return refuse(why, draw_buffers::words(r, stageName(s), s.k.constlen));
        }
    }

    if (vs.clipMask != 0 || vs.cullMask != 0) {
        return refuse(why, std::string(stageName(vs)) + " writes clip or cull distances: not served");
    }
    if (vs.writesLayer || vs.writesViewport) {
        return refuse(why, std::string(stageName(vs)) + " writes a layer or viewport index: not served");
    }
    // Up to eight colour outputs, with gaps: CoreAnimation's fixed_frag_lph_cph writes [[color(fc_dest_index)]] alone --
    // [[color(1)]] beside an attachment 0 it reads through framebuffer fetch. A slot below the highest that the FS does
    // not write is an RB_MRT entry with nothing to write (no register, no components, no write mask), as turnip leaves
    // an attachment a subpass does not write; each slot it writes goes into an attachment of its own.
    // A stage that writes no colour at all is CoreAnimation's path_edges_fragment, run for the stencil it leaves: it is
    // drawn as one slot nothing is written to, the same entry a gap gets, so attachment 0 keeps what it holds.
    if (fs.numColorOutputs > kMaxColorOutputs) {
        return refuse(why, std::string(stageName(fs)) + " writes " + n(fs.numColorOutputs) + " colour output(s): 8 at most are served");
    }
    // (a stage that writes depth, [[depth(any)]]: its register is the depth the test and the attachment take -- LATE_Z,
    // as the depth is known only after the stage has run -- and with no depth attachment it is written nowhere, as
    // Metal drops it; Resident Evil 4's CopyDepthPS and its shadow passes write it)
    if (fs.stencilRefRegid != kRegidNone || fs.writesStencilref) {
        return refuse(why, std::string(stageName(fs)) + " writes a stencil reference: no stencil attachment is served");
    }
    if (fs.sampleMaskRegid != kRegidNone || fs.writesSmask) {
        return refuse(why, std::string(stageName(fs)) + " writes a sample mask: no multisampling is served");
    }
    // (the sample id is served -- a stage that runs once a sample reads which; the coverage mask is not)
    if (fs.sampleMaskInRegid != kRegidNone) {
        return refuse(why, std::string(stageName(fs)) + " reads the sample mask: not served");
    }
    if (validReg(fs.ijRegid[IJ_PERSP_SAMPLE]) || validReg(fs.ijRegid[IJ_PERSP_CENTROID]) || validReg(fs.ijRegid[IJ_LINEAR_SAMPLE]) ||
        validReg(fs.ijRegid[IJ_LINEAR_CENTROID])) {
        return refuse(why, std::string(stageName(fs)) + " reads centroid or per-sample barycentrics: no multisampling is served");
    }
    // (a stage that runs once a sample -- one that reads a multisample target, compiler.cpp lowerFbRead -- is drawn so:
    // PER_SAMP_MODE, the draw's fs inputs below)
    // (a dual-source stage, [[color(0), index(1)]]: ir3 gives its second colour FRAG_RESULT_DATA1, which is not an
    // attachment but the blend's second source -- one target, two output registers, DUAL_COLOR_IN_ENABLE in the four
    // places tu6_emit_fs_outputs and tu6_emit_blend set it)
    if (fs.readsPrimid) {
        return refuse(why, std::string(stageName(fs)) + " reads the primitive id: not served");
    }
    // private memory: a stage that wants it gets the queue's, laid out at least as large and in the same layout
    for (const auto& [s, b] : {std::pair<const Stage*, const Bindings*>{&vs, &vsBindings}, {&fs, &fsBindings}}) {
        if (s->k.pvtmemSize == 0) continue;
        const PrivateMemory& pm = b->privateMemory;
        if (pm.address == 0) {
            return refuse(why, std::string(stageName(*s)) + " wants " + n(s->k.pvtmemSize) + " bytes of private memory a fiber and none is bound");
        }
        if (pm.perFiber < s->k.pvtmemSize || pm.perWave != s->k.pvtmemPerWave || pm.address % 32 != 0) {
            return refuse(why, std::string(stageName(*s)) + " wants " + n(s->k.pvtmemSize) + " bytes a fiber" + (s->k.pvtmemPerWave ? " laid out a wave" : "") +
                                   ": the private memory bound has " + n(pm.perFiber) + (pm.perWave ? " laid out a wave" : "") + " at " + n(pm.address));
        }
    }
    // --- the target ---
    if (!staticsCached && !checkTarget(pass, why)) {
        return false;
    }
    // a pipeline's rasterSampleCount other than the attachments' is drawn at the attachments' count: Metal's API
    // tests names the mismatch, but tests is off in a shipping app, and an Apple GPU then draws -- SiriUICore
    // builds its orb's pipelines at 1 sample and draws them into a 4-sample target. Nothing a stage was compiled into
    // depends on the count (the MSAA state is the attachments', below), so the attachments' is the one taken.
    const uint32_t samples = firstAttachment(pass)->samples();
    const bool dual = fs.dualSrcBlend != 0;
    const uint32_t numRt = dual ? 1u : std::max<uint32_t>(fs.numColorOutputs, 1);   // the attachments drawn into
    const uint32_t numOut = dual ? 2u : numRt;                                      // the registers the stage hands the RB
    for (uint32_t i = 0; i < numRt; i++) {
        const Texture* t = attachmentOf(pass, i).texture;
        if ((activeColorMask & (1u << i)) == 0) continue;   // (a slot nothing is written to: no attachment needed)
        if (t == nullptr) {
            return refuse(why, std::string(stageName(fs)) + " writes [[color(" + n(i) + ")]] and the pass has no colour attachment " + n(i));
        }
        // the FS's colour class against the format's: floats into a unorm/float format, integers into a Uint one (the
        // hardware converts the raw register as the format says, so a mismatch is garbage on the phone, not an error).
        // The class rides in StageOutput::element of each FRAG_RESULT_DATA0 + i entry, as compiler.cpp's fillStage and the
        // fixture writer put it there (linkProgram reads attachment 0's the same way)
        uint8_t fsClass = kElemFloat;
        for (uint32_t k = 0; k < fs.numOutputs && k < kMaxStageOutputs; k++) {
            if (fs.outputs[k].slot == kFragResultData0 + i) fsClass = fs.outputs[k].element;
        }
        const FormatInfo& f = t->info();
        uint8_t formatClass = f.element == kElemFloat ? kElemFloat : kElemUint;
        if ((fsClass == kElemFloat) != (formatClass == kElemFloat)) {
            return refuse(why, std::string(stageName(fs)) + " returns " + (fsClass == kElemFloat ? "floats" : "integers") + " into " + f.name +
                                   (i != 0 ? " (colour attachment " + n(i) + ")" : std::string()) + ", which holds " +
                                   (formatClass == kElemFloat ? "floats" : "integers"));
        }
    }
    ClearWords clears[kMaxColorOutputs];
    if (whole && !clearsOf(pass, clears, why)) {
        return false;
    }
    // the alpha of [[color(0)]] as coverage: its register goes to the RB with no attachment 0 as well, as turnip's does
    // (tu6_emit_blend: "alpha-to-coverage is enabled but there are no color attachments")
    bool floats0 = fs.colorRegid[0] != kRegidNone;
    for (uint32_t k = 0; k < fs.numOutputs && k < kMaxStageOutputs; k++) {
        if (fs.outputs[k].slot == kFragResultData0 && fs.outputs[k].element != kElemFloat) floats0 = false;
    }
    const bool toCoverage = program.alphaToCoverage && floats0, toOne = program.alphaToOne && floats0;
    const uint32_t handedMask = activeColorMask | (toCoverage ? 1u : 0u);
    std::fill(std::begin(blends), std::end(blends), Blend{});
    uint32_t blendMask = 0;
    for (uint32_t i = 0; i < numRt; i++) {
        if ((activeColorMask & (1u << i)) == 0) continue;   // RB_MRT_CONTROL 0: no components written, no blend
        const ColorBlend& cb = i == 0 ? program.blend : program.moreBlend[i - 1];
        if (cb.enabled && !dual) {
            // a second source colour asked of a stage that writes none: nothing for the factor to read
            const uint32_t factors[4] = {cb.srcRgb, cb.dstRgb, cb.srcAlpha, cb.dstAlpha};
            static const char* const kWhich[4] = {"source RGB", "destination RGB", "source alpha", "destination alpha"};
            for (int f = 0; f < 4; f++) {
                if (factors[f] >= 15 && factors[f] <= 18) {
                    return refuse(why, std::string("the ") + kWhich[f] + " blend factor " + n(factors[f]) + " reads a second source colour, and " +
                                           stageName(fs) + " writes none ([[color(0), index(1)]])");
                }
            }
        }
        if (!blendWords(cb, attachmentOf(pass, i).texture->info(), &blends[i], why)) {
            return i == 0 ? false : refuse(why, "colour attachment " + n(i) + ": " + *why);
        }
        if (cb.enabled) blendMask |= 1u << i;
    }
    if (!stageTextures(vs, vsBindings, pass, &vsTex, why, gmem) || !stageTextures(fs, fsBindings, pass, &fsTex, why, gmem)) {
        return false;
    }
    for (int i = 0; i < 4; i++) {
        if (!std::isfinite(draw.blendColor[i])) {
            return refuse(why, "a blend colour with a non-finite channel (channel " + n(uint32_t(i)) + ")");
        }
    }
    if (!std::isfinite(draw.bias.constant) || !std::isfinite(draw.bias.slope) || !std::isfinite(draw.bias.clamp)) {
        return refuse(why, "a depth bias that is not a finite number");
    }
    // the depth test is on when it can change anything: a compare other than Always, or a write (turnip's test_enable)
    if (draw.depth.compare > 7) {
        return refuse(why, "depth compare function " + n(draw.depth.compare) + ": MTLCompareFunction runs Never 0 to Always 7");
    }
    const bool depthTest = draw.depth.compare != 7 || draw.depth.write;
    const StencilState& st = draw.stencil;
    if (st.enabled && pass.stencil == nullptr) {
        return refuse(why, "a stencil test with no stencil attachment");
    }
    for (const StencilFace* f : {&st.front, &st.back}) {
        if (st.enabled && (f->compare > 7 || f->stencilFail > 7 || f->depthFail > 7 || f->pass > 7)) {
            return refuse(why, "a stencil face of compare " + n(f->compare) + " and operations " + n(f->stencilFail) + " / " + n(f->depthFail) + " / " + n(f->pass) +
                                   ": MTLCompareFunction and MTLStencilOperation run 0 to 7");
        }
    }
    // A depth test on a pass with no depth attachment is not run, as in Metal (and Vulkan): there is nothing to test
    // against, every fragment passes and nothing is written -- RB_DEPTH_CNTL 0 and EARLY_Z below, as for no test.
    // VectorKit (Maps) sets its depth/stencil states on passes it gives no depth buffer on this GPU, and every draw of
    // its map was refused.
    // --- the draw ---
    pc_di_primtype prim = DI_PT_TRILIST;
    switch (draw.primitive) {
    case Primitive::kTriangle: prim = DI_PT_TRILIST; break;
    case Primitive::kTriangleStrip: prim = DI_PT_TRISTRIP; break;
    // lines are one pixel wide in Metal: GRAS_SU_CNTL's LINEHALFWIDTH is already 2 quarters (a6xx.hpp: grasSuCntl) and
    // its LINE_MODE RECTANGULAR, turnip's for Vulkan's default lines (tu6_emit_rast)
    case Primitive::kLine: prim = DI_PT_LINELIST; break;
    case Primitive::kLineStrip: prim = DI_PT_LINESTRIP; break;
    // a point is as large as the VS's [[point_size]] (linked after the position, PC_VS_OUT_CNTL.PSIZE), else the
    // GRAS_SU_POINT_SIZE of 1 the rasterizer state writes; Metal leaves a point with no size undefined
    case Primitive::kPoint: prim = DI_PT_POINTLIST; break;
    default:
        return refuse(why, "primitive " + n(uint32_t(draw.primitive)) + ": MTLPrimitiveType is Point (0), Line (1), LineStrip (2), Triangle (3) or TriangleStrip (4)");
    }
    const bool indirect = draw.indirect != nullptr;
    if (indirect) {
        const uint64_t words = draw.indexBuffer != nullptr ? 5 : 4;
        if (draw.indirectOffset % 4 != 0 || draw.indirectOffset > draw.indirect->length() ||
            4 * words > draw.indirect->length() - draw.indirectOffset) {
            return refuse(why, "an indirect draw's arguments at " + n(draw.indirectOffset) + " of a " + n(draw.indirect->length()) + "-byte buffer: " + n(words) +
                                   " words inside it, at a multiple of 4");
        }
        // CP_DRAW_INDIRECT_MULTI writes the draw's own params (draw id, vertex offset, first instance) at DST_OFF, and a
        // DST_OFF of 0 is its "none" (tu_cmd_buffer.cc:6119): a VS reading them from vec4 0 cannot be given them
        if (vs.k.driverParamsOffsetVec4 == 0) {
            return refuse(why, std::string(stageName(vs)) + " reads its base vertex and instance from c0, which an indirect draw cannot write (DST_OFF 0 is none)");
        }
    } else if (draw.vertexCount == 0) {
        return refuse(why, "a draw of 0 vertices");
    } else if (draw.instanceCount == 0) {
        return refuse(why, "a draw of 0 instances");
    }
    if (draw.visibilityMode > 2) {
        return refuse(why, "visibility result mode " + n(draw.visibilityMode) + ": MTLVisibilityResultMode is Disabled (0), Boolean (1) or Counting (2)");
    }
    if (draw.visibilityMode != 0) {
        if (draw.visibility == nullptr) {
            return refuse(why, "a visibility result mode and no visibility result buffer in the pass");
        }
        if (draw.visibilityOffset % 8 != 0 || draw.visibilityOffset > draw.visibility->length() ||
            8 > draw.visibility->length() - draw.visibilityOffset) {
            return refuse(why, "a visibility result at offset " + n(draw.visibilityOffset) + ": a multiple of 8 with its 8 bytes inside the " +
                                   n(draw.visibility->length()) + "-byte buffer");
        }
    }
    uint32_t indexSize = 0;
    uint64_t maxIndices = 0;
    if (draw.indexBuffer != nullptr) {
        if (draw.indexType > 1) {
            return refuse(why, "index type " + n(draw.indexType) + ": MTLIndexType is UInt16 (0) or UInt32 (1)");
        }
        indexSize = draw.indexType == 0 ? 2 : 4;
        if (draw.indexOffset % indexSize != 0 || draw.indexOffset > draw.indexBuffer->length()) {
            return refuse(why, "an index buffer offset of " + n(draw.indexOffset) + ": a multiple of the index size (" + n(indexSize) + ") inside the buffer");
        }
        maxIndices = (draw.indexBuffer->length() - draw.indexOffset) / indexSize;
        if (!indirect && draw.vertexCount > maxIndices) {
            return refuse(why, "a draw of " + n(draw.vertexCount) + " indices from an index buffer holding " + n(maxIndices) + " past its offset");
        }
        if (maxIndices > 0xffffffffull) maxIndices = 0xffffffffull;
    }
    if (draw.cullMode > 2 || draw.winding > 1) {
        return refuse(why, "cull mode " + n(draw.cullMode) + ", winding " + n(draw.winding) + ": MTLCullMode is 0 to 2, MTLWinding 0 or 1");
    }
    const auto [W, H] = windowOf(pass);
    const Viewport& vp = draw.viewport;
    if (!std::isfinite(vp.x) || !std::isfinite(vp.y) || !std::isfinite(vp.width) || !std::isfinite(vp.height) || !std::isfinite(vp.znear) || !std::isfinite(vp.zfar)) {
        return refuse(why, "a viewport with a non-finite value");
    }
    if (!(vp.width > 0.0) || !(vp.height > 0.0)) {
        return refuse(why, "a viewport of " + n(uint64_t(std::max(vp.width, 0.0))) + " x " + n(uint64_t(std::max(vp.height, 0.0))) + " pixels: both sides must be positive");
    }
    // A viewport may reach past the target, as Metal's may (sokol's sgl sample draws through a 406 x 406 one into a 375 x
    // 812 drawable): what falls outside is clipped by the viewport scissor, which step 16 clamps to the window. One that
    // covers no pixel of the window at all would need an empty scissor, which inclusive corners cannot say: refused.
    if (vp.x >= double(W) || vp.y >= double(H) || vp.x + vp.width <= 0.0 || vp.y + vp.height <= 0.0) {
        return refuse(why, "viewport (" + std::to_string(vp.x) + ", " + std::to_string(vp.y) + ", " + std::to_string(vp.width) + ", " + std::to_string(vp.height) +
                               ") covers no pixel of the " + n(W) + " x " + n(H) + " target");
    }
    Scissor sc = draw.scissor;
    if (sc.width == 0) {
        sc = Scissor{0, 0, W, H};   // render.hpp: width 0 is the whole target
    } else if (sc.height == 0) {
        return refuse(why, "a scissor of " + n(sc.width) + " x 0 pixels: an empty scissor draws nothing (width 0 means the whole target)");
    } else if (uint64_t(sc.x) + sc.width > W || uint64_t(sc.y) + sc.height > H) {
        return refuse(why, "scissor (" + n(sc.x) + ", " + n(sc.y) + ", " + n(sc.width) + ", " + n(sc.height) + ") lies outside the " + n(W) + " x " + n(H) + " target");
    }
    // --- the link: ir3_link_shaders over the two stages' tables (compiler/link.cpp), recomputed here so that a hand-built
    // Program needs none and the one linkProgram stored cannot disagree with the registers
    // (only the static state reads it: the varyings, the FS's inputs and outputs)
    link = Linkage{};
    if (!staticsCached || (blocks & (kVaryings | kFsInputs | kFsOutputs)) != 0) {
        if (!render::link(vs, fs, &link, why)) {
            return false;
        }
        if (link.cnt == 0 || link.cnt > kMaxStageOutputs || link.positionLoc == kLocNone || link.maxLoc == 0) {
            return refuse(why, "the link of " + std::string(stageName(vs)) + " and " + stageName(fs) + " has no position entry");
        }
    }

    // --- nothing is refused from here on: the table, then the stream ---
    if (whole) {
        tableStart(tableCpu);
    }
    memset(tableCpu + kTableFbReadFlushAt, 0, 4);   // (the draw's own table: zero before the flush below writes it)
    memcpy(tableCpu + kIbosAt, taken.descriptors, size_t(taken.stored) * 64);
    /*
     * The slots the stages use, and no more: the table is a piece of a slab, zeroed as the slab was taken
     * (CommandQueue::takeBuffer) and written by this draw alone, and a stage reads only as many descriptors as its
     * SP_xS_TEX_COUNT says. All sixteen of both stages, after zeroing the FS's, were some 3.8 KB a draw into
     * write-combined memory -- CoreAnimation's draws bind two to four.
     */
    auto slots = [](const StageTextures& t) { return std::min<uint32_t>(std::max(t.numTex, t.numSamp), kMaxDrawTextureSlots); };
    const uint32_t fsSlots = slots(fsTex), vsSlots = slots(vsTex);
    if (fsSlots != 0) {
        memcpy(tableCpu + kFsTexturesAt, fsTex.texWords, size_t(fsSlots) * sizeof fsTex.texWords[0]);
        memcpy(tableCpu + kFsSamplersAt, fsTex.sampWords, size_t(fsSlots) * sizeof fsTex.sampWords[0]);
    }
    if (vsSlots != 0) {
        memcpy(tableCpu + kVsTexturesAt, vsTex.texWords, size_t(vsSlots) * sizeof vsTex.texWords[0]);
        memcpy(tableCpu + kVsSamplersAt, vsTex.sampWords, size_t(vsSlots) * sizeof vsTex.sampWords[0]);
    }
    std::fill(std::begin(colours), std::end(colours), Colour{});
    uint32_t srgbMask = 0;
    if ((blocks & kColours) != 0) {
        for (uint32_t i = 0; i < numRt; i++) {
            const Attachment a = ((o.deadMrt >> i) & 1) ? Attachment{} : attachmentOf(pass, i);
            const Texture* named = a.texture != nullptr ? a.texture : firstAttachment(pass) != pass.depth ? firstAttachment(pass) : nullptr;
            if (named == nullptr) {
                const FormatInfo& rgba = *formatInfo(PixelFormat::kRGBA8Unorm);
                const Texture& z = *pass.depth;
                colours[i] = Colour{rbMrtBufInfo(rgba.fmt6, TILE6_LINEAR, rgba.swap), rbMrtPitch(uint32_t(z.bytesPerRow())), rbMrtArrayPitch(uint32_t(z.buffer()->length())),
                                    uint32_t(z.gpuAddress()), uint32_t(z.gpuAddress() >> 32), 0, spFsMrtReg(rgba.fmt6, false, false)};
                continue;
            }
            const MrtWords m = a.texture != nullptr ? mrtWords(*named, a.level, a.slice)
                                                    : mrtWords(*named, named == attachmentOf(pass, 0).texture ? attachmentOf(pass, 0).level : 0,
                                                               named == attachmentOf(pass, 0).texture ? attachmentOf(pass, 0).slice : 0);
            colours[i] = m.words;
            if (m.srgb && (activeColorMask & (1u << i)) != 0) srgbMask |= 1u << i;
            // its bin in a pass drawn in tiles
            if (gmem != nullptr && a.texture != nullptr) colours[i].bin = gmem->base[i];
        }
    }

    if (whole != nullptr) {
        passStart(*whole, W, H, table, o);
        // a Clear: the 2D engine fills the target before any draw state is written, as turnip's subpass begin does it;
        // the depth attachment's Clear after it (tu_clear_sysmem_attachment, each attachment in turn)
        clearAll(*whole, pass, clears, table);
        zsClears(*whole, pass, table);
    }
    // A framebuffer fetch reads the target through the texture unit while the RB writes it through the colour CCU: what
    // the draws before this one (or the pass's Clear) wrote is put in memory and the texture caches dropped before it
    // runs -- turnip's barrier for a sysmem feedback loop (FD_CCU_CLEAN_COLOR | FD_CACHE_INVALIDATE), the CCU flush
    // waited for as the tail waits for its own. Within ONE draw nothing orders a pixel's read after an earlier
    // primitive's write of it: Metal's raster order is not kept between overlapping primitives of one draw.
    // In a tile the draws before it wrote GMEM, not memory, so there is nothing to flush; but the texture unit keeps
    // what it read of the bin before (a second fetch in a pass read the tile as it was loaded, probe 9u: 4096 of 4096),
    // so they are waited for and its caches dropped.
    // In raster order the rasterizer orders a fetch after what the fetching draws before it wrote, but knows nothing of
    // the draws before those (fd6_draw.cc: CoreAnimation's label shadow over icons, the first triangle of each quad read
    // another tile): the first fetching draw after one that did not still gets the barrier. SpringBoard with the
    // ordering alone showed a widget's text cut by a band and the App Library's blur in blocks.
    // (in GMEM only: in sysmem the ordering bought nothing measurable over the barrier -- SpringBoard's heaviest passes
    // took some 50 ms either way -- and the barrier is what SpringBoard was looked at with)
    // In sysmem the barrier stays and the rasterizer's ordering comes on top of it, for what the barrier cannot order:
    // one draw's own primitives over each other. RenderBox accumulates a path's coverage by programmable blending --
    // its uber_fragment reads [[color(1)]], a float2, adds its own and writes it back -- with every edge of the path in
    // ONE draw, overlapping; unordered, a fragment read the coverage before the primitive under it had written it, and
    // iconservicesagent's icons came out with rows missing and their right edges cut straight (the contributions of the
    // right-hand edges lost). FLUSH_PER_OVERLAP_AND_OVERWRITE is turnip's mode for a sysmem feedback loop
    // (tu6_emit_prim_mode_sysmem, tu_pipeline.cc:3351-3380): flushed where primitives overlap, nothing where they do not.
    const bool ordered = (fs.fbRead || o.fbReadOrderAll) && o.fbReadOrdered && gmem != nullptr;
    const bool orderedSysmem = fs.fbRead && o.fbReadOrderedSysmem && gmem == nullptr;
    const bool barrier = fs.fbRead && o.fbReadBarrier && (!ordered || !afterFetch);

    // --- from here on numbers alone (draw_packets.hpp) ---
    d = draw_packets::Draw{};
    d.blocks = blocks;
    d.apart = apart;
    d.table = table;
    shaderOf(vs, vsBindings, taken, 0, vsProgram, vsTex, &d.vs);
    shaderOf(fs, fsBindings, taken, 1, fsProgram, fsTex, &d.fs);
    fragment = Fragment{};
    std::copy_n(fs.ijRegid, kIjCount, fragment.ij);
    fragment.face = fs.faceRegid;
    fragment.sample = fs.sampleIdRegid;
    fragment.sampleMask = fs.sampleMaskInRegid;
    fragment.coordinate = fs.fragCoordRegid;
    fragment.coordinateMask = fs.fragcoordCompmask;
    fragment.varyings = fs.totalIn;
    fragment.depth = fs.depthRegid;
    std::copy_n(fs.colorRegid, kMaxColorOutputs, fragment.colours);
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) fragment.half |= when(fs.colorHalf[i] != 0, 1u << i);
    fragment.is = when(fs.perSamp != 0, Fragment::kPerSample) | when(fs.earlyTests != 0, Fragment::kTestedEarly) | when(fs.hasKill != 0, Fragment::kDiscards) |
                  when(fs.prefetchEndOfQuad != 0, Fragment::kQuadsEnd);
    fragment.prefetches = std::min(fs.numSamplerPrefetch, kMaxSamplerPrefetch);
    std::copy_n(fs.prefetch, fragment.prefetches, fragment.prefetch);
    d.fragment = &fragment;
    d.fetch = &fetch;
    d.link = &link;
    // With a depth attachment (tu6_emit_zs :437-475; fd6 emit_zs, fd6_gmem.cc:180-229): the texture's pitch and layer size,
    // its base -- a depth array's layer: that many tiled planes on, sliceBytes apart --, and in a tile the depths in their
    // bin, BASE_GMEM the plan's (tu6_emit_zs's tu_attachment_gmem_offset)
    depth = Depth{};
    if (pass.depth != nullptr && (blocks & kDepth) != 0) {
        const Texture& t = *pass.depth;
        depth.at = t.levelAddress(pass.depthLevel) + uint64_t(pass.depthSlice) * t.sliceBytes();
        depth.pitch = uint32_t(t.level(pass.depthLevel).pitch);
        depth.layer = uint32_t(t.depthPlaneBytes());
        depth.bin = gmem != nullptr ? gmem->depthBase : 0u;
        if (pass.stencil != nullptr) {
            depth.stencilAt = t.gpuAddress() + t.stencilOffset();
            depth.stencilPitch = uint32_t(t.stencilPitch());
            depth.stencilLayer = uint32_t(t.stencilPlaneBytes());
            depth.stencilBin = gmem != nullptr ? gmem->stencilBase : 0u;
        }
        d.depth = &depth;
    }
    d.colours = {colours, (blocks & kColours) != 0 ? numRt : 0u};
    d.blends = {blends, numRt};
    d.viewport = vp;
    d.scissor = sc;
    d.width = W;
    d.height = H;
    std::copy_n(draw.blendColor, 4, d.blendColour);
    if (draw.bias.any()) {
        d.biasSlope = draw.bias.slope;
        d.bias = draw.bias.constant;
        d.biasClamp = draw.bias.clamp;
    }
    using Is = draw_packets::Draw;
    d.is = when(pass.depth != nullptr, Is::kHasDepth) | when(depthTest, Is::kDepthTest) | when(draw.depth.write, Is::kDepthWrite) |
           when(draw.depthClamp, Is::kDepthClamp) | when(st.enabled, Is::kStencil) | when(draw.bias.any(), Is::kBias) | when(draw.outlined, Is::kOutlined) |
           when(!program.rasterizes, Is::kDiscarded) | when(dual, Is::kDual) | when(toCoverage, Is::kToCoverage) | when(toOne, Is::kToOne) |
           when(o.visCullUse, Is::kByVisibility) | when(o.renderCntlZero, Is::kNoCacheLines) | when(draw.visibilityReset, Is::kCountFromZero);
    d.barrier = !barrier ? Is::kNoBarrier : gmem == nullptr ? Is::kMemory : o.fbReadBarrierLight ? Is::kTile : Is::kTileHeavy;
    d.order = ordered ? Is::kOrderInTile : orderedSysmem ? Is::kOrderInMemory : Is::kNoOrder;
    d.samples = samples;
    d.targets = numRt;
    d.outputs = numOut;
    d.srgb = srgbMask;
    d.written = handedMask;
    d.blended = blendMask;
    d.ibos = taken.stored;
    d.cull = draw.cullMode;
    d.winding = draw.winding;
    d.vertexId = vs.vertexIdRegid;
    d.instanceId = vs.instanceIdRegid;
    d.params = vs.k.driverParamsOffsetVec4;
    d.primitive = prim;
    d.count = draw.vertexCount;
    d.instances = draw.instanceCount;
    d.start = draw.indexBuffer != nullptr ? uint32_t(draw.baseVertex) : draw.vertexStart;
    d.baseInstance = draw.baseInstance;
    if (draw.indexBuffer != nullptr) {
        d.indices = draw.indexBuffer->gpuAddress() + draw.indexOffset;
        d.indexSize = indexSize;
        d.maxIndices = uint32_t(maxIndices);
    }
    if (indirect) d.arguments = draw.indirect->gpuAddress() + draw.indirectOffset;
    if (draw.visibilityMode != 0) d.counted = draw.visibility->gpuAddress() + draw.visibilityOffset;
    d.compare = draw.depth.compare;
    if (st.enabled) {
        d.front = st.front;
        d.back = st.back;
        d.frontReference = st.frontReference;
        d.backReference = st.backReference;
    }
    return true;
}
}  // namespace

bool encode(pm4::Stream& stream, const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings,
            const Bindings& fsBindings, uint64_t vsProgram, uint64_t fsProgram, uint64_t table, uint8_t* tableCpu, std::string* why,
            const Options& o) {
    static thread_local Scratch scratch;
    if (!prepare(scratch, program, pass, draw, vsBindings, fsBindings, vsProgram, fsProgram, table, tableCpu, why, o, &stream)) return false;
    draw_packets::write(stream, nullptr, scratch.draw);
    passTail(stream, table, o, pass.depth != nullptr);
    return true;
}

bool encodeInPass(pm4::Stream& stream, const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings,
                  const Bindings& fsBindings, uint64_t vsProgram, uint64_t fsProgram, uint64_t table, uint8_t* tableCpu, std::string* why,
                  const Options& o, const GmemPlan* gmem, bool afterFetch, pm4::Stream* statics, bool staticsCached) {
    const draw_packets::Draw* d = drawInPass(0, program, pass, draw, vsBindings, fsBindings, vsProgram, fsProgram, table, tableCpu, why, o, gmem, afterFetch,
                                             statics != nullptr, staticsCached);
    if (d == nullptr) return false;
    draw_packets::write(stream, statics, *d);
    return true;
}

const draw_packets::Draw* drawInPass(uint32_t which, const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings,
                                     const Bindings& fsBindings, uint64_t vsProgram, uint64_t fsProgram, uint64_t table, uint8_t* tableCpu,
                                     std::string* why, const Options& o, const GmemPlan* gmem, bool afterFetch, bool shares, bool staticsCached) {
    static thread_local Scratch scratches[2];
    Scratch& scratch = scratches[which & 1];
    return prepare(scratch, program, pass, draw, vsBindings, fsBindings, vsProgram, fsProgram, table, tableCpu, why, o, nullptr, gmem, afterFetch, shares,
                   staticsCached)
               ? &scratch.draw
               : nullptr;
}

void encodeGmem(pm4::Stream& stream, const RenderPass& pass, const GmemPlan& plan, const std::vector<std::pair<uint64_t, uint32_t>>& bodies,
                uint64_t table, const Options& o, uint32_t load, uint32_t store, bool fetch, uint32_t clear, const uint32_t (*clearWords)[4], uint64_t vsc,
                uint32_t resolve) {
    using namespace tile_packets;
    const auto [W, H] = windowOf(pass);
    // one attachment's load or store (event_blit_run): its memory as the destination, its bin where RB_MRT's BASE_GMEM
    // puts it (plan.base, which the draws were given) -- or, RESOLVING, its resolveTexture's memory, of one sample
    auto blitOf = [&](uint32_t i, bool resolving) {
        const Attachment a = attachmentOf(pass, i);
        const Texture& t = resolving ? *a.resolve : *a.texture;
        const uint32_t level = resolving ? a.resolveLevel : a.level, slice = resolving ? 0 : a.slice;
        const uint64_t base = t.levelAddress(level) + (slice != 0 ? uint64_t(slice) * t.sliceBytes() : 0);
        Blit b;
        b.info = t.samples() == 4 ? A6XX_RB_BLIT_DST_INFO_SAMPLES(MSAA_FOUR) : t.samples() == 2 ? A6XX_RB_BLIT_DST_INFO_SAMPLES(MSAA_TWO) : 0u;
        b.lo = uint32_t(base), b.hi = uint32_t(base >> 32), b.pitch = uint32_t(t.level(level).pitch) >> 6;
        if (t.compressed()) {
            // A UBWC attachment: the destination as fdl6_view_init gives it for a blit (RB_BLIT_DST_INFO: TILE6_3, the
            // tiled layout's WZYX, FLAGS) and its flag buffer in RB_BLIT_FLAG_DST, the address and FLAG_BUFFER_PITCH's
            // pitch and layer -- turnip's event_blit_run (tu_clear_blit.cc:1990-1995) for the load and the store alike.
            // The store compresses the bin's granules into memory, the load decompresses them into the bin.
            b.info |= rbBlitDstInfo(colorFmt(t.info()), TILE6_3, WZYX) | A6XX_RB_BLIT_DST_INFO_FLAGS;
            b.flagLo = uint32_t(t.flagAddress()), b.flagHi = uint32_t(t.flagAddress() >> 32);
            b.flagPitch = A6XX_RB_BLIT_FLAG_DST_PITCH_PITCH(t.flagPitch()) | A6XX_RB_BLIT_FLAG_DST_PITCH_ARRAY_PITCH(t.flagLayerSize() >> 2);
        } else {
            b.info |= rbBlitDstInfo(colorFmt(t.info()), TILE6_LINEAR, t.info().swap);
        }
        b.bin = plan.base[i];
        // (a Clear is no primitive: its tiles are stored whatever the draws reach; nor is a resolve anything a tile's
        // memory has already)
        b.always = resolving || ((clear >> i) & 1);
        return b;
    };
    Blit loads[kMaxColorOutputs], stores[2 * kMaxColorOutputs];
    Clear clears[kMaxColorOutputs + 2];
    size_t loaded = 0, stored = 0, cleared = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (o.gmemLoad && ((load >> i) & 1)) loads[loaded++] = blitOf(i, false);
        if ((store >> i) & 1) stores[stored++] = blitOf(i, false);
        // (the resolve: the bin's samples averaged into the resolveTexture -- tu_store_gmem_attachment's fast path, a store
        // whose destination has fewer samples than GMEM)
        if ((resolve >> i) & 1) stores[stored++] = blitOf(i, true);
        // a Clear in the tile (clear_gmem_attachment): the base format, the colour, all four components
        if (clearWords != nullptr && ((clear >> i) & 1)) {
            const uint32_t* v = clearWords[i];
            clears[cleared++] = {rbBlitDstInfo(colorFmt(attachmentOf(pass, i).texture->info()), TILE6_LINEAR, WZYX), plan.base[i], {v[0], v[1], v[2], v[3]}};
        }
    }
    // ...and the depth's and the stencil's in their bins (tu_emit_clear_gmem_attachment's D32_SFLOAT_S8_UINT: the depth as
    // Z32_FLOAT, its float's bits; the stencil plane as S8_UINT, its value; every sample of the bin)
    if ((clear >> kGmemClearDepthBit) & 1) clears[cleared++] = {rbBlitDstInfo(FMT6_32_FLOAT, TILE6_LINEAR, WZYX), plan.depthBase, {fui(float(pass.clearDepth))}};
    if ((clear >> kGmemClearStencilBit) & 1) clears[cleared++] = {rbBlitDstInfo(FMT6_8_UINT, TILE6_LINEAR, WZYX), plan.stencilBase, {pass.clearStencil & 0xff}};
    std::vector<Body> draws;
    for (const auto& [at, words] : bodies) draws.push_back({at, words});

    Tiles t;
    t.loads = {loads, loaded}, t.stores = {stores, stored}, t.clears = {clears, cleared}, t.bodies = {draws.data(), draws.size()};
    t.table = table, t.vsc = vsc;
    t.stage = o.gmemBinningStage, t.samples = plan.samples;
    // the event blits' scissor: the render area in granules (tu6_emit_blit_scissor with align)
    t.fromX = plan.area[0] & ~(kGmemAlignW - 1), t.fromY = plan.area[1] & ~(kGmemAlignH - 1);
    t.toX = std::min(alignUp(plan.area[2] + 1, kGmemAlignW), alignUp(W, kGmemAlignW)) - 1;
    t.toY = std::min(alignUp(plan.area[3] + 1, kGmemAlignH), alignUp(H, kGmemAlignH)) - 1;
    t.x0 = plan.x0, t.y0 = plan.y0, t.binW = plan.binW, t.binH = plan.binH, t.cols = plan.cols, t.rows = plan.rows;
    t.is = when(o.gmemGrouped, Tiles::kGrouped) | when(o.gmemGrouped && !o.gmemGroupedNoCtrlReset, Tiles::kResetControl) |
           when(o.gmemCondLoadStore, Tiles::kConditional) | when(o.gmemCondDraws, Tiles::kConditionalDraws) | when(fetch, Tiles::kFetch) |
           when(load != 0, Tiles::kFetchWaits) | when(o.gmemTileWfi, Tiles::kTileWaits) | when(o.binControlLrzFeedback, Tiles::kLrzFeedback) |
           when(o.ccuConcurrentResolve, Tiles::kConcurrentResolve) | when(o.gmemBinningTrace, Tiles::kTrace);
    tile_packets::write(stream, t);
}

}  // namespace arcturus::engine::render

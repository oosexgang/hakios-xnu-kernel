// How a pass is laid out in GMEM, the memory inside the GPU: which passes can be, each attachment's share, the bins' size,
// the part of the window its draws reach. Numbers only; the packets that draw it tile by tile are render.cpp's
// (encodeGmem).
//
// SPDX-License-Identifier: MIT
#include "core/render.hpp"

#include <algorithm>
#include <cmath>

#include "adreno/a6xx.hpp"
#include "core/clears.hpp"
#include "core/texture.hpp"
#include "core/colour.hpp"
#include "core/texel.hpp"
#include "adreno/gmem_tiles.hpp"
#include "core/refusal.hpp"
#include "core/render_shared.hpp"

namespace arcturus::engine::render {

using namespace a6xx;
using namespace colour;
using refusal::n;
using refusal::refuse;

static void gmemFirstShares(GmemPlan* plan) {
#ifdef ARCTURUS_ENGINE_RUST
    gmemFirstSharesRust(plan);
#else
    gmemFirstSharesCpp(plan);
#endif
}

bool gmemPlan(const RenderPass& pass, GmemPlan* plan, std::string* why, uint32_t likely, bool square) {
    likely |= 1u;   // (attachment 0: every pass draws into it)
    if (pass.color0 == nullptr) {
        return refuse(why, "a pass without colour attachment 0: sysmem");
    }
    const auto [W, H] = windowOf(pass);
    if (W == 0 || H == 0 || W > 0x3fff || H > 0x3fff) return refuse(why, "an empty or oversized window");
    const uint32_t S = pass.color0->samples();
    if (S != 1 && S != 2 && S != 4) return refuse(why, "colour attachment 0 of " + n(S) + " samples: 1, 2 or 4 in GMEM");
    // The depth (and stencil) in the bins alone: neither loaded from memory nor stored into it, as Maps' memoryless
    // 4x Depth32Float_Stencil8 is drawn -- the load and store of depth through the event blit are not what the phone's
    // GMEM test has measured, so a pass that keeps its depth stays in sysmem
    if (pass.depth != nullptr) {
        const Texture& d = *pass.depth;
        const std::string which = std::string("the depth attachment (") + d.info().name + " " + n(d.width()) + "x" + n(d.height()) + ")";
        if (!d.info().depth || d.samples() != S || pass.depthLevel != 0 || pass.depthSlice != 0 || d.width() != W || d.height() != H) {
            return refuse(why, which + ": GMEM takes a depth texture of the pass's samples and window, level and slice 0");
        }
        if (pass.depthLoad == LoadAction::kLoad || pass.depthStore != StoreAction::kDontCare) {
            return refuse(why, which + " loaded or stored: GMEM keeps a depth in the bins alone (DontCare or Clear, then DontCare)");
        }
    }
    if (pass.stencil != nullptr && (pass.stencil != pass.depth || pass.stencilLoad == LoadAction::kLoad || pass.stencilStore != StoreAction::kDontCare)) {
        return refuse(why, "the stencil attachment loaded or stored, or not the depth texture's S8 plane: GMEM keeps a stencil in the bins alone");
    }
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture == nullptr) continue;
        const Texture& t = *a.texture;
        const FormatInfo& f = t.info();
        const std::string which = "colour attachment " + n(i) + " (" + f.name + " " + n(t.width()) + "x" + n(t.height()) + ")";
        // (the formats the phone's GMEM test draws; another size or class is left in sysmem until one does)
        if (t.samples() != S || f.depth || f.twoPlane || f.blockW != 1 || f.blockH != 1 || f.pvrtcBpp != 0 ||
            (f.bytesPerPixel != 4 && f.bytesPerPixel != 8) || f.element != kElemFloat) {
            return refuse(why, which + ": GMEM takes 4- and 8-byte float formats of the pass's one sample count");
        }
        if (a.resolve != nullptr) {
            // the resolve is the store's event blit into it: one sample, the attachment's format and window, linear
            // (or UBWC, as a store into one is), rows with room for the granules as below
            const Texture& r = *a.resolve;
            const FormatInfo& rf = r.info();
            if (S == 1 || r.samples() != 1 || rf.fmt6 != f.fmt6 || rf.swap != f.swap || a.resolveLevel >= r.levels() || a.resolveSlice >= r.slices() ||
                r.level(a.resolveLevel).width != W || r.level(a.resolveLevel).height != H) {
                return refuse(why, which + ": its resolve is into a single-sample texture of its format and the window's size");
            }
            const TextureLevel RL = r.level(a.resolveLevel);
            const uint64_t rstart = r.levelAddress(a.resolveLevel) + a.resolveSlice * r.sliceBytes() - r.buffer()->gpuAddress();
            if (RL.pitch < uint64_t(alignUp(W, kGmemAlignW)) * rf.bytesPerPixel || RL.pitch % 64 != 0 ||
                rstart + uint64_t(alignUp(H, kGmemAlignH)) * RL.pitch > r.buffer()->length()) {
                return refuse(why, which + ": its resolve texture's rows have no room for the event blit's granules past the edge");
            }
        }
        if (S != 1 && (a.load == LoadAction::kLoad || a.store == StoreAction::kStore) && t.compressed()) {
            return refuse(why, which + ": a compressed multisample attachment loaded or stored");
        }
        if (a.level >= t.levels()) return refuse(why, which + ": no such level");
        // (a compressed one is loaded and stored by the same event blit, told the UBWC layout: encodeGmem)
        const TextureLevel L = t.level(a.level);
        // (one larger than the window, renderTargetWidth's: the tiles reach the window's edge and no farther but for the
        // granules below -- CoreAnimation draws 837 x 1797 into a texture of 896 x 1856, kept for several sizes)
        // The event blit moves whole 16 x 4 granules: past the right edge it reads and writes the row's padding, past
        // the bottom the rows after the last (turnip: tu_attachment_store_unaligned, "x2/y2 can be unaligned if equal
        // to the size of the image, since it will write into padding space"). What it stores there is what it
        // loaded, but both must lie inside the texture's buffer. (Of a larger texture they are its own pixels: loaded and
        // stored back as they were, or cleared with a Clear, up to 15 columns and 3 rows of them -- to a tile's edge, as an M1.)
        const uint64_t base = t.levelAddress(a.level) + (a.slice != 0 ? uint64_t(a.slice) * t.sliceBytes() : 0);
        const uint64_t start = base - t.buffer()->gpuAddress();
        if (L.pitch < uint64_t(alignUp(W, kGmemAlignW)) * f.bytesPerPixel * S || L.pitch % 64 != 0 ||
            start + uint64_t(alignUp(H, kGmemAlignH)) * L.pitch > t.buffer()->length()) {
            return refuse(why, which + ": rows without room for the event blit's granules past the edge");
        }
    }
    GmemPlan p;
    p.samples = S;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture == nullptr) continue;
        p.bpp[i] = a.texture->info().bytesPerPixel * S;
        if (((likely >> i) & 1) == 0) p.unplanned |= 1u << i;
    }
    // (the depth's 4 bytes a sample and the stencil's 1)
    if (pass.depth != nullptr) p.depthBpp = 4 * S;
    if (pass.stencil != nullptr) p.stencilBpp = S;
    gmemFirstShares(&p);
    const uint32_t whole[4] = {0, 0, W - 1, H - 1};
    p.square = square;
    if (!gmemTiles(&p, whole)) return refuse(why, "a bin too wide for GMEM");
    *plan = p;
    return true;
}

// the rows a bin BINW wide holds in every attachment's room, a multiple of kTileAlignH (below it: none fits)
static uint32_t binRows(const GmemPlan& p, uint32_t binW) {
    uint32_t fit = kTileMaxH;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (p.bpp[i] != 0 && ((p.unplanned >> i) & 1) == 0) fit = std::min(fit, p.room[i] / (binW * p.bpp[i]) / kTileAlignH * kTileAlignH);
    }
    if (p.depthBpp != 0) fit = std::min(fit, p.depthRoom / (binW * p.depthBpp) / kTileAlignH * kTileAlignH);
    if (p.stencilBpp != 0) fit = std::min(fit, p.stencilRoom / (binW * p.stencilBpp) / kTileAlignH * kTileAlignH);
    return fit;
}

bool gmemTiles(GmemPlan* plan, const uint32_t area[4]) {
#ifdef ARCTURUS_ENGINE_RUST
    return gmemTilesRust(plan, area);
#else
    return gmemTilesCpp(plan, area);
#endif
}

bool gmemShare(GmemPlan* plan, uint32_t touched) {
#ifdef ARCTURUS_ENGINE_RUST
    return gmemShareRust(plan, touched);
#else
    return gmemShareCpp(plan, touched);
#endif
}

void gmemFirstSharesCpp(GmemPlan* plan) {
    GmemPlan& p = *plan;
    uint32_t bytes = p.depthBpp + p.stencilBpp, before = 0;   // a pixel's, everybody's together
    const auto planned = [&](uint32_t i) { return p.bpp[i] != 0 && ((p.unplanned >> i) & 1) == 0; };
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) bytes += planned(i) ? p.bpp[i] : 0;
    const auto place = [&](uint32_t bpp, uint32_t* base, uint32_t* room) {
        *base = uint32_t(uint64_t(kGmemCcuColorOffset) * before / bytes) & ~0x3fffu;
        before += bpp;
        *room = (uint32_t(uint64_t(kGmemCcuColorOffset) * before / bytes) & ~0x3fffu) - *base;
    };
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (planned(i)) place(p.bpp[i], &p.base[i], &p.room[i]);
    }
    if (p.depthBpp != 0) place(p.depthBpp, &p.depthBase, &p.depthRoom);
    if (p.stencilBpp != 0) place(p.stencilBpp, &p.stencilBase, &p.stencilRoom);
}

bool gmemTilesCpp(GmemPlan* plan, const uint32_t area[4]) {
    GmemPlan p = *plan;
    p.x0 = area[0] & ~(kTileAlignW - 1);
    p.y0 = area[1] & ~(kTileAlignH - 1);
    const uint32_t w = area[2] + 1 - p.x0, h = area[3] + 1 - p.y0;
    // The bin width is fixed once a plan has one: a framebuffer fetch's descriptor holds it as its pitch (encodeInPass,
    // written before the area was known), and a tile laid out narrower read through it as sheared rows (the screen in
    // stripes over two tile columns). Only the grid's corner, the columns, the rows and the bin height follow the area.
    if (p.binW == 0) {
        p.cols = divUp(alignUp(w, kTileAlignW), kTileMaxW);
        p.binW = alignUp(divUp(w, p.cols), kTileAlignW);
        const uint32_t stripRows = binRows(p, p.binW);
        // (square: of the bins GMEM holds -- each height a multiple of kTileAlignH with the widest bin that fits it, a
        // multiple of kTileAlignW -- the one closest to as tall as wide, as long as they stay within a quarter more than
        // the strips', then the columns balanced. Adding columns to the strips instead lost a bin's area to the rows'
        // alignment: Maps' 832 x 16 went to 416 x 32 and stopped there)
        const uint32_t most = stripRows >= kTileAlignH ? p.cols * divUp(h, stripRows) * 5 / 4 : 0;
        uint32_t bestW = 0, bestH = 0;
        for (uint32_t bh = kTileAlignH; p.square && most != 0 && bh <= std::min(kTileMaxH, alignUp(h, kTileAlignH)); bh += kTileAlignH) {
            uint32_t bw = std::min(kTileMaxW, alignUp(w, kTileAlignW));
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                if (p.bpp[i] != 0 && ((p.unplanned >> i) & 1) == 0) bw = std::min(bw, p.room[i] / (bh * p.bpp[i]));
            }
            if (p.depthBpp != 0) bw = std::min(bw, p.depthRoom / (bh * p.depthBpp));
            if (p.stencilBpp != 0) bw = std::min(bw, p.stencilRoom / (bh * p.stencilBpp));
            bw = bw / kTileAlignW * kTileAlignW;
            if (bw < kTileAlignW) break;
            if (divUp(w, bw) * divUp(h, bh) > most) continue;
            // (the longer side in the shorter, compared without dividing; of two as near, the first)
            if (bestW == 0 || uint64_t(std::max(bw, bh)) * std::min(bestW, bestH) < uint64_t(std::max(bestW, bestH)) * std::min(bw, bh)) bestW = bw, bestH = bh;
        }
        if (bestW != 0) {
            p.cols = divUp(w, bestW);
            p.binW = alignUp(divUp(w, p.cols), kTileAlignW);
        }
    } else {
        p.cols = divUp(w, p.binW);
    }
    const uint32_t fit = binRows(p, p.binW);
    if (fit < kTileAlignH) return false;
    p.rows = divUp(h, fit);
    p.binH = alignUp(divUp(h, p.rows), kTileAlignH);
    for (uint32_t k = 0; k < 4; k++) p.area[k] = area[k];
    *plan = p;
    return true;
}

bool gmemShareCpp(GmemPlan* plan, uint32_t touched) {
    const uint32_t top = kGmemCcuColorOffset & ~0x3fffu;
    bool changed = false;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (plan->bpp[i] == 0) continue;
        // (an unplanned one is untouched: a draw that needed it ended the pass before it, CommandBuffer::draw)
        if (((touched >> i) & 1) == 0 || ((plan->unplanned >> i) & 1) != 0) {
            plan->bpp[i] = 0;
            plan->room[i] = 0;
            changed = true;
            continue;
        }
        // (up to the next touched attachment's bin: the bases rise with the index, gmemPlan's shares in order, the depth's
        // and the stencil's after them all)
        uint32_t end = plan->depthBpp != 0 ? plan->depthBase : plan->stencilBpp != 0 ? plan->stencilBase : top;
        for (uint32_t j = i + 1; j < kMaxColorOutputs; j++) {
            if (plan->bpp[j] != 0 && ((touched >> j) & 1) != 0 && ((plan->unplanned >> j) & 1) == 0) {
                end = plan->base[j];
                break;
            }
        }
        if (end - plan->base[i] != plan->room[i]) changed = true;
        plan->room[i] = end - plan->base[i];
    }
    return changed;
}

uint64_t tuneKeyOf(const RenderPass& pass) {
    uint64_t k = 0xcbf29ce484222325ull;   // FNV-1a over the window and each attachment's format
    auto mix = [&](uint64_t v) {
        for (int i = 0; i < 8; i++) k = (k ^ ((v >> (8 * i)) & 0xff)) * 0x100000001b3ull;
    };
    const auto [W, H] = windowOf(pass);
    mix(uint64_t(W) << 32 | H);
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        mix(a.texture != nullptr ? uint64_t(a.texture->format()) + 1 : 0);
    }
    return k | 1;   // (never 0, which says "not tuned")
}

// (as util_pack_color_union packs the format in its first order, WZYX, whatever the texture's: fd6_gmem.cc's
// emit_clears. The store into memory puts the others' back)
bool gmemClearWords(const FormatInfo& f, const double given[4], uint32_t out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0;
    double rgba[4];
    clears::colour(clears::channelsOf(f.format), given, rgba);
    const auto channel = [&](int c) { return float(rgba[c]); };
    // V, LEAST to 1, as so many of MOST, in the low BITS
    const auto norm = [&](int c, uint32_t bits, double least) {
        const double most = std::ldexp(1.0, int(bits) - (least < 0 ? 1 : 0)) - 1.0;
        return uint32_t(int32_t(std::nearbyint(std::clamp(rgba[c], least, 1.0) * most))) & ((1u << bits) - 1);
    };
    const auto pairs = [&](uint32_t channels, auto&& half) {
        for (uint32_t c = 0; c < channels; c++) out[c / 2] |= half(int(c)) << (16 * (c % 2));
        return true;
    };
    switch (f.fmt6) {
    case FMT6_8_8_8_8_UNORM:
        for (int c = 0; c < 4; c++) out[0] |= unorm8Of(f.srgb && c < 3 ? linearToSrgb(channel(c)) : channel(c)) << (8 * c);
        return true;
    case FMT6_8_8_8_8_SNORM:
        for (int c = 0; c < 4; c++) out[0] |= norm(c, 8, -1.0) << (8 * c);
        return true;
    case FMT6_10_10_10_2_UNORM: out[0] = norm(0, 10, 0.0) | norm(1, 10, 0.0) << 10 | norm(2, 10, 0.0) << 20 | norm(3, 2, 0.0) << 30; return true;
    case FMT6_11_11_10_FLOAT:
        out[0] = texel::smallToward0(channel(0), 6) | texel::smallToward0(channel(1), 6) << 11 | texel::smallToward0(channel(2), 5) << 22;
        return true;
    case FMT6_16_16_FLOAT: return pairs(2, [&](int c) { return halfOf(channel(c)); });
    case FMT6_16_16_16_16_FLOAT: return pairs(4, [&](int c) { return halfOf(channel(c)); });
    case FMT6_16_16_UNORM: return pairs(2, [&](int c) { return norm(c, 16, 0.0); });
    case FMT6_16_16_16_16_UNORM: return pairs(4, [&](int c) { return norm(c, 16, 0.0); });
    case FMT6_16_16_SNORM: return pairs(2, [&](int c) { return norm(c, 16, -1.0); });
    case FMT6_16_16_16_16_SNORM: return pairs(4, [&](int c) { return norm(c, 16, -1.0); });
    case FMT6_32_32_FLOAT: out[1] = fui(channel(1)); [[fallthrough]];
    case FMT6_32_FLOAT: out[0] = fui(channel(0)); return true;
    default: return false;
    }
}

bool drawAreaCpp(const Seen& seen, uint32_t area[4]) {
    const auto [x, y, width, height] = seen.viewport;
    const auto [W, H] = seen.window;
    if (W == 0 || H == 0) return false;
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(width) || !std::isfinite(height) || !(width > 0.0) || !(height > 0.0) || x >= double(W) || y >= double(H) ||
        x + width <= 0.0 || y + height <= 0.0) {
        return false;
    }
    uint32_t x0 = uint32_t(std::max(0.0, std::floor(x))), y0 = uint32_t(std::max(0.0, std::floor(y)));
    uint32_t x1 = uint32_t(std::min(double(W), std::ceil(x + width))) - 1, y1 = uint32_t(std::min(double(H), std::ceil(y + height))) - 1;
    const auto [sx, sy, across, down] = seen.scissor;
    if (across != 0) {
        if (down == 0 || uint64_t(sx) + across > W || uint64_t(sy) + down > H) return false;
        x0 = std::max(x0, sx);
        y0 = std::max(y0, sy);
        x1 = std::min(x1, sx + across - 1);
        y1 = std::min(y1, sy + down - 1);
    }
    if (x0 > x1 || y0 > y1) return false;
    area[0] = x0, area[1] = y0, area[2] = x1, area[3] = y1;
    return true;
}

bool drawArea(const RenderPass& pass, const Draw& draw, uint32_t area[4]) {
    const auto [W, H] = windowOf(pass);
    const Viewport& v = draw.viewport;
    const Scissor& s = draw.scissor;
    const Seen seen = {{v.x, v.y, v.width, v.height}, {s.x, s.y, s.width, s.height}, {W, H}};
#ifdef ARCTURUS_ENGINE_RUST
    return drawAreaRust(seen, area);
#else
    return drawAreaCpp(seen, area);
#endif
}

bool storesBuffers(const Program& program) {
    return (program.vs.k.numSsbos != 0 && (program.ssboWrites & 1)) || (program.fs.k.numSsbos != 0 && (program.ssboWrites & 2));
}
bool storesTextures(const Program& program) {
    for (const Stage* s : {&program.vs, &program.fs}) {
        for (uint32_t i = 0; i < kMaxDrawTextureSlots && i < s->k.numTextureSlots; i++) {
            if (s->k.textures[i].kind == kTexImage) return true;
        }
    }
    return false;
}

uint32_t gmemNeeds(const Program& program, const RenderPass& pass) {
    uint32_t mask = drawnAttachments(program, pass);
    for (uint32_t i = 0; i < kMaxDrawTextureSlots && i < program.fs.k.numTextureSlots; i++) {
        const uint32_t target = program.fs.k.textures[i].fbTarget;
        if (target != 0 && attachmentOf(pass, target - 1u).texture != nullptr) mask |= 1u << (target - 1u);
    }
    return mask;
}

uint32_t gmemReads(const Program& program, const RenderPass& pass) {
    uint32_t mask = 0;
    for (uint32_t i = 0; i < kMaxDrawTextureSlots && i < program.fs.k.numTextureSlots; i++) {
        const KernelTexture& t = program.fs.k.textures[i];
        if (t.fbTarget != 0 && !ownFetch(t) && attachmentOf(pass, t.fbTarget - 1u).texture != nullptr) mask |= 1u << (t.fbTarget - 1);
    }
    return mask;
}

bool fetches(const Stage& fs, uint32_t dead) {
    if (fs.fbRead == 0 || dead == 0) return fs.fbRead != 0;
    for (uint32_t i = 0; i < kMaxTextureSlots && i < fs.k.numTextureSlots; i++) {
        const KernelTexture& t = fs.k.textures[i];
        if (t.fbTarget != 0 && !(ownFetch(t) && ((dead >> (t.fbTarget - 1)) & 1) != 0)) return true;
    }
    return false;
}

uint32_t drawnAttachments(const Program& program, const RenderPass& pass) {
    uint32_t mask = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs && i < program.fs.numColorOutputs; i++) {
        if (i == 1 && program.fs.dualSrcBlend) continue;   // (the blend's second source, not attachment 1)
        const ColorBlend& cb = i == 0 ? program.blend : program.moreBlend[i - 1];
        if (program.fs.colorRegid[i] != kRegidNone && attachmentOf(pass, i).texture != nullptr && (cb.writeMask & 0xf) != 0) mask |= 1u << i;
    }
    return mask;
}

bool gmemDrawOk(const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings, const Bindings& fsBindings, std::string* why) {
    if (storesBuffers(program)) return refuse(why, "a stage that writes its device buffers: replayed per tile it would write them per tile");
    if (storesTextures(program)) return refuse(why, "a stage that writes a texture");
    if (draw.visibilityMode != 0) return refuse(why, "a visibility result: the tiles would count each sample once a tile");
    for (const Bindings* b : {&vsBindings, &fsBindings}) {
        for (const Texture* t : b->textures) {
            // (a draw sampling what the pass draws into reads memory, which in GMEM holds the target as it was before the pass)
            for (uint32_t i = 0; t != nullptr && i < kMaxColorOutputs; i++) {
                if (attachmentOf(pass, i).texture != nullptr && t->buffer() == attachmentOf(pass, i).texture->buffer()) {
                    return refuse(why, "a texture over colour attachment " + n(i) + "'s memory");
                }
            }
        }
    }
    return true;
}

}  // namespace arcturus::engine::render

// The A6xx's texture and sampler descriptors (descriptors.hpp), as Mesa's fdl6_view_init (fd6_view.c) and
// fd6_sampler_state_create (fd6_texture.cc) make them.
//
// SPDX-License-Identifier: MIT
#include "adreno/descriptors.hpp"

#include <algorithm>

#include "core/texture.hpp"

namespace arcturus::engine::descriptors {

using namespace a6xx;

namespace {

void setType(TexConst& d, a6xx_tex_type type) { d.dword[2] = (d.dword[2] & ~A6XX_TEX_CONST_2_TYPE__MASK) | A6XX_TEX_CONST_2_TYPE(type); }
void setDepth(TexConst& d, uint32_t depth) { d.dword[5] = (d.dword[5] & ~A6XX_TEX_CONST_5_DEPTH__MASK) | A6XX_TEX_CONST_5_DEPTH(depth); }

// what each of SWIZ_X..W reads now (the format's: X, Y, Z, and W or ONE), then each channel of the view its Metal
// component's: zero, one, or the field that component already reads
uint32_t swizzled(uint32_t word, const uint8_t swizzle[4]) {
    if (swizzle[0] == 2 && swizzle[1] == 3 && swizzle[2] == 4 && swizzle[3] == 5) return word;
    uint32_t now[4], out = 0;
    for (int c = 0; c < 4; c++) now[c] = (word >> (A6XX_TEX_CONST_0_SWIZ_X__SHIFT + 3 * c)) & 7;
    for (int c = 0; c < 4; c++) {
        const uint8_t s = swizzle[c];
        const uint32_t v = s == 0 ? uint32_t(A6XX_TEX_ZERO) : s == 1 ? uint32_t(A6XX_TEX_ONE) : now[(s - 2) & 3];
        out |= v << (A6XX_TEX_CONST_0_SWIZ_X__SHIFT + 3 * c);
    }
    const uint32_t fields = A6XX_TEX_CONST_0_SWIZ_X__MASK | A6XX_TEX_CONST_0_SWIZ_Y__MASK | A6XX_TEX_CONST_0_SWIZ_Z__MASK | A6XX_TEX_CONST_0_SWIZ_W__MASK;
    return (word & ~fields) | out;
}

// a level of detail as the 12-bit unsigned 4.8 fixed point the TEX_SAMP fields hold: Mesa's encoder is uint32_t(val * 256.0),
// which for Metal's default lodMaxClamp of FLT_MAX is undefined in C, so the value is clamped to the field first, as
// turnip clamps it (tu_sampler.cc:66-67: MIN2(..., 4095/256))
uint32_t lodFixed(float lod) {
    const double scaled = double(lod) * double(1u << kLodFractionBits);
    if (!(scaled > 0.0)) return 0;   // negative, zero, or NaN
    if (scaled >= double(kLodMaxFixed)) return kLodMaxFixed;
    return uint32_t(scaled);
}

}  // namespace

TexConst sampledCpp(const View& v) {
    const auto type = TextureType(v.type);
    const uint32_t slice = uint32_t(v.slice);
    TexConst d = texture2d(v.address, v.width, v.height, v.pitch, v.pitchAlign, a6xx_format(v.format), a3xx_color_swap(v.swap), v.is & View::kAlpha,
                           v.is & View::kSrgb, v.levels, v.bytes);
    switch (type) {
    case TextureType::k1D: setType(d, A6XX_TEX_1D); break;
    case TextureType::k3D:
        // fdl6_view_init's 3D view (fd6_view.c:172-177, 247-249, 308-310): DEPTH the slices, ARRAY_PITCH one slice, and
        // MIN_LAYERSZ the last level's slice -- the one level's here
        setType(d, A6XX_TEX_3D), setDepth(d, v.depth);
        d.dword[3] = A6XX_TEX_CONST_3_ARRAY_PITCH(slice) | A6XX_TEX_CONST_3_MIN_LAYERSZ(slice);
        break;
    case TextureType::kCube:
    case TextureType::kCubeArray:
        // a cube view (fd6_view.c:178-182, 247-249): TYPE CUBE, DEPTH the layers over 6 (the cubes), ARRAY_PITCH one face
        setType(d, A6XX_TEX_CUBE), setDepth(d, v.depth / 6);
        d.dword[3] = A6XX_TEX_CONST_3_ARRAY_PITCH(slice);
        break;
    case TextureType::k1DArray:
    case TextureType::k2DArray:
        // an array view (fd6_view.c:172-177, 247-249): TYPE 2D (1D for a 1D array), DEPTH the layers, ARRAY_PITCH one layer
        if (type == TextureType::k1DArray) setType(d, A6XX_TEX_1D);
        setDepth(d, v.depth);
        d.dword[3] = A6XX_TEX_CONST_3_ARRAY_PITCH(slice);
        break;
    default: break;
    }
    if (v.samples > 1) {
        // a multisample texture read by sample (texture2d_ms, ir3's isam for txf_ms): the pixels' size, the layout's pitch
        // (the samples side by side) and SAMPLES the log2 of the count (fdl6_view_init: A6XX_TEX_CONST_0_SAMPLES)
        d.dword[0] = (d.dword[0] & ~A6XX_TEX_CONST_0_SAMPLES__MASK) | A6XX_TEX_CONST_0_SAMPLES(v.samples == 4 ? MSAA_FOUR : MSAA_TWO);
    }
    if (v.is & View::kCompressed) {
        // a UBWC texture (fdl6_view_init, fd6_view.c:251-306): TILE6_3, TILE_ALL (fdl6_layout sets it for UBWC on a
        // chip without has_ubwc_linear_mipmap_fallback), and the flag buffer's address, pitch, layer and blocks
        // (a tiled layout holds every 8-bit format in WZYX order: fd6_texture_swap gives WZYX for one that is not linear,
        // and the 2D copy that fills it from the linear rows reorders a BGRA texture's bytes so)
        d.dword[0] = (d.dword[0] & ~(A6XX_TEX_CONST_0_TILE_MODE__MASK | A6XX_TEX_CONST_0_SWAP__MASK)) | A6XX_TEX_CONST_0_TILE_MODE(TILE6_3) |
                     A6XX_TEX_CONST_0_SWAP(WZYX);
        d.dword[3] |= A6XX_TEX_CONST_3_TILE_ALL | A6XX_TEX_CONST_3_FLAG;
        d.dword[7] = uint32_t(v.second);
        d.dword[8] = uint32_t(v.second >> 32);
        d.dword[9] = A6XX_TEX_CONST_9_FLAG_BUFFER_ARRAY_PITCH(v.secondLayer >> 2);
        d.dword[10] = A6XX_TEX_CONST_10_FLAG_BUFFER_PITCH(v.secondPitch) | A6XX_TEX_CONST_10_FLAG_BUFFER_LOGW(v.blockLogW) |
                      A6XX_TEX_CONST_10_FLAG_BUFFER_LOGH(v.blockLogH);
    }
    if (v.is & View::kDepth) {
        // the depth plane as the TP reads it (fdl6_view_init over a depth layout): TILE6_3, and TILE_ALL since every level
        // of a depth layout is tiled (fd6_layout.c:157-164 "Linear D/S is not supported by HW"); FMT6_32_FLOAT, the depth
        // in the first component, as fd6_format_texture gives Z32_FLOAT. Its pitch is the layout's (PITCHALIGN log2(cpp)
        // for cpp 4, fdl6_tile_alignment)
        d.dword[0] = (d.dword[0] & ~(A6XX_TEX_CONST_0_TILE_MODE__MASK | A6XX_TEX_CONST_0_MIPLVLS__MASK)) | A6XX_TEX_CONST_0_TILE_MODE(TILE6_3);
        d.dword[3] |= A6XX_TEX_CONST_3_TILE_ALL;
    }
    if (v.is & View::kTwoPlane) {
        // the second plane as fdl6_view_init gives it (fd6_view.c:255-289): its pitch over MIN_LOD_CLAMP's dword and its
        // address in dwords 7 and 8; MIPLVLS 0, its bits being the chroma siting there (cosited, Metal's default)
        d.dword[6] = A6XX_TEX_CONST_6_PLANE_PITCH(v.secondPitch);
        d.dword[7] = uint32_t(v.second);
        d.dword[8] = uint32_t(v.second >> 32);
    }
    d.dword[0] = swizzled(d.dword[0], v.swizzle);
    return d;
}

TexConst storedCpp(const View& v) {
    const auto type = TextureType(v.type);
    const uint32_t slice = uint32_t(v.slice);
    // ir3 addresses an image by as many coordinates as it has (ir3_get_image_coords): a 1D array's are (x, layer), a 2D
    // store, so the view is the 2D image whose rows are the layers -- each one row, a slice apart
    const bool rows = type == TextureType::k1DArray;
    TexConst d = image2d(v.address, v.width, rows ? v.depth : v.height, rows ? slice : v.pitch, a6xx_format(v.format), a3xx_color_swap(v.swap),
                         v.is & View::kAlpha, v.is & View::kSrgb);
    if (type == TextureType::k2DArray || type == TextureType::k3D || type == TextureType::kCube) {
        // fdl6_view_init's storage view (fd6_view.c:172-182, 390-395): ir3 addresses every layered image as 3D (stib.3d,
        // the layer as z), so what tells the TP where layer z lies is ARRAY_PITCH, and DEPTH bounds it. A cube is stored
        // as the 2D array of its six faces (fdl6_tex_type with storage); a 3D view keeps TYPE 3D and MIN_LAYERSZ as the
        // sampled view does
        const bool is3d = type == TextureType::k3D;
        if (is3d) setType(d, A6XX_TEX_3D);
        setDepth(d, v.depth);
        d.dword[3] = A6XX_TEX_CONST_3_ARRAY_PITCH(slice) | (is3d ? A6XX_TEX_CONST_3_MIN_LAYERSZ(slice) : 0u);
    }
    if (type == TextureType::k1D) setType(d, A6XX_TEX_1D);   // one coordinate (stib.1d), as the sampled view has it (fdl6_tex_type)
    return d;
}

TexSamp samplerCpp(const Sampling& s) {
    SamplerFields f;
    // MTLSamplerMinMagFilter: Nearest 0, Linear 1. Bicubic (2) is the TP's own cubic filter, which this chip has
    // (freedreno_devices.py a6xx_gen4 has_tex_filter_cubic; turnip's VK_FILTER_CUBIC_EXT, tu6_tex_filter)
    auto filter = [](uint32_t m) { return m == 2 ? A6XX_TEX_CUBIC : m == 1 ? A6XX_TEX_LINEAR : A6XX_TEX_NEAREST; };
    f.min = filter(s.min), f.mag = filter(s.mag);
    // MTLSamplerMipFilter: NotMipmapped 0 ("sampled as if it only had a single mipmap level", MTLSampler.h) is Gallium's
    // PIPE_TEX_MIPFILTER_NONE, which sets MIPFILTER_LINEAR_FAR (fd6_texture.cc:279-280; turnip: "disables mipmapping");
    // Nearest 1 sets neither bit; Linear 2 sets MIPFILTER_LINEAR_NEAR (fd6_texture.cc:265-270)
    f.mipLinearFar = s.mip == 0, f.mipLinearNear = s.mip == 2;
    // MTLSamplerAddressMode -> a6xx_tex_clamp. ClampToZero (4) and ClampToBorderColor (5) with TransparentBlack are
    // CLAMP_TO_BORDER with BCOLOR 0: entry 0 of the table every dispatch points the TP at, which with the alpha-less
    // formats' SWIZ_W = ONE (applied after the border, the XML) is Metal's "transparent zero with alpha, opaque zero
    // without" (MTLSampler.h:49-50). MirrorClampToEdge (1) is A6XX_TEX_MIRROR_CLAMP, which "only works for PoT" textures
    // (fd6_texture.cc:47) by Gallium's account; turnip maps Vulkan's mirror-clamp to it outright and offers the
    // extension unconditionally (tu_util.h:320, tu_device.cc:219), so it is taken, and measured on the phone over a
    // texture of no power-of-two size (probe 9mc). ClampToBorderColor names its colour's entry of the table
    // (writeBorderColors); ClampToZero is entry 0 whatever the colour.
    static constexpr a6xx_tex_clamp kWraps[] = {A6XX_TEX_CLAMP_TO_EDGE, A6XX_TEX_MIRROR_CLAMP,    A6XX_TEX_REPEAT,
                                                A6XX_TEX_MIRROR_REPEAT, A6XX_TEX_CLAMP_TO_BORDER, A6XX_TEX_CLAMP_TO_BORDER};
    auto wrap = [](uint32_t mode) { return kWraps[std::min(mode, 5u)]; };
    f.wrapS = wrap(s.s), f.wrapT = wrap(s.t), f.wrapR = wrap(s.r);
    f.bcolor = s.s == 5 || s.t == 5 || s.r == 5 ? s.border : 0;
    // Anisotropy as fd6_sampler_state_create takes it (fd6_texture.cc:256-273): ANISO the log2 of half the count, 8 at
    // most, and a linear filter becomes the anisotropic one under it (tex_filter)
    uint32_t aniso = 0;
    for (uint32_t half = std::min<uint32_t>(s.anisotropy >> 1, 8); half != 0; half >>= 1) aniso++;   // util_last_bit
    f.aniso = a6xx_tex_aniso(aniso);
    f.chromaLinear = f.min == A6XX_TEX_LINEAR && f.mag == A6XX_TEX_LINEAR;   // (Gallium)
    if (aniso != 0) {
        if (f.min == A6XX_TEX_LINEAR) f.min = A6XX_TEX_ANISO;
        if (f.mag == A6XX_TEX_LINEAR) f.mag = A6XX_TEX_ANISO;
    }
    // MTLCompareFunction is adreno_compare_func number for number (Never 0 ... Always 7; Gallium's "maps 1:1"); the TP
    // compares only for an instruction that asks (sample_compare's shadow sam), so a plain sample through it is plain.
    // Never (0) is no comparison, as Gallium leaves COMPARE_FUNC unwritten without a compare mode.
    f.compare = s.compare != 0;
    f.compareFunc = adreno_compare_func(s.compare);
    f.unnormCoords = s.pixels != 0;
    f.minLod88 = lodFixed(s.lodMin), f.maxLod88 = lodFixed(s.lodMax);
    return texSamp(f);
}

}  // namespace arcturus::engine::descriptors

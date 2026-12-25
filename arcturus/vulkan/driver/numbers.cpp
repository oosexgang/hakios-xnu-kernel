// SPDX-License-Identifier: MIT
#include "vulkan/driver/vk.hpp"

namespace arcturus::engine::vulkan {

namespace {

Format plain(VkFormat f, uint32_t bytes, VkFormat pair = VK_FORMAT_UNDEFINED) {
    Format r;
    r.vk = f, r.pair = pair, r.bytes = bytes;
    return r;
}
Format blocks(VkFormat f, uint32_t bytes, uint32_t w, uint32_t h, VkFormat pair = VK_FORMAT_UNDEFINED) {
    Format r = plain(f, bytes, pair);
    r.blockW = w, r.blockH = h;
    return r;
}
Format depth(VkFormat f, uint32_t bytes, VkImageAspectFlags aspects) {
    Format r = plain(f, bytes);
    r.aspects = aspects;
    return r;
}

// ASTC's block sizes in the order both have them; Metal leaves a number out where 6x6 and 8x8's rows end (191, 209, 227)
Format astc(uint32_t n, uint32_t kind) {
    static const uint8_t kSide[14][2] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6}, {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12}};
    if (n == 5) return {};
    const uint32_t i = n > 5 ? n - 1 : n;
    if (i >= 14) return {};
    const uint32_t w = kSide[i][0], h = kSide[i][1];
    const VkFormat unorm = VkFormat(VK_FORMAT_ASTC_4x4_UNORM_BLOCK + 2 * i), srgb = VkFormat(unorm + 1);
    if (kind == 2) return blocks(VkFormat(VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK + i), 16, w, h);
    return kind == 0 ? blocks(srgb, 16, w, h, unorm) : blocks(unorm, 16, w, h, srgb);
}

}  // namespace

Format formatOf(uint32_t f) {
    if (f >= 186 && f <= 200) return astc(f - 186, 0);
    if (f >= 204 && f <= 218) return astc(f - 204, 1);
    if (f >= 222 && f <= 236) return astc(f - 222, 2);
    switch (f) {
    case 1: {
        Format r = plain(VK_FORMAT_R8_UNORM, 1);
        r.alpha = true;
        return r;
    }
    case 10: return plain(VK_FORMAT_R8_UNORM, 1, VK_FORMAT_R8_SRGB);
    case 11: return plain(VK_FORMAT_R8_SRGB, 1, VK_FORMAT_R8_UNORM);
    case 12: return plain(VK_FORMAT_R8_SNORM, 1);
    case 13: return plain(VK_FORMAT_R8_UINT, 1);
    case 14: return plain(VK_FORMAT_R8_SINT, 1);
    case 20: return plain(VK_FORMAT_R16_UNORM, 2);
    case 22: return plain(VK_FORMAT_R16_SNORM, 2);
    case 23: return plain(VK_FORMAT_R16_UINT, 2);
    case 24: return plain(VK_FORMAT_R16_SINT, 2);
    case 25: return plain(VK_FORMAT_R16_SFLOAT, 2);
    case 30: return plain(VK_FORMAT_R8G8_UNORM, 2, VK_FORMAT_R8G8_SRGB);
    case 31: return plain(VK_FORMAT_R8G8_SRGB, 2, VK_FORMAT_R8G8_UNORM);
    case 32: return plain(VK_FORMAT_R8G8_SNORM, 2);
    case 33: return plain(VK_FORMAT_R8G8_UINT, 2);
    case 34: return plain(VK_FORMAT_R8G8_SINT, 2);
    case 40: return plain(VK_FORMAT_R5G6B5_UNORM_PACK16, 2);
    case 43: return plain(VK_FORMAT_A1R5G5B5_UNORM_PACK16, 2);
    case 53: return plain(VK_FORMAT_R32_UINT, 4);
    case 54: return plain(VK_FORMAT_R32_SINT, 4);
    case 55: return plain(VK_FORMAT_R32_SFLOAT, 4);
    case 60: return plain(VK_FORMAT_R16G16_UNORM, 4);
    case 62: return plain(VK_FORMAT_R16G16_SNORM, 4);
    case 63: return plain(VK_FORMAT_R16G16_UINT, 4);
    case 64: return plain(VK_FORMAT_R16G16_SINT, 4);
    case 65: return plain(VK_FORMAT_R16G16_SFLOAT, 4);
    case 70: return plain(VK_FORMAT_R8G8B8A8_UNORM, 4, VK_FORMAT_R8G8B8A8_SRGB);
    case 71: return plain(VK_FORMAT_R8G8B8A8_SRGB, 4, VK_FORMAT_R8G8B8A8_UNORM);
    case 72: return plain(VK_FORMAT_R8G8B8A8_SNORM, 4);
    case 73: return plain(VK_FORMAT_R8G8B8A8_UINT, 4);
    case 74: return plain(VK_FORMAT_R8G8B8A8_SINT, 4);
    case 80: return plain(VK_FORMAT_B8G8R8A8_UNORM, 4, VK_FORMAT_B8G8R8A8_SRGB);
    case 81: return plain(VK_FORMAT_B8G8R8A8_SRGB, 4, VK_FORMAT_B8G8R8A8_UNORM);
    case 90: return plain(VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4);
    case 92: return plain(VK_FORMAT_B10G11R11_UFLOAT_PACK32, 4);
    case 94: return plain(VK_FORMAT_A2R10G10B10_UNORM_PACK32, 4);
    case 103: return plain(VK_FORMAT_R32G32_UINT, 8);
    case 104: return plain(VK_FORMAT_R32G32_SINT, 8);
    case 105: return plain(VK_FORMAT_R32G32_SFLOAT, 8);
    case 110: return plain(VK_FORMAT_R16G16B16A16_UNORM, 8);
    case 112: return plain(VK_FORMAT_R16G16B16A16_SNORM, 8);
    case 113: return plain(VK_FORMAT_R16G16B16A16_UINT, 8);
    case 114: return plain(VK_FORMAT_R16G16B16A16_SINT, 8);
    case 115: return plain(VK_FORMAT_R16G16B16A16_SFLOAT, 8);
    case 123: return plain(VK_FORMAT_R32G32B32A32_UINT, 16);
    case 124: return plain(VK_FORMAT_R32G32B32A32_SINT, 16);
    case 125: return plain(VK_FORMAT_R32G32B32A32_SFLOAT, 16);
    // PVRTC, which the engine keeps decoded
    case 160: case 162: case 164: case 166: return plain(VK_FORMAT_R8G8B8A8_UNORM, 4, VK_FORMAT_R8G8B8A8_SRGB);
    case 161: case 163: case 165: case 167: return plain(VK_FORMAT_R8G8B8A8_SRGB, 4, VK_FORMAT_R8G8B8A8_UNORM);
    case 170: return blocks(VK_FORMAT_EAC_R11_UNORM_BLOCK, 8, 4, 4);
    case 172: return blocks(VK_FORMAT_EAC_R11_SNORM_BLOCK, 8, 4, 4);
    case 174: return blocks(VK_FORMAT_EAC_R11G11_UNORM_BLOCK, 16, 4, 4);
    case 176: return blocks(VK_FORMAT_EAC_R11G11_SNORM_BLOCK, 16, 4, 4);
    case 178: return blocks(VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK, 16, 4, 4, VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK);
    case 179: return blocks(VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK, 16, 4, 4, VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK);
    case 180: return blocks(VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK, 8, 4, 4, VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK);
    case 181: return blocks(VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK, 8, 4, 4, VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK);
    case 182: return blocks(VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK, 8, 4, 4, VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK);
    case 183: return blocks(VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK, 8, 4, 4, VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK);
    case 252: return depth(VK_FORMAT_D32_SFLOAT, 4, VK_IMAGE_ASPECT_DEPTH_BIT);
    case 260: return depth(VK_FORMAT_D32_SFLOAT_S8_UINT, 4, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    case 261: return depth(VK_FORMAT_D32_SFLOAT_S8_UINT, 1, VK_IMAGE_ASPECT_STENCIL_BIT);   // (a view of the one above)
    default: return {};
    }
}

VkFormat vertexFormatOf(uint32_t f) {
    static const VkFormat kFormats[] = {
        VK_FORMAT_UNDEFINED,
        VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8B8_UINT, VK_FORMAT_R8G8B8A8_UINT,
        VK_FORMAT_R8G8_SINT, VK_FORMAT_R8G8B8_SINT, VK_FORMAT_R8G8B8A8_SINT,
        VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8B8_UNORM, VK_FORMAT_R8G8B8A8_UNORM,
        VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8B8_SNORM, VK_FORMAT_R8G8B8A8_SNORM,
        VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16B16_UINT, VK_FORMAT_R16G16B16A16_UINT,
        VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16B16_SINT, VK_FORMAT_R16G16B16A16_SINT,
        VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16B16_UNORM, VK_FORMAT_R16G16B16A16_UNORM,
        VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16B16_SNORM, VK_FORMAT_R16G16B16A16_SNORM,
        VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16B16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT,
        VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT,
        VK_FORMAT_R32_SINT, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32A32_SINT,
        VK_FORMAT_R32_UINT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32A32_UINT,
        VK_FORMAT_A2B10G10R10_SNORM_PACK32, VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED,
        VK_FORMAT_R8_UINT, VK_FORMAT_R8_SINT, VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SNORM,
        VK_FORMAT_R16_UINT, VK_FORMAT_R16_SINT, VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SNORM, VK_FORMAT_R16_SFLOAT,
        VK_FORMAT_B10G11R11_UFLOAT_PACK32,
    };
    static_assert(sizeof kFormats / sizeof *kFormats == 55, "MTLVertexFormat, up to FloatRG11B10");
    return f < sizeof kFormats / sizeof *kFormats ? kFormats[f] : VK_FORMAT_UNDEFINED;
}

VkDescriptorType descriptorOf(Bound kind) {
    switch (kind) {
    case Bound::kUniform: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    case Bound::kStorage: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    case Bound::kTexture: return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    case Bound::kImage: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    case Bound::kSampler: return VK_DESCRIPTOR_TYPE_SAMPLER;
    case Bound::kInput: break;
    }
    return VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
}

VkBlendFactor blendFactorOf(uint32_t f) {
    static const VkBlendFactor kFactors[] = {
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE,
        VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
        VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
        VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR, VK_BLEND_FACTOR_CONSTANT_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
        VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR, VK_BLEND_FACTOR_SRC1_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA,
    };
    return f < sizeof kFactors / sizeof *kFactors ? kFactors[f] : VK_BLEND_FACTOR_ZERO;
}

const char* nameOf(VkResult r) {
    switch (r) {
    case VK_SUCCESS: return "success";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "no memory";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "no memory for the GPU";
    case VK_ERROR_INITIALIZATION_FAILED: return "it did not start";
    case VK_ERROR_DEVICE_LOST: return "the GPU is lost";
    case VK_ERROR_LAYER_NOT_PRESENT: return "a layer is missing";
    case VK_ERROR_EXTENSION_NOT_PRESENT: return "an extension is missing";
    case VK_ERROR_FEATURE_NOT_PRESENT: return "a feature is missing";
    case VK_ERROR_INCOMPATIBLE_DRIVER: return "it is no driver for this GPU";
    case VK_ERROR_TOO_MANY_OBJECTS: return "too many objects";
    case VK_ERROR_FORMAT_NOT_SUPPORTED: return "a format it does not have";
    case VK_ERROR_FRAGMENTED_POOL: case VK_ERROR_OUT_OF_POOL_MEMORY: return "a pool is used up";
    case VK_TIMEOUT: return "it takes too long";
    default: return "an error with no name here";
    }
}

}  // namespace arcturus::engine::vulkan

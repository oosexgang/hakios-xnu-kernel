// The test driver's objects: made, held to what the specification says of making one, and given back.
//
// SPDX-License-Identifier: MIT
#if defined(ARCTURUS_ENGINE_MESA) && defined(ARCTURUS_ENGINE_RUST)
#include "tests/vulkan/objects.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>

#include "core/render_shared.hpp"
#include "core/job_transport.hpp"
#include "cpu/cpu.hpp"
#include "tests/spirv/read_back.hpp"
#include "tests/vulkan/driver.hpp"
#include "vulkan/device.hpp"
#include "vulkan/stream.hpp"

namespace arcturus::engine::vulkan::test {

namespace {

unsigned gComplaints = 0;
Device gDevice;
VkInstance_T gInstance;
VkPhysicalDevice_T gPhysical;
VkDevice gOpen = nullptr;
VkCommandBuffer gCommands = nullptr;   // (a device of this driver's has one)
std::map<const void*, const char*> gLive;   // every object there is, and what it is
std::set<VkImage> gImages;
std::set<VkDeviceMemory> gMemories;

std::string n(uint64_t v) { return std::to_string(v); }

// the processor's device, whose next buffer may be memory that is there already
class Lender final : public JobTransport {
public:
    ~Lender() override { stop(); }
    std::shared_ptr<engine::Recorder> newRecorder() override { return std::make_shared<cpu::Recorder>(); }
    void* lends = nullptr;

protected:
    void* allocate(uint64_t bytes) override {
        if (lends == nullptr) return JobTransport::allocate(bytes);
        lent_.insert(lends);
        return std::exchange(lends, nullptr);
    }
    void release(void* at, uint64_t bytes) override {
        if (lent_.erase(at) == 0) JobTransport::release(at, bytes);
    }

private:
    std::set<void*> lent_;
};
Lender* gLender = nullptr;
uint64_t gHardwareBytes = 0;

}  // namespace

unsigned complaints(bool reset) {
    const unsigned was = gComplaints;
    if (reset) gComplaints = 0;
    return was;
}
void complain(const std::string& what) {
    if (gComplaints++ < 40) std::fprintf(stderr, "vulkan: %s\n", what.c_str());
    if (std::getenv("ARCTURUS_ENGINE_VULKAN_STOP") != nullptr) std::abort();
}
void cannot(const std::string& what) {
    if (!gDevice.strange) complain(what);
}
void setDevice(const Device& d) { gDevice = d; }
Gpu& gpu() { return gOpen->gpu; }
bool hangs() { return gDevice.hangs; }
void forgetObjects() { gLive.clear(), gImages.clear(), gMemories.clear(), gOpen = nullptr, gCommands = nullptr; }
bool isLive(const void* o) { return gLive.count(o) != 0; }
const std::set<VkImage>& images() { return gImages; }
const std::set<VkDeviceMemory>& memories() { return gMemories; }

template <typename T>
T* born(T* o, const char* what) {
    gLive[o] = what;
    return o;
}
template <typename T>
void gone(T* o, const char* what) {
    if (o == nullptr) return;
    const auto it = gLive.find(o);
    if (it == gLive.end() || strcmp(it->second, what) != 0) return complain(std::string("a ") + what + " destroyed that is none");
    gLive.erase(it);
    delete o;
}

// --- formats: what Vulkan's say, written down here and not taken from the code under test ------------------------------------------------

PixelFormat pixelOf(VkFormat f) {
    if (f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) {
        static const uint16_t kUnorm[] = {204, 205, 206, 207, 208, 210, 211, 212, 213, 214, 215, 216, 217, 218};
        const uint32_t k = f - VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
        return PixelFormat(kUnorm[k / 2] - (k & 1 ? 18 : 0));
    }
    switch (f) {
    case VK_FORMAT_R8_UNORM: return PixelFormat::kR8Unorm;
    case VK_FORMAT_R8_SRGB: return PixelFormat::kR8UnormSrgb;
    case VK_FORMAT_R8_SNORM: return PixelFormat::kR8Snorm;
    case VK_FORMAT_R8_UINT: return PixelFormat::kR8Uint;
    case VK_FORMAT_R8_SINT: return PixelFormat::kR8Sint;
    case VK_FORMAT_R16_UNORM: return PixelFormat::kR16Unorm;
    case VK_FORMAT_R16_SNORM: return PixelFormat::kR16Snorm;
    case VK_FORMAT_R16_UINT: return PixelFormat::kR16Uint;
    case VK_FORMAT_R16_SINT: return PixelFormat::kR16Sint;
    case VK_FORMAT_R16_SFLOAT: return PixelFormat::kR16Float;
    case VK_FORMAT_R8G8_UNORM: return PixelFormat::kRG8Unorm;
    case VK_FORMAT_R8G8_SRGB: return PixelFormat::kRG8UnormSrgb;
    case VK_FORMAT_R8G8_SNORM: return PixelFormat::kRG8Snorm;
    case VK_FORMAT_R8G8_UINT: return PixelFormat::kRG8Uint;
    case VK_FORMAT_R8G8_SINT: return PixelFormat::kRG8Sint;
    case VK_FORMAT_R5G6B5_UNORM_PACK16: return PixelFormat::kB5G6R5Unorm;
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16: return PixelFormat::kBGR5A1Unorm;
    case VK_FORMAT_R32_UINT: return PixelFormat::kR32Uint;
    case VK_FORMAT_R32_SINT: return PixelFormat::kR32Sint;
    case VK_FORMAT_R32_SFLOAT: return PixelFormat::kR32Float;
    case VK_FORMAT_R16G16_UNORM: return PixelFormat::kRG16Unorm;
    case VK_FORMAT_R16G16_SNORM: return PixelFormat::kRG16Snorm;
    case VK_FORMAT_R16G16_UINT: return PixelFormat::kRG16Uint;
    case VK_FORMAT_R16G16_SINT: return PixelFormat::kRG16Sint;
    case VK_FORMAT_R16G16_SFLOAT: return PixelFormat::kRG16Float;
    case VK_FORMAT_R8G8B8A8_UNORM: return PixelFormat::kRGBA8Unorm;
    case VK_FORMAT_R8G8B8A8_SRGB: return PixelFormat::kRGBA8UnormSrgb;
    case VK_FORMAT_R8G8B8A8_SNORM: return PixelFormat::kRGBA8Snorm;
    case VK_FORMAT_R8G8B8A8_UINT: return PixelFormat::kRGBA8Uint;
    case VK_FORMAT_R8G8B8A8_SINT: return PixelFormat::kRGBA8Sint;
    case VK_FORMAT_B8G8R8A8_UNORM: return PixelFormat::kBGRA8Unorm;
    case VK_FORMAT_B8G8R8A8_SRGB: return PixelFormat::kBGRA8UnormSrgb;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return PixelFormat::kRGB10A2Unorm;
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return PixelFormat::kBGR10A2Unorm;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return PixelFormat::kRG11B10Float;
    case VK_FORMAT_R32G32_UINT: return PixelFormat::kRG32Uint;
    case VK_FORMAT_R32G32_SINT: return PixelFormat::kRG32Sint;
    case VK_FORMAT_R32G32_SFLOAT: return PixelFormat::kRG32Float;
    case VK_FORMAT_R16G16B16A16_UNORM: return PixelFormat::kRGBA16Unorm;
    case VK_FORMAT_R16G16B16A16_SNORM: return PixelFormat::kRGBA16Snorm;
    case VK_FORMAT_R16G16B16A16_UINT: return PixelFormat::kRGBA16Uint;
    case VK_FORMAT_R16G16B16A16_SINT: return PixelFormat::kRGBA16Sint;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return PixelFormat::kRGBA16Float;
    case VK_FORMAT_R32G32B32A32_UINT: return PixelFormat::kRGBA32Uint;
    case VK_FORMAT_R32G32B32A32_SINT: return PixelFormat::kRGBA32Sint;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return PixelFormat::kRGBA32Float;
    case VK_FORMAT_EAC_R11_UNORM_BLOCK: return PixelFormat::kEAC_R11Unorm;
    case VK_FORMAT_EAC_R11_SNORM_BLOCK: return PixelFormat::kEAC_R11Snorm;
    case VK_FORMAT_EAC_R11G11_UNORM_BLOCK: return PixelFormat::kEAC_RG11Unorm;
    case VK_FORMAT_EAC_R11G11_SNORM_BLOCK: return PixelFormat::kEAC_RG11Snorm;
    case VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK: return PixelFormat::kEAC_RGBA8;
    case VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK: return PixelFormat::kEAC_RGBA8_sRGB;
    case VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK: return PixelFormat::kETC2_RGB8;
    case VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK: return PixelFormat::kETC2_RGB8_sRGB;
    case VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK: return PixelFormat::kETC2_RGB8A1;
    case VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK: return PixelFormat::kETC2_RGB8A1_sRGB;
    case VK_FORMAT_D32_SFLOAT: return PixelFormat::kDepth32Float;
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return PixelFormat::kDepth32FloatStencil8;
    default: return PixelFormat(0);
    }
}
namespace {

VertexFormat vertexOf(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UNORM: return VertexFormat::kUCharNormalized;
    case VK_FORMAT_R8_SNORM: return VertexFormat::kCharNormalized;
    case VK_FORMAT_R8_UINT: return VertexFormat::kUChar;
    case VK_FORMAT_R8_SINT: return VertexFormat::kChar;
    case VK_FORMAT_R8G8_UNORM: return VertexFormat::kUChar2Normalized;
    case VK_FORMAT_R8G8_SNORM: return VertexFormat::kChar2Normalized;
    case VK_FORMAT_R8G8_UINT: return VertexFormat::kUChar2;
    case VK_FORMAT_R8G8_SINT: return VertexFormat::kChar2;
    case VK_FORMAT_R8G8B8_UNORM: return VertexFormat::kUChar3Normalized;
    case VK_FORMAT_R8G8B8_SNORM: return VertexFormat::kChar3Normalized;
    case VK_FORMAT_R8G8B8_UINT: return VertexFormat::kUChar3;
    case VK_FORMAT_R8G8B8_SINT: return VertexFormat::kChar3;
    case VK_FORMAT_R8G8B8A8_UNORM: return VertexFormat::kUChar4Normalized;
    case VK_FORMAT_R8G8B8A8_SNORM: return VertexFormat::kChar4Normalized;
    case VK_FORMAT_R8G8B8A8_UINT: return VertexFormat::kUChar4;
    case VK_FORMAT_R8G8B8A8_SINT: return VertexFormat::kChar4;
    case VK_FORMAT_B8G8R8A8_UNORM: return VertexFormat::kUChar4Normalized_BGRA;
    case VK_FORMAT_A2B10G10R10_SNORM_PACK32: return VertexFormat::kInt1010102Normalized;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return VertexFormat::kUInt1010102Normalized;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return VertexFormat::kFloatRG11B10;
    case VK_FORMAT_R16_UNORM: return VertexFormat::kUShortNormalized;
    case VK_FORMAT_R16_SNORM: return VertexFormat::kShortNormalized;
    case VK_FORMAT_R16_UINT: return VertexFormat::kUShort;
    case VK_FORMAT_R16_SINT: return VertexFormat::kShort;
    case VK_FORMAT_R16_SFLOAT: return VertexFormat::kHalf;
    case VK_FORMAT_R16G16_UNORM: return VertexFormat::kUShort2Normalized;
    case VK_FORMAT_R16G16_SNORM: return VertexFormat::kShort2Normalized;
    case VK_FORMAT_R16G16_UINT: return VertexFormat::kUShort2;
    case VK_FORMAT_R16G16_SINT: return VertexFormat::kShort2;
    case VK_FORMAT_R16G16_SFLOAT: return VertexFormat::kHalf2;
    case VK_FORMAT_R16G16B16_UNORM: return VertexFormat::kUShort3Normalized;
    case VK_FORMAT_R16G16B16_SNORM: return VertexFormat::kShort3Normalized;
    case VK_FORMAT_R16G16B16_UINT: return VertexFormat::kUShort3;
    case VK_FORMAT_R16G16B16_SINT: return VertexFormat::kShort3;
    case VK_FORMAT_R16G16B16_SFLOAT: return VertexFormat::kHalf3;
    case VK_FORMAT_R16G16B16A16_UNORM: return VertexFormat::kUShort4Normalized;
    case VK_FORMAT_R16G16B16A16_SNORM: return VertexFormat::kShort4Normalized;
    case VK_FORMAT_R16G16B16A16_UINT: return VertexFormat::kUShort4;
    case VK_FORMAT_R16G16B16A16_SINT: return VertexFormat::kShort4;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return VertexFormat::kHalf4;
    case VK_FORMAT_R32_UINT: return VertexFormat::kUInt;
    case VK_FORMAT_R32_SINT: return VertexFormat::kInt;
    case VK_FORMAT_R32_SFLOAT: return VertexFormat::kFloat;
    case VK_FORMAT_R32G32_UINT: return VertexFormat::kUInt2;
    case VK_FORMAT_R32G32_SINT: return VertexFormat::kInt2;
    case VK_FORMAT_R32G32_SFLOAT: return VertexFormat::kFloat2;
    case VK_FORMAT_R32G32B32_UINT: return VertexFormat::kUInt3;
    case VK_FORMAT_R32G32B32_SINT: return VertexFormat::kInt3;
    case VK_FORMAT_R32G32B32_SFLOAT: return VertexFormat::kFloat3;
    case VK_FORMAT_R32G32B32A32_UINT: return VertexFormat::kUInt4;
    case VK_FORMAT_R32G32B32A32_SINT: return VertexFormat::kInt4;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return VertexFormat::kFloat4;
    default: return VertexFormat::kInvalid;
    }
}

// --- the device ------------------------------------------------------------------------------------------------------------------------------

VkPhysicalDeviceFeatures features() {
    VkPhysicalDeviceFeatures f{};
    f.robustBufferAccess = f.depthClamp = f.fillModeNonSolid = f.occlusionQueryPrecise = f.dualSrcBlend = f.sampleRateShading = f.shaderClipDistance = VK_TRUE;
    f.geometryShader = f.imageCubeArray = f.fragmentStoresAndAtomics = f.vertexPipelineStoresAndAtomics = f.shaderStorageImageExtendedFormats = VK_TRUE;
    f.independentBlend = f.alphaToOne = f.depthBiasClamp = f.textureCompressionETC2 = f.textureCompressionASTC_LDR = VK_TRUE;
    f.shaderStorageImageReadWithoutFormat = f.shaderStorageImageWriteWithoutFormat = gDevice.anyFormat;
    return f;
}
std::vector<const char*> extensions() {
    std::vector<const char*> e = {"VK_EXT_vertex_attribute_divisor", "VK_KHR_image_format_list", "VK_KHR_sampler_mirror_clamp_to_edge"};
    if (gDevice.extras) e.insert(e.end(), {"VK_EXT_shader_stencil_export", "VK_EXT_shader_viewport_index_layer"});
    if (gDevice.demote) e.push_back("VK_EXT_shader_demote_to_helper_invocation");
    if (gDevice.subgroups) e.push_back("VK_EXT_subgroup_size_control");
    e.push_back("VK_EXT_external_memory_host");
    e.push_back("VK_ANDROID_external_memory_android_hardware_buffer");
    e.push_back("VK_EXT_queue_family_foreign");
    return e;
}

VKAPI_ATTR VkResult VKAPI_CALL EnumerateInstanceVersion(uint32_t* v) { return *v = VK_API_VERSION_1_1, VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo* c, const VkAllocationCallbacks*, VkInstance* out) {
    if (c->pApplicationInfo == nullptr || c->pApplicationInfo->apiVersion < VK_API_VERSION_1_1) complain("an instance of Vulkan 1.0");
    return *out = &gInstance, VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL DestroyInstance(VkInstance, const VkAllocationCallbacks*) {
    if (gOpen != nullptr) complain("an instance destroyed before its device");
}
VKAPI_ATTR VkResult VKAPI_CALL EnumeratePhysicalDevices(VkInstance, uint32_t* count, VkPhysicalDevice* out) {
    if (out != nullptr) out[0] = &gPhysical;
    return *count = 1, VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceProperties2(VkPhysicalDevice, VkPhysicalDeviceProperties2* p) {
    VkPhysicalDeviceProperties& d = p->properties;
    d = {};
    d.apiVersion = VK_API_VERSION_1_1;
    d.deviceType = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    snprintf(d.deviceName, sizeof d.deviceName, "a driver for tests");
    VkPhysicalDeviceLimits& l = d.limits;
    l.maxImageDimension1D = l.maxImageDimension2D = l.maxImageDimensionCube = 16384, l.maxImageDimension3D = 2048, l.maxImageArrayLayers = 2048;
    l.maxUniformBufferRange = 65536, l.maxStorageBufferRange = 1u << 27, l.maxPushConstantsSize = 128, l.maxBoundDescriptorSets = 4;
    l.maxPerStageDescriptorUniformBuffers = 12, l.maxPerStageDescriptorStorageBuffers = 32, l.maxPerStageDescriptorSampledImages = 32, l.maxPerStageDescriptorStorageImages = 16;
    l.maxPerStageDescriptorSamplers = 16;
    l.maxVertexInputAttributes = l.maxVertexInputBindings = 31, l.maxVertexInputAttributeOffset = 2047, l.maxVertexInputBindingStride = 2048;
    l.maxViewportDimensions[0] = l.maxViewportDimensions[1] = 16384, l.viewportBoundsRange[0] = -32768, l.viewportBoundsRange[1] = 32767;
    l.maxComputeWorkGroupInvocations = 1024, l.maxComputeSharedMemorySize = 32768;
    for (uint32_t i = 0; i < 3; i++) l.maxComputeWorkGroupSize[i] = 1024, l.maxComputeWorkGroupCount[i] = 65535;
    l.minUniformBufferOffsetAlignment = gDevice.uniformAlign, l.minStorageBufferOffsetAlignment = gDevice.storageAlign;
    l.maxFramebufferWidth = l.maxFramebufferHeight = 16384, l.maxFramebufferLayers = 256, l.maxColorAttachments = 8;
    l.framebufferColorSampleCounts = l.framebufferDepthSampleCounts = l.framebufferStencilSampleCounts = 7;
    l.maxSamplerAnisotropy = 1;
    for (auto* x = static_cast<VkBaseOutStructure*>(p->pNext); x != nullptr; x = x->pNext) {
        if (x->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES) {
            auto& s = *reinterpret_cast<VkPhysicalDeviceSubgroupProperties*>(x);
            s.subgroupSize = gDevice.lanes;
            s.supportedStages = VK_SHADER_STAGE_COMPUTE_BIT;
            s.supportedOperations = gDevice.operations;
        } else if (x->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES) {
            auto& s = *reinterpret_cast<VkPhysicalDeviceSubgroupSizeControlProperties*>(x);
            s.minSubgroupSize = 32, s.maxSubgroupSize = 128, s.requiredSubgroupSizeStages = VK_SHADER_STAGE_COMPUTE_BIT;
        } else {
            complain("properties asked for in a structure this driver does not know");
        }
    }
}
VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceFeatures2(VkPhysicalDevice, VkPhysicalDeviceFeatures2* f) {
    f->features = features();
    for (auto* x = static_cast<VkBaseOutStructure*>(f->pNext); x != nullptr; x = x->pNext) {
        switch (x->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES: reinterpret_cast<VkPhysicalDeviceShaderDrawParametersFeatures*>(x)->shaderDrawParameters = VK_TRUE; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES:
            reinterpret_cast<VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures*>(x)->shaderDemoteToHelperInvocation = VK_TRUE;
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT:
            reinterpret_cast<VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT*>(x)->vertexAttributeInstanceRateDivisor = VK_TRUE;
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES: reinterpret_cast<VkPhysicalDeviceSubgroupSizeControlFeatures*>(x)->subgroupSizeControl = VK_TRUE; break;
        default: complain("a feature asked about in a structure this driver does not know");
        }
    }
}
VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceMemoryProperties(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties* m) {
    *m = {};
    m->memoryHeapCount = 1, m->memoryHeaps[0] = {1ull << 32, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
    constexpr VkMemoryPropertyFlags kBoth = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkMemoryPropertyFlags types[] = {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, kBoth, kBoth | VK_MEMORY_PROPERTY_HOST_CACHED_BIT};
    for (const VkMemoryPropertyFlags t : types) m->memoryTypes[m->memoryTypeCount++] = {t, 0};
}
VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice, uint32_t* count, VkQueueFamilyProperties* q) {
    // (the first can only copy)
    if (q != nullptr) q[0] = {VK_QUEUE_TRANSFER_BIT, 1, 0, {1, 1, 1}}, q[1] = {VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT, 1, 0, {1, 1, 1}};
    *count = 2;
}
VKAPI_ATTR void VKAPI_CALL GetPhysicalDeviceFormatProperties(VkPhysicalDevice, VkFormat f, VkFormatProperties* p) {
    *p = {};
    if (vertexOf(f) != VertexFormat::kInvalid) p->bufferFeatures |= VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
    const FormatInfo* i = formatInfo(pixelOf(f));
    if (i == nullptr || (i->blockW == 1 && !cpu::formatServed(i->format))) return;
    p->optimalTilingFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if (i->element == kElemFloat) p->optimalTilingFeatures |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if (i->blockW > 1) return;
    p->optimalTilingFeatures |= VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if (i->depth) p->optimalTilingFeatures |= VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
    else p->optimalTilingFeatures |= VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | (i->srgb || (!gDevice.storesBgra && f == VK_FORMAT_B8G8R8A8_UNORM) ? 0 : VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);
}
VKAPI_ATTR VkResult VKAPI_CALL EnumerateDeviceExtensionProperties(VkPhysicalDevice, const char*, uint32_t* count, VkExtensionProperties* out) {
    const std::vector<const char*> all = extensions();
    for (uint32_t i = 0; out != nullptr && i < std::min(*count, uint32_t(all.size())); i++) snprintf(out[i].extensionName, sizeof out[i].extensionName, "%s", all[i]);
    return *count = uint32_t(all.size()), VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice, const VkDeviceCreateInfo* c, const VkAllocationCallbacks*, VkDevice* out) {
    if (gOpen != nullptr) complain("a second device");
    if (c->queueCreateInfoCount != 1 || c->pQueueCreateInfos[0].queueFamilyIndex != 1) complain("a queue that cannot draw");
    auto lender = std::make_unique<Lender>();
    gLender = lender.get();
    auto* d = new VkDevice_T(std::move(lender));
    const std::vector<const char*> all = extensions();
    auto asked = [&](const char* name) {
        return std::any_of(c->ppEnabledExtensionNames, c->ppEnabledExtensionNames + c->enabledExtensionCount, [&](const char* e) { return strcmp(e, name) == 0; });
    };
    for (uint32_t i = 0; i < c->enabledExtensionCount; i++) {
        if (std::none_of(all.begin(), all.end(), [&](const char* e) { return strcmp(e, c->ppEnabledExtensionNames[i]) == 0; })) complain(std::string("no ") + c->ppEnabledExtensionNames[i] + " here");
    }
    for (auto* x = static_cast<const VkBaseInStructure*>(c->pNext); x != nullptr; x = x->pNext) {
        switch (x->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2: {
            d->features = reinterpret_cast<const VkPhysicalDeviceFeatures2*>(x)->features;
            const VkPhysicalDeviceFeatures has = features();
            for (size_t i = 0; i < sizeof has / sizeof(VkBool32); i++) {
                if (reinterpret_cast<const VkBool32*>(&d->features)[i] > reinterpret_cast<const VkBool32*>(&has)[i]) complain("a feature asked for that is not there");
            }
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES: d->drawParameters = true; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES: d->demote = asked("VK_EXT_shader_demote_to_helper_invocation"); break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT: d->rates = asked("VK_EXT_vertex_attribute_divisor"); break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES: d->sizes = asked("VK_EXT_subgroup_size_control"); break;
        default: complain("a device asked for with a structure this driver does not know");
        }
    }
    d->takes = asked("VK_EXT_external_memory_host"), d->takesHardware = asked("VK_ANDROID_external_memory_android_hardware_buffer") && asked("VK_EXT_queue_family_foreign");
    d->stencils = asked("VK_EXT_shader_stencil_export"), d->layers = asked("VK_EXT_shader_viewport_index_layer"), d->mirrors = asked("VK_KHR_sampler_mirror_clamp_to_edge");
    return *out = gOpen = d, VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL DestroyDevice(VkDevice d, const VkAllocationCallbacks*) {
    std::map<std::string, uint32_t> left;
    for (const auto& [o, what] : gLive) left[what]++;
    for (const auto& [what, count] : left) complain("a device destroyed with " + n(count) + " of its objects of kind " + what + " left");
    gLive.clear(), gImages.clear(), gMemories.clear();
    delete d;
    gOpen = nullptr;
}
VKAPI_ATTR void VKAPI_CALL GetDeviceQueue(VkDevice d, uint32_t family, uint32_t, VkQueue* q) {
    if (family != 1) complain("a queue of a family it was not made with");
    *q = &d->queue;
}

// --- memory, buffers, images --------------------------------------------------------------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL AllocateMemory(VkDevice, const VkMemoryAllocateInfo* a, const VkAllocationCallbacks*, VkDeviceMemory* out) {
    std::string why;
    void* there = nullptr;
    for (auto* x = static_cast<const VkBaseInStructure*>(a->pNext); x != nullptr; x = x->pNext) {
        if (x->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT) {
            const auto& i = *reinterpret_cast<const VkImportMemoryHostPointerInfoEXT*>(x);
            if (!gOpen->takes || i.handleType != VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT) complain("memory taken by its address with nobody asked");
            there = i.pHostPointer;
        } else if (x->sType == VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID) {
            // (here a hardware buffer is its address)
            if (!gOpen->takesHardware) complain("a hardware buffer taken with nobody asked");
            there = reinterpret_cast<const ImportHardwareBuffer*>(x)->buffer;
        } else {
            complain("memory asked for with a structure this driver does not know");
        }
    }
    if (there != nullptr && (uintptr_t(there) % 65536 != 0 || a->allocationSize % 65536 != 0)) complain("memory taken that is not whole pages");
    if (!gDevice.stale) gLender->lends = there;
    auto* m = new VkDeviceMemory_T{newBuffer(gpu(), a->allocationSize, &why), a->allocationSize, a->memoryTypeIndex, {}, there != nullptr, {}};
    if (gDevice.stale && there != nullptr && m->buffer != nullptr) memcpy(m->buffer->contents(), there, size_t(std::min<uint64_t>(a->allocationSize, 1 << 20)));
    if (m->buffer == nullptr || a->memoryTypeIndex > 2) return delete m, VK_ERROR_OUT_OF_DEVICE_MEMORY;
    gMemories.insert(m);
    return *out = born(m, "memory"), VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL FreeMemory(VkDevice, VkDeviceMemory m, const VkAllocationCallbacks*) {
    if (m != nullptr && !m->images.empty()) complain("memory given back with images in it");
    gMemories.erase(m);
    gone(m, "memory");
}
VKAPI_ATTR VkResult VKAPI_CALL MapMemory(VkDevice, VkDeviceMemory m, VkDeviceSize offset, VkDeviceSize, VkMemoryMapFlags, void** at) {
    if (m->type == 0) complain("memory mapped that the processor does not see");
    return *at = static_cast<uint8_t*>(m->buffer->contents()) + offset, VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL CreateBuffer(VkDevice, const VkBufferCreateInfo* c, const VkAllocationCallbacks*, VkBuffer* out) {
    if (c->size == 0) complain("a buffer of nothing");
    bool given = false;
    for (auto* x = static_cast<const VkBaseInStructure*>(c->pNext); x != nullptr; x = x->pNext) {
        if (x->sType != VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO) complain("a buffer asked for with a structure this driver does not know");
        else given = true;
    }
    return *out = born(new VkBuffer_T{c->size, given, c->usage, nullptr, 0}, "buffer"), VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL DestroyBuffer(VkDevice, VkBuffer b, const VkAllocationCallbacks*) { gone(b, "buffer"); }
VKAPI_ATTR void VKAPI_CALL GetBufferMemoryRequirements(VkDevice, VkBuffer b, VkMemoryRequirements* r) { *r = {(b->size + 255) / 256 * 256, 256, 6}; }
VKAPI_ATTR VkResult VKAPI_CALL BindBufferMemory(VkDevice, VkBuffer b, VkDeviceMemory m, VkDeviceSize offset) {
    if (!isLive(m) || m->type == 0 || offset % 256 != 0 || offset + b->size > m->size) complain("a buffer bound where it does not fit");
    if (isLive(m) && m->given != b->given) complain("a buffer bound in memory of another kind than it was made for");
    b->memory = m, b->offset = offset;
    return VK_SUCCESS;
}

// the processor's texture that serves as such an image
TextureDesc textureOf(const VkImageCreateInfo& c) {
    TextureDesc d;
    const bool layered = c.arrayLayers > 1, cube = (c.flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) != 0;
    d.type = c.imageType == VK_IMAGE_TYPE_3D ? TextureType::k3D
             : c.imageType == VK_IMAGE_TYPE_1D ? layered ? TextureType::k1DArray : TextureType::k1D
             : c.samples > 1 ? TextureType::k2DMultisample
             : cube ? c.arrayLayers > 6 ? TextureType::kCubeArray : TextureType::kCube
             : layered ? TextureType::k2DArray : TextureType::k2D;
    d.format = pixelOf(c.format);
    d.width = c.extent.width, d.height = c.extent.height;
    d.depth = d.type == TextureType::k3D ? c.extent.depth : c.arrayLayers;
    d.mipLevels = c.mipLevels, d.samples = c.samples;
    const bool target = c.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    d.usage = kTextureUsageRead | (c.usage & VK_IMAGE_USAGE_STORAGE_BIT ? kTextureUsageWrite : 0) | (target ? kTextureUsageRenderTarget : 0);
    return d;
}

// (what there is of a kind of image is found by trying the smallest ones)
VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceImageFormatProperties(VkPhysicalDevice, VkFormat f, VkImageType type, VkImageTiling, VkImageUsageFlags usage, VkImageCreateFlags flags,
                                                                       VkImageFormatProperties* p) {
    const bool cube = (flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) != 0, flat = type == VK_IMAGE_TYPE_1D, deep = type == VK_IMAGE_TYPE_3D;
    auto has = [&](uint32_t levels, uint32_t layers, uint32_t samples) {
        VkImageCreateInfo c{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        c.flags = flags, c.imageType = type, c.format = f, c.usage = usage;
        c.extent = {16, flat ? 1u : 16u, deep ? 2u : 1u};
        c.mipLevels = levels, c.arrayLayers = layers, c.samples = VkSampleCountFlagBits(samples);
        std::string why;
        return Texture::make(gpu(), textureOf(c), &why) != nullptr;
    };
    const uint32_t one = cube ? 6 : 1, side = deep ? 2048 : 16384;
    *p = {};
    for (uint32_t samples = 1; samples <= 8; samples *= 2) p->sampleCounts |= (samples == 1 || (!flat && !deep && !cube)) && has(1, one, samples) ? samples : 0;
    if (p->sampleCounts == 0) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    p->maxExtent = {side, flat ? 1 : side, deep ? side : 1};
    p->maxMipLevels = has(2, one, 1) ? 15 : 1;
    p->maxArrayLayers = !deep && has(1, 2 * one, 1) ? 2048 : one;
    p->maxResourceSize = 1ull << 32;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL CreateImage(VkDevice, const VkImageCreateInfo* c, const VkAllocationCallbacks*, VkImage* out) {
    auto* i = new VkImage_T{};
    i->is = *c;
    i->is.pNext = nullptr;
    for (auto* x = static_cast<const VkBaseInStructure*>(c->pNext); x != nullptr; x = x->pNext) {
        if (x->sType != VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
            complain("an image made with a structure this driver does not know");
            continue;
        }
        const auto& l = *reinterpret_cast<const VkImageFormatListCreateInfo*>(x);
        i->formats.assign(l.pViewFormats, l.pViewFormats + l.viewFormatCount);
    }
    TextureDesc d = textureOf(*c);
    const bool cube = (c->flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) != 0;
    VkFormatProperties can;
    GetPhysicalDeviceFormatProperties(nullptr, c->format, &can);
    const VkFormatFeatureFlags has = can.optimalTilingFeatures;
    const VkImageUsageFlags u = c->usage;
    const bool target = u & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    const bool other = (c->flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) != 0 && (c->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) != 0;
    if ((u & VK_IMAGE_USAGE_STORAGE_BIT && !other && !(has & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) || (u & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT && !(has & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) ||
        (u & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT && !(has & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))) {
        complain("an image of a use its format has not");
    }
    if ((u & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) && !target) complain("an input attachment that is no attachment");
    if (cube && (c->arrayLayers < 6 || c->extent.width != c->extent.height)) complain("a cube that is none");
    std::string why;
    i->texture = Texture::make(gpu(), d, &why);
    if (i->texture == nullptr) {
        complain("an image: " + why);
        return delete i, VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    memset(i->texture->contents(), 0xcd, size_t(i->texture->buffer()->length() - (static_cast<uint8_t*>(i->texture->contents()) - static_cast<uint8_t*>(i->texture->buffer()->contents()))));
    i->size = i->texture->buffer()->length() + 100;   // (as no engine would guess)
    i->parts.resize(size_t(c->mipLevels) * c->arrayLayers);
    gImages.insert(i);
    return *out = born(i, "image"), VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL DestroyImage(VkDevice, VkImage i, const VkAllocationCallbacks*) {
    if (i != nullptr && isLive(i) && i->memory != nullptr && isLive(i->memory)) i->memory->images.erase(i->offset);
    gImages.erase(i);
    gone(i, "image");
}
VKAPI_ATTR void VKAPI_CALL GetImageMemoryRequirements(VkDevice, VkImage i, VkMemoryRequirements* r) { *r = {i->size, 4096, 1}; }
VKAPI_ATTR VkResult VKAPI_CALL BindImageMemory(VkDevice, VkImage i, VkDeviceMemory m, VkDeviceSize offset) {
    if (!isLive(m) || m->type != 0 || offset % 4096 != 0 || offset + i->size > m->size) complain("an image bound where it does not fit");
    for (const auto& [at, bytes] : m->images) {
        if (at < offset + i->size && offset < at + bytes) complain("two images in one place");
    }
    m->images[offset] = i->size;
    i->memory = m, i->offset = offset;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateImageView(VkDevice, const VkImageViewCreateInfo* c, const VkAllocationCallbacks*, VkImageView* out) {
    if (!isLive(c->image) || c->image->memory == nullptr) return complain("a view of no image"), VK_ERROR_UNKNOWN;
    VkImage_T& i = *c->image;
    auto* v = new VkImageView_T{c->image, *c, i.is.usage, nullptr};
    for (auto* x = static_cast<const VkBaseInStructure*>(c->pNext); x != nullptr; x = x->pNext) {
        if (x->sType == VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO) v->usage = reinterpret_cast<const VkImageViewUsageCreateInfo*>(x)->usage;
    }
    v->is.pNext = nullptr;
    const VkImageSubresourceRange& r = c->subresourceRange;
    if (v->usage & ~i.is.usage) complain("a view of more use than its image");
    if (c->format != i.is.format) {
        if ((i.is.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) == 0) complain("a view in another format of an image that has one");
        if (!i.formats.empty() && std::find(i.formats.begin(), i.formats.end(), c->format) == i.formats.end()) complain("a view in a format its image was not told of");
    }
    VkFormatProperties can;
    GetPhysicalDeviceFormatProperties(nullptr, c->format, &can);
    if ((v->usage & VK_IMAGE_USAGE_STORAGE_BIT) && !(can.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) complain("a view stored into, of a format that is not");
    const bool deep = i.is.imageType == VK_IMAGE_TYPE_3D, flatOfDeep = deep && c->viewType != VK_IMAGE_VIEW_TYPE_3D;
    if (flatOfDeep && (i.is.flags & VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT) == 0) complain("a plane of a 3D image that was not made for it");
    const uint32_t layers = flatOfDeep ? i.is.extent.depth >> r.baseMipLevel : i.is.arrayLayers;
    if (r.levelCount == 0 || r.baseMipLevel + r.levelCount > i.is.mipLevels || r.layerCount == 0 || r.baseArrayLayer + r.layerCount > layers) complain("a view outside its image");
    const bool plain = (c->components.r == VK_COMPONENT_SWIZZLE_IDENTITY || c->components.r == VK_COMPONENT_SWIZZLE_R) && (c->components.g == VK_COMPONENT_SWIZZLE_IDENTITY || c->components.g == VK_COMPONENT_SWIZZLE_G) &&
                       (c->components.b == VK_COMPONENT_SWIZZLE_IDENTITY || c->components.b == VK_COMPONENT_SWIZZLE_B) && (c->components.a == VK_COMPONENT_SWIZZLE_IDENTITY || c->components.a == VK_COMPONENT_SWIZZLE_A);
    constexpr VkImageUsageFlags kTargets = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (!plain && (v->usage & (kTargets | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT))) complain("a swizzled view that is written");
    std::string why;
    const std::shared_ptr<Texture>& all = i.texture;
    PixelFormat f = pixelOf(c->format);
    if (v->usage & kTargets) {
        if (r.levelCount != 1 || r.layerCount != 1) complain("an attachment of several levels or layers");
        if ((v->usage & ~(kTargets | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)) != 0) cannot("this driver has no view both drawn into and sampled");
        v->texture = f == all->format() ? all : Texture::view(all, f, all->type(), 0, all->levels(), 0, all->type() == TextureType::k3D ? 1 : all->slices(), &why);
    } else {
        if (r.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT) f = PixelFormat::kX32Stencil8;
        else if (r.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT && r.aspectMask != VK_IMAGE_ASPECT_DEPTH_BIT) complain("a sampled view of two aspects");
        TextureType type;
        switch (c->viewType) {
        case VK_IMAGE_VIEW_TYPE_1D: type = TextureType::k1D; break;
        case VK_IMAGE_VIEW_TYPE_1D_ARRAY: type = TextureType::k1DArray; break;
        case VK_IMAGE_VIEW_TYPE_2D_ARRAY: type = TextureType::k2DArray; break;
        case VK_IMAGE_VIEW_TYPE_CUBE: type = TextureType::kCube; break;
        case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY: type = TextureType::kCubeArray; break;
        case VK_IMAGE_VIEW_TYPE_3D: type = TextureType::k3D; break;
        default: type = i.is.samples > 1 ? TextureType::k2DMultisample : TextureType::k2D; break;
        }
        if ((c->viewType == VK_IMAGE_VIEW_TYPE_CUBE && r.layerCount != 6) || (c->viewType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY && r.layerCount % 6 != 0)) complain("a cube without its six faces");
        if ((type == TextureType::kCube || type == TextureType::kCubeArray) && (i.is.flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) == 0) complain("a cube of an image that was not made for one");
        v->texture = Texture::view(all, f, type, r.baseMipLevel, r.levelCount, r.baseArrayLayer, r.layerCount, &why);
        if (v->texture != nullptr && !plain) {
            const VkComponentSwizzle of[4] = {c->components.r, c->components.g, c->components.b, c->components.a};
            uint8_t to[4];
            for (uint32_t k = 0; k < 4; k++) to[k] = of[k] == VK_COMPONENT_SWIZZLE_IDENTITY ? uint8_t(2 + k) : uint8_t(of[k] - VK_COMPONENT_SWIZZLE_ZERO);
            v->texture = Texture::swizzled(v->texture, to, &why);
        }
    }
    if (v->texture == nullptr) return complain("a view: " + why), delete v, VK_ERROR_UNKNOWN;
    return *out = born(v, "view"), VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL DestroyImageView(VkDevice, VkImageView v, const VkAllocationCallbacks*) { gone(v, "view"); }

VKAPI_ATTR VkResult VKAPI_CALL CreateSampler(VkDevice d, const VkSamplerCreateInfo* c, const VkAllocationCallbacks*, VkSampler* out) {
    SamplerDesc s;
    auto address = [&](VkSamplerAddressMode m) -> uint32_t {
        switch (m) {
        case VK_SAMPLER_ADDRESS_MODE_REPEAT: return 2;
        case VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT: return 3;
        case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE: return 0;
        case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER: return 5;
        default: return d->mirrors ? 1 : (complain("a mirror that is clamped, without its extension"), 0);
        }
    };
    s.minFilter = c->minFilter, s.magFilter = c->magFilter;
    s.mipFilter = c->mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR ? 2 : c->maxLod == 0.25f && c->minLod == 0 ? 0 : 1;
    s.sAddress = address(c->addressModeU), s.tAddress = address(c->addressModeV), s.rAddress = address(c->addressModeW);
    s.lodMinClamp = c->minLod, s.lodMaxClamp = c->maxLod;
    if (c->anisotropyEnable && !d->features.samplerAnisotropy) complain("a sampler with an anisotropy the device has not");
    if (c->minLod > c->maxLod || c->unnormalizedCoordinates) complain("a sampler that cannot be");
    s.compareFunction = c->compareEnable ? uint32_t(c->compareOp) : 0;
    s.borderColor = c->borderColor == VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK ? 0 : c->borderColor == VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK ? 1 : c->borderColor == VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE ? 2 : 3;
    auto* o = new VkSampler_T{};
    std::string why;
    if (!makeSampler(s, &o->sampler, &why)) complain("a sampler: " + why);
    return *out = born(o, "sampler"), VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL DestroySampler(VkDevice, VkSampler s, const VkAllocationCallbacks*) { gone(s, "sampler"); }

// --- shaders and their layouts ----------------------------------------------------------------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo* c, const VkAllocationCallbacks*, VkShaderModule* out) {
    auto* m = new VkShaderModule_T{};
    m->words.assign(c->pCode, c->pCode + c->codeSize / 4);
    const std::vector<uint32_t>& w = m->words;
    if (w.size() < 5 || w[0] != 0x07230203 || w[1] > 0x00010300) return complain("a module that is no SPIR-V Vulkan 1.1 reads"), delete m, VK_ERROR_UNKNOWN;
    struct Decorated {
        uint32_t set = ~0u, binding = ~0u;
        bool readOnly = false;
    };
    std::map<uint32_t, Decorated> decorated;
    std::map<uint32_t, uint32_t> variables;   // id: storage class
    for (size_t at = 5; at < w.size(); at += w[at] >> 16) {
        if (w[at] >> 16 == 0 || at + (w[at] >> 16) > w.size()) return complain("a module cut short"), delete m, VK_ERROR_UNKNOWN;
        switch (w[at] & 0xffff) {
        case 15: m->model = w[at + 1]; break;
        case 17: {
            const VkPhysicalDeviceFeatures& f = d->features;
            bool can = true;
            switch (w[at + 1]) {
            case 1: case 40: case 43: case 44: case 50: case 52: break;
            case 61: case 62: case 63: case 64: case 65: case 67: case 68: can = gDevice.operations >> (w[at + 1] - 61) & 1; break;
            case 2: can = f.geometryShader; break;
            case 32: can = f.shaderClipDistance; break;
            case 34: case 45: can = f.imageCubeArray; break;
            case 35: can = f.sampleRateShading; break;
            case 49: can = f.shaderStorageImageExtendedFormats; break;
            case 55: can = f.shaderStorageImageReadWithoutFormat; break;
            case 56: can = f.shaderStorageImageWriteWithoutFormat; break;
            case 4427: can = d->drawParameters; break;
            case 5013: can = d->stencils; break;
            case 5254: can = d->layers; break;
            case 5379: can = d->demote; break;
            default: can = false; break;
            }
            if (!can) complain("a module that needs capability " + n(w[at + 1]) + ", which was not asked for");
            break;
        }
        case 59: variables[w[at + 2]] = w[at + 3]; break;
        case 71:
            if (w[at + 2] == 34) decorated[w[at + 1]].set = w[at + 3];
            if (w[at + 2] == 33) decorated[w[at + 1]].binding = w[at + 3];
            if (w[at + 2] == 24) decorated[w[at + 1]].readOnly = true;
            break;
        default: break;
        }
    }
    for (const auto& [id, storage] : variables) {
        if (storage == 9) m->pushes = true;
        if (storage != 0 && storage != 2 && storage != 12) continue;
        const Decorated& x = decorated[id];
        if (x.set == ~0u || x.binding == ~0u) complain("a resource of a module with no place");
        m->bindings.push_back({x.set, x.binding, !x.readOnly && (storage == 12 || (storage == 0 && x.binding >= kStorageImages && x.binding < kSamplers))});
    }
    return *out = born(m, "shader"), VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL DestroyShaderModule(VkDevice, VkShaderModule m, const VkAllocationCallbacks*) { gone(m, "shader"); }
VKAPI_ATTR VkResult VKAPI_CALL CreateDescriptorSetLayout(VkDevice, const VkDescriptorSetLayoutCreateInfo* c, const VkAllocationCallbacks*, VkDescriptorSetLayout* out) {
    auto* l = new VkDescriptorSetLayout_T{};
    for (uint32_t i = 0; i < c->bindingCount; i++) {
        if (l->at(c->pBindings[i].binding) != nullptr) complain("a set with two bindings of one number");
        l->bindings.push_back(c->pBindings[i]);
    }
    return *out = born(l, "set layout"), VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL DestroyDescriptorSetLayout(VkDevice, VkDescriptorSetLayout l, const VkAllocationCallbacks*) { gone(l, "set layout"); }
VKAPI_ATTR VkResult VKAPI_CALL CreatePipelineLayout(VkDevice, const VkPipelineLayoutCreateInfo* c, const VkAllocationCallbacks*, VkPipelineLayout* out) {
    if (c->setLayoutCount > 4) complain("more than four sets");
    auto* l = new VkPipelineLayout_T{{c->pSetLayouts, c->pSetLayouts + c->setLayoutCount}, {c->pPushConstantRanges, c->pPushConstantRanges + c->pushConstantRangeCount}};
    for (const VkDescriptorSetLayout s : l->sets) {
        if (!isLive(s)) complain("a pipeline layout of no set layout");
    }
    return *out = born(l, "pipeline layout"), VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL DestroyPipelineLayout(VkDevice, VkPipelineLayout l, const VkAllocationCallbacks*) { gone(l, "pipeline layout"); }

// --- passes and pipelines ----------------------------------------------------------------------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL CreateRenderPass(VkDevice, const VkRenderPassCreateInfo* c, const VkAllocationCallbacks*, VkRenderPass* out) {
    auto* p = new VkRenderPass_T{};
    p->attachments.assign(c->pAttachments, c->pAttachments + c->attachmentCount);
    if (c->subpassCount != 1) complain("a pass of several subpasses: this driver has one");
    const VkSubpassDescription& s = c->pSubpasses[0];
    p->colors.assign(s.pColorAttachments, s.pColorAttachments + s.colorAttachmentCount);
    if (s.pResolveAttachments != nullptr) p->resolves.assign(s.pResolveAttachments, s.pResolveAttachments + s.colorAttachmentCount);
    p->inputs.assign(s.pInputAttachments, s.pInputAttachments + s.inputAttachmentCount);
    if (s.pDepthStencilAttachment != nullptr) p->depth = *s.pDepthStencilAttachment;
    for (uint32_t i = 0; i < c->dependencyCount; i++) {
        const VkSubpassDependency& d = c->pDependencies[i];
        p->waitsForItself |= d.srcSubpass == 0 && d.dstSubpass == 0 && (d.dependencyFlags & VK_DEPENDENCY_BY_REGION_BIT) && (d.srcStageMask & VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT) &&
                             (d.dstStageMask & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) && (d.srcAccessMask & VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT) && (d.dstAccessMask & VK_ACCESS_INPUT_ATTACHMENT_READ_BIT);
    }
    auto check = [&](const VkAttachmentReference& r, VkSampleCountFlagBits samples) {
        if (r.attachment == VK_ATTACHMENT_UNUSED) return samples;
        if (r.attachment >= p->attachments.size()) return complain("a reference to no attachment"), samples;
        const VkAttachmentDescription& a = p->attachments[r.attachment];
        if (a.initialLayout == VK_IMAGE_LAYOUT_UNDEFINED && a.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) complain("an attachment loaded from nothing");
        if (a.initialLayout != r.layout || a.finalLayout != r.layout) complain("this driver moves no attachment's layout");
        if (samples != 0 && a.samples != samples) complain("attachments of different samples");
        return a.samples;
    };
    VkSampleCountFlagBits samples = VkSampleCountFlagBits(0);
    for (const auto& r : p->colors) samples = check(r, samples);
    check(p->depth, samples);
    for (const auto& r : p->resolves) check(r, r.attachment == VK_ATTACHMENT_UNUSED ? samples : VK_SAMPLE_COUNT_1_BIT);
    for (const auto& r : p->inputs) {
        if (r.attachment != VK_ATTACHMENT_UNUSED && r.layout != VK_IMAGE_LAYOUT_GENERAL) complain("an attachment read and written, and not in the general layout");
    }
    return *out = born(p, "render pass"), VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL DestroyRenderPass(VkDevice, VkRenderPass p, const VkAllocationCallbacks*) { gone(p, "render pass"); }
VKAPI_ATTR VkResult VKAPI_CALL CreateFramebuffer(VkDevice, const VkFramebufferCreateInfo* c, const VkAllocationCallbacks*, VkFramebuffer* out) {
    auto* f = new VkFramebuffer_T{*c->renderPass, {c->pAttachments, c->pAttachments + c->attachmentCount}, c->width, c->height};
    if (c->attachmentCount != f->pass.attachments.size()) complain("a framebuffer of another number of attachments than its pass");
    for (uint32_t i = 0; i < c->attachmentCount && i < f->pass.attachments.size(); i++) {
        const VkImageView v = f->views[i];
        if (!isLive(v)) {
            complain("a framebuffer of no view");
            continue;
        }
        const VkImageCreateInfo& im = v->image->is;
        const uint32_t level = v->is.subresourceRange.baseMipLevel;
        if (v->is.format != f->pass.attachments[i].format || im.samples != f->pass.attachments[i].samples) complain("a framebuffer whose attachment is not the pass's");
        if (std::max(1u, im.extent.width >> level) < c->width || std::max(1u, im.extent.height >> level) < c->height) complain("a framebuffer larger than its attachment");
    }
    return *out = born(f, "framebuffer"), VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL DestroyFramebuffer(VkDevice, VkFramebuffer f, const VkAllocationCallbacks*) { gone(f, "framebuffer"); }
// (what a driver gives out begins with VkPipelineCacheHeaderVersionOne: 32 bytes)
VKAPI_ATTR VkResult VKAPI_CALL CreatePipelineCache(VkDevice, const VkPipelineCacheCreateInfo* i, const VkAllocationCallbacks*, VkPipelineCache* out) {
    auto* c = new VkPipelineCache_T;
    if (i->initialDataSize != 0) {
        const auto* at = static_cast<const uint8_t*>(i->pInitialData);
        if (i->initialDataSize < 32 || (i->initialDataSize - 32) % 8 != 0 || at[0] != 32) complain("a pipeline cache this driver did not give");
        for (size_t n = 32; n + 8 <= i->initialDataSize; n += 8) {
            uint64_t key;
            memcpy(&key, at + n, 8);
            c->compiled.insert(key);
        }
    }
    return *out = born(c, "pipeline cache"), VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL GetPipelineCacheData(VkDevice, VkPipelineCache c, size_t* bytes, void* data) {
    const size_t all = 32 + 8 * c->compiled.size();
    if (data == nullptr) return *bytes = all, VK_SUCCESS;
    if (*bytes < all) return VK_INCOMPLETE;
    auto* at = static_cast<uint8_t*>(data);
    memset(at, 0, 32);
    at[0] = 32;
    for (const uint64_t key : c->compiled) at += at == data ? 32 : 8, memcpy(at, &key, 8);
    return *bytes = all, VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL MergePipelineCaches(VkDevice, VkPipelineCache to, uint32_t count, const VkPipelineCache* from) {
    for (uint32_t i = 0; i < count; i++) to->compiled.insert(from[i]->compiled.begin(), from[i]->compiled.end());
    return VK_SUCCESS;
}
unsigned gAnew = 0;
void lookUp(VkPipelineCache c, std::initializer_list<const VkPipelineShaderStageCreateInfo*> stages) {
    uint64_t key = 0;
    for (const auto* s : stages) {
        for (const uint32_t w : s != nullptr ? s->module->words : std::vector<uint32_t>{}) key = (key ^ w) * 0x100000001b3ull;
    }
    if (c == VK_NULL_HANDLE || c->compiled.insert(key).second) gAnew++;
}
VKAPI_ATTR void VKAPI_CALL DestroyPipelineCache(VkDevice, VkPipelineCache c, const VkAllocationCallbacks*) { gone(c, "pipeline cache"); }

bool takeStage(VkPipeline_T* p, uint32_t slot, const VkPipelineShaderStageCreateInfo* s, ShaderStage stage, uint32_t samples) {
    static const std::vector<uint32_t> kNothing;
    if (s != nullptr) {
        if (!isLive(s->module)) return complain("a pipeline of no shader"), false;
        if (s->module->model != (stage == kVertex ? 0u : stage == kFragment ? 4u : 5u)) complain("a shader used as another stage");
        const VkShaderStageFlags bit = s->stage;
        for (const auto& b : s->module->bindings) {
            const VkDescriptorSetLayoutBinding* at = b.set < p->layout.sets.size() ? p->layout.sets[b.set]->at(b.binding) : nullptr;
            if (at == nullptr || (at->stageFlags & bit) == 0) complain("a shader's binding " + n(b.binding) + " of set " + n(b.set) + " is not in the pipeline's layout");
            p->bindings.push_back(b);
        }
        p->pushes |= s->module->pushes;
        if (s->module->pushes && std::none_of(p->layout.pushes.begin(), p->layout.pushes.end(), [&](const VkPushConstantRange& r) { return r.stageFlags & bit; })) complain("push constants the layout has not");
    }
    std::string why;
    p->stages[slot] = compileSpirv(s != nullptr ? s->module->words : kNothing, stage, p->local, samples, stage == kKernel ? p->lanes : 32, &why);
    if (p->stages[slot] == nullptr) complain("a shader: " + why);
    return p->stages[slot] != nullptr;
}
uint32_t factorOf(VkBlendFactor f) {
    static const uint8_t kMetal[] = {0, 1, 2, 3, 6, 7, 4, 5, 8, 9, 11, 12, 13, 14, 10, 15, 16, 17, 18};
    return kMetal[f];
}
StencilFace faceOf(const VkStencilOpState& s) { return {uint32_t(s.compareOp), uint32_t(s.failOp), uint32_t(s.depthFailOp), uint32_t(s.passOp), s.compareMask, s.writeMask}; }

VKAPI_ATTR VkResult VKAPI_CALL CreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo* c, const VkAllocationCallbacks*, VkPipeline* out) {
    if (count != 1) complain("one pipeline at a time");
    auto* p = new VkPipeline_T{};
    p->point = VK_PIPELINE_BIND_POINT_GRAPHICS;
    p->layout = *c->layout, p->pass = *c->renderPass;
    const VkPipelineShaderStageCreateInfo *vs = nullptr, *fs = nullptr;
    for (uint32_t i = 0; i < c->stageCount; i++) (c->pStages[i].stage == VK_SHADER_STAGE_VERTEX_BIT ? vs : fs) = &c->pStages[i];
    lookUp(cache, {vs, fs});
    const uint32_t samples = c->pMultisampleState->rasterizationSamples;
    p->local[0] = p->local[1] = p->local[2] = 1;
    if (!takeStage(p, 0, vs, kVertex, samples) || !takeStage(p, 1, fs, kFragment, samples)) return delete p, VK_ERROR_UNKNOWN;
    Program& to = p->program;
    to.vs = p->stages[0]->stage, to.fs = p->stages[1]->stage;
    to.name = "a pipeline";
    std::string why;
    if (!render::link(to.vs, to.fs, &to.link, &why)) complain("the two stages: " + why);
    to.samples = samples;
    to.alphaToCoverage = c->pMultisampleState->alphaToCoverageEnable, to.alphaToOne = c->pMultisampleState->alphaToOneEnable;
    if (to.alphaToOne && !d->features.alphaToOne) complain("alpha to one, which was not asked for");
    // --- vertices ---
    const VkPipelineVertexInputStateCreateInfo& in = *c->pVertexInputState;
    for (uint32_t i = 0; i < in.vertexAttributeDescriptionCount; i++) {
        const VkVertexInputAttributeDescription& a = in.pVertexAttributeDescriptions[i];
        if (vertexOf(a.format) == VertexFormat::kInvalid) complain("a vertex format this driver has not: " + n(a.format));
        to.vertexDescriptor.attributes[a.location] = {vertexOf(a.format), a.offset, a.binding};
        p->vertexBuffers |= 1u << a.binding;
    }
    uint32_t described = 0;
    for (uint32_t i = 0; i < in.vertexBindingDescriptionCount; i++) {
        const VkVertexInputBindingDescription& b = in.pVertexBindingDescriptions[i];
        described |= 1u << b.binding;
        to.vertexDescriptor.layouts[b.binding] = {b.stride, b.stride == 0 ? VertexStep::kConstant : b.inputRate == VK_VERTEX_INPUT_RATE_INSTANCE ? VertexStep::kPerInstance : VertexStep::kPerVertex, 1};
    }
    // (Metal's one row of buffers holds a stage's own and its vertices, Vulkan's two: these go where the others are not)
    uint32_t taken = 1u << kPushBlock;
    for (const auto& b : p->bindings) taken |= b.set == 0 ? 1u << b.binding % 32 : 0;
    const VertexDescriptor said = to.vertexDescriptor;
    for (uint32_t i = 0; i < 32; i++) {
        if ((p->vertexBuffers >> i & 1) == 0) continue;
        uint32_t slot = 0;
        while (slot < kMaxVertexBuffers && (taken >> slot & 1)) slot++;
        if (slot == kMaxVertexBuffers) {
            complain("more buffers than this driver has places for");
            break;
        }
        taken |= 1u << slot;
        p->vertexSlots[i] = uint8_t(slot);
        to.vertexDescriptor.layouts[slot] = said.layouts[i];
        for (uint32_t k = 0; k < in.vertexAttributeDescriptionCount; k++) {
            const VkVertexInputAttributeDescription& a = in.pVertexAttributeDescriptions[k];
            if (a.binding == i) to.vertexDescriptor.attributes[a.location].bufferIndex = slot;
        }
    }
    if (p->vertexBuffers & ~described) complain("an attribute of a vertex buffer that is not described");
    for (auto* x = static_cast<const VkBaseInStructure*>(in.pNext); x != nullptr; x = x->pNext) {
        if (x->sType != VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT || !d->rates) {
            complain("vertices with a structure this driver does not know");
            continue;
        }
        const auto& r = *reinterpret_cast<const VkPipelineVertexInputDivisorStateCreateInfoEXT*>(x);
        for (uint32_t i = 0; i < r.vertexBindingDivisorCount; i++) to.vertexDescriptor.layouts[r.pVertexBindingDivisors[i].binding].stepRate = r.pVertexBindingDivisors[i].divisor;
    }
    // --- what is drawn, and how ---
    Draw& draw = p->draw;
    const VkPrimitiveTopology t = c->pInputAssemblyState->topology;
    static const VkPrimitiveTopology kTopologies[] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
                                                      VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
    draw.primitive = Primitive(std::find(kTopologies, kTopologies + 5, t) - kTopologies);
    const bool strip = t == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP || t == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    if (c->pInputAssemblyState->primitiveRestartEnable != VkBool32(strip)) complain(strip ? "a strip that does not begin again where Metal's does" : "a list that begins again");
    if (t == VK_PRIMITIVE_TOPOLOGY_POINT_LIST && to.vs.pointSizeRegid == a6xx::kRegidNone) cannot("points of no size");
    const VkPipelineRasterizationStateCreateInfo& r = *c->pRasterizationState;
    to.rasterizes = !r.rasterizerDiscardEnable;
    if (r.polygonMode != VK_POLYGON_MODE_FILL && !d->features.fillModeNonSolid) complain("outlines, which were not asked for");
    if (r.depthClampEnable && !d->features.depthClamp) complain("depths clamped, which was not asked for");
    if (r.lineWidth != 1) complain("a line of another width than 1");
    draw.outlined = r.polygonMode == VK_POLYGON_MODE_LINE, draw.depthClamp = r.depthClampEnable;
    draw.cullMode = r.cullMode, draw.winding = r.frontFace == VK_FRONT_FACE_CLOCKWISE ? 0 : 1;
    draw.bias.constant = r.depthBiasEnable ? 1 : 0;   // (whether; how much is said later)
    if (const VkPipelineDepthStencilStateCreateInfo* z = c->pDepthStencilState; z != nullptr && c->renderPass->depth.attachment != VK_ATTACHMENT_UNUSED) {
        if (z->depthTestEnable) draw.depth.compare = z->depthCompareOp, draw.depth.write = z->depthWriteEnable;
        draw.stencil.enabled = z->stencilTestEnable;
        draw.stencil.front = faceOf(z->front), draw.stencil.back = faceOf(z->back);
    }
    const VkPipelineColorBlendStateCreateInfo& b = *c->pColorBlendState;
    if (b.attachmentCount != p->pass.colors.size()) complain("blending for another number of colours than the pass has");
    for (uint32_t i = 0; i < b.attachmentCount && i < kMaxColorOutputs; i++) {
        const VkPipelineColorBlendAttachmentState& a = b.pAttachments[i];
        ColorBlend& o = i == 0 ? to.blend : to.moreBlend[i - 1];
        o.enabled = a.blendEnable;
        o.rgbOp = a.colorBlendOp, o.alphaOp = a.alphaBlendOp;
        o.srcRgb = factorOf(a.srcColorBlendFactor), o.dstRgb = factorOf(a.dstColorBlendFactor), o.srcAlpha = factorOf(a.srcAlphaBlendFactor), o.dstAlpha = factorOf(a.dstAlphaBlendFactor);
        o.writeMask = 0;
        for (uint32_t k = 0; k < 4; k++) o.writeMask |= a.colorWriteMask >> k & 1 ? 8u >> k : 0;
        if (i > 0 && !d->features.independentBlend && memcmp(&a, b.pAttachments, sizeof a) != 0) complain("colours blended each its own way, which was not asked for");
    }
    return *out = born(p, "pipeline"), VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL CreateComputePipelines(VkDevice d, VkPipelineCache cache, uint32_t count, const VkComputePipelineCreateInfo* c, const VkAllocationCallbacks*, VkPipeline* out) {
    if (count != 1) complain("one pipeline at a time");
    auto* p = new VkPipeline_T{};
    p->point = VK_PIPELINE_BIND_POINT_COMPUTE;
    lookUp(cache, {&c->stage});
    p->layout = *c->layout;
    for (uint32_t i = 0; i < 3; i++) p->local[i] = 1;
    if (const VkSpecializationInfo* s = c->stage.pSpecializationInfo) {
        for (uint32_t i = 0; i < s->mapEntryCount; i++) {
            const VkSpecializationMapEntry& e = s->pMapEntries[i];
            if (e.constantID < 3 && e.size == 4 && e.offset + 4 <= s->dataSize) memcpy(&p->local[e.constantID], static_cast<const uint8_t*>(s->pData) + e.offset, 4);
            else complain("a constant of a kernel that is none of its three");
        }
    }
    bool asked = false;
    for (auto* x = static_cast<const VkBaseInStructure*>(c->stage.pNext); x != nullptr; x = x->pNext) {
        asked |= d->sizes && x->sType == VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO &&
                 reinterpret_cast<const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo*>(x)->requiredSubgroupSize == 32;
    }
    const std::vector<uint32_t>& w = c->stage.module->words;
    for (size_t at = 5; at < w.size(); at += w[at] >> 16) {
        if (w[at] == (2u << 16 | 17) && w[at + 1] == 61 && d->sizes && !asked) {
            complain("a kernel of SIMD-groups that did not say how large");
            break;
        }
    }
    p->lanes = asked ? 32 : gDevice.lanes;
    if (!takeStage(p, 0, &c->stage, kKernel, 1)) return delete p, VK_ERROR_UNKNOWN;
    return *out = born(p, "pipeline"), VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL DestroyPipeline(VkDevice, VkPipeline p, const VkAllocationCallbacks*) { gone(p, "pipeline"); }

// --- sets --------------------------------------------------------------------------------------------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL CreateDescriptorPool(VkDevice, const VkDescriptorPoolCreateInfo* c, const VkAllocationCallbacks*, VkDescriptorPool* out) {
    auto* p = new VkDescriptorPool_T{c->maxSets, c->maxSets, {}, {}, {}};
    for (uint32_t i = 0; i < c->poolSizeCount; i++) p->room[c->pPoolSizes[i].type] += c->pPoolSizes[i].descriptorCount;
    p->left = p->room;
    return *out = born(p, "pool"), VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL ResetDescriptorPool(VkDevice, VkDescriptorPool p, VkDescriptorPoolResetFlags) {
    for (const VkDescriptorSet s : p->given) gone(s, "set");
    p->given.clear();
    p->setsLeft = p->sets, p->left = p->room;
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL DestroyDescriptorPool(VkDevice d, VkDescriptorPool p, const VkAllocationCallbacks*) {
    ResetDescriptorPool(d, p, 0);
    gone(p, "pool");
}
VKAPI_ATTR VkResult VKAPI_CALL AllocateDescriptorSets(VkDevice, const VkDescriptorSetAllocateInfo* a, VkDescriptorSet* out) {
    VkDescriptorPool_T& p = *a->descriptorPool;
    for (uint32_t i = 0; i < a->descriptorSetCount; i++) {
        std::map<VkDescriptorType, uint32_t> needs;
        for (const auto& b : a->pSetLayouts[i]->bindings) needs[b.descriptorType] += b.descriptorCount;
        if (p.setsLeft == 0) return VK_ERROR_OUT_OF_POOL_MEMORY;
        for (const auto& [type, count] : needs) {
            if (p.left[type] < count) return VK_ERROR_OUT_OF_POOL_MEMORY;
        }
        for (const auto& [type, count] : needs) p.left[type] -= count;
        p.setsLeft--;
        p.given.push_back(out[i] = born(new VkDescriptorSet_T{*a->pSetLayouts[i], {}}, "set"));
    }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL UpdateDescriptorSets(VkDevice, uint32_t count, const VkWriteDescriptorSet* w, uint32_t copies, const VkCopyDescriptorSet*) {
    if (copies != 0) complain("this driver copies no descriptors");
    for (uint32_t i = 0; i < count; i++) {
        if (w[i].dstSet->taken) complain("a set written after a command took it");
    }
    for (uint32_t i = 0; i < count; i++) {
        const VkDescriptorSetLayoutBinding* b = w[i].dstSet->layout.at(w[i].dstBinding);
        if (b == nullptr || b->descriptorType != w[i].descriptorType || w[i].descriptorCount != 1) {
            complain("a descriptor written where there is none of its kind");
            continue;
        }
        VkDescriptorSet_T::Bound& to = w[i].dstSet->bound[w[i].dstBinding];
        to = {w[i].descriptorType, {}, {}};
        if (w[i].descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && w[i].descriptorType != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            to.image = *w[i].pImageInfo;
            continue;
        }
        to.buffer = *w[i].pBufferInfo;
        const bool uniform = w[i].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        const VkDescriptorBufferInfo& x = to.buffer;
        if (!isLive(x.buffer) || (x.buffer->usage & (uniform ? VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT : VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) == 0) complain("a buffer bound that is not for it");
        else if (x.offset % (uniform ? gDevice.uniformAlign : gDevice.storageAlign) != 0 || x.range == 0 || x.offset + x.range > x.buffer->size) complain("a buffer bound at " + n(x.offset) + ", " + n(x.range) + " of " + n(x.buffer->size));
        if (uniform && x.range > 65536) complain("a uniform buffer of " + n(x.range) + " bytes");
    }
}
VKAPI_ATTR VkResult VKAPI_CALL CreateQueryPool(VkDevice, const VkQueryPoolCreateInfo* c, const VkAllocationCallbacks*, VkQueryPool* out) {
    std::string why;
    auto* q = new VkQueryPool_T{newBuffer(gpu(), 8 * c->queryCount, &why), std::vector<uint8_t>(c->queryCount)};
    return *out = born(q, "query pool"), VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL DestroyQueryPool(VkDevice, VkQueryPool q, const VkAllocationCallbacks*) { gone(q, "query pool"); }
VKAPI_ATTR VkResult VKAPI_CALL GetQueryPoolResults(VkDevice, VkQueryPool q, uint32_t first, uint32_t count, size_t bytes, void* to, VkDeviceSize, VkQueryResultFlags flags) {
    if ((flags & VK_QUERY_RESULT_64_BIT) == 0 || bytes < 8 * count) complain("counts asked for in words too short");
    for (uint32_t i = first; i < first + count; i++) {
        if (q->state[i] != 2) complain("a count read that was not made");
    }
    memcpy(to, static_cast<uint64_t*>(q->counts->contents()) + first, 8 * count);
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL CreateCommandPool(VkDevice, const VkCommandPoolCreateInfo*, const VkAllocationCallbacks*, VkCommandPool* out) {
    return *out = born(new VkCommandPool_T, "command pool"), VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL DestroyCommandPool(VkDevice, VkCommandPool p, const VkAllocationCallbacks*) {
    delete gCommands;
    gCommands = nullptr;
    gone(p, "command pool");
}
VKAPI_ATTR VkResult VKAPI_CALL AllocateCommandBuffers(VkDevice, const VkCommandBufferAllocateInfo* a, VkCommandBuffer* out) {
    if (a->commandBufferCount != 1 || gCommands != nullptr) complain("more command buffers than this driver has");
    return *out = gCommands = new VkCommandBuffer_T, VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL ResetCommandPool(VkDevice, VkCommandPool, VkCommandPoolResetFlags) {
    if (gCommands != nullptr) *gCommands = VkCommandBuffer_T{};
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL CreateFence(VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence* out) { return *out = born(new VkFence_T, "fence"), VK_SUCCESS; }
VKAPI_ATTR void VKAPI_CALL DestroyFence(VkDevice, VkFence f, const VkAllocationCallbacks*) { gone(f, "fence"); }
VKAPI_ATTR VkResult VKAPI_CALL ResetFences(VkDevice, uint32_t count, const VkFence* f) {
    for (uint32_t i = 0; i < count; i++) f[i]->signalled = false;
    return VK_SUCCESS;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice, const char* name);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance instance, const char* name) {
    struct Named {
        const char* name;
        PFN_vkVoidFunction function;
        bool global;
    };
#define GLOBAL(f) {"vk" #f, reinterpret_cast<PFN_vkVoidFunction>(f), true},
#define ONE(f) {"vk" #f, reinterpret_cast<PFN_vkVoidFunction>(f), false},
    static const Named kAll[] = {
        ARCTURUS_VK_GLOBAL(GLOBAL) ONE(DestroyInstance) ONE(EnumeratePhysicalDevices) ONE(GetPhysicalDeviceProperties2) ONE(GetPhysicalDeviceFeatures2)
        ONE(GetPhysicalDeviceMemoryProperties) ONE(GetPhysicalDeviceQueueFamilyProperties) ONE(GetPhysicalDeviceFormatProperties) ONE(GetPhysicalDeviceImageFormatProperties) ONE(EnumerateDeviceExtensionProperties)
        ONE(CreateDevice) ONE(GetDeviceProcAddr)
    };
    for (const Named& x : kAll) {
        if (strcmp(x.name, name) == 0 && (instance != nullptr || x.global)) return x.function;
    }
    return nullptr;
}
VKAPI_ATTR VkResult VKAPI_CALL GetMemoryHostPointerPropertiesEXT(VkDevice, VkExternalMemoryHandleTypeFlagBits, const void*, VkMemoryHostPointerPropertiesEXT* p) {
    return p->memoryTypeBits = 6, VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL GetAndroidHardwareBufferPropertiesANDROID(VkDevice, const void*, HardwareBufferProperties* p) {
    return p->allocationSize = gHardwareBytes, p->memoryTypeBits = 2, VK_SUCCESS;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice, const char* name) {
    static const std::map<std::string, PFN_vkVoidFunction> kAll = {
#define NAMED(f) {"vk" #f, reinterpret_cast<PFN_vkVoidFunction>(f)},
        ARCTURUS_VK_DEVICE(NAMED) NAMED(GetMemoryHostPointerPropertiesEXT) NAMED(GetAndroidHardwareBufferPropertiesANDROID)
    };
    const auto it = kAll.find(name);
    return it != kAll.end() ? it->second : nullptr;
}

}  // namespace

void* driver() { return reinterpret_cast<void*>(GetInstanceProcAddr); }
unsigned compiledAnew() { return std::exchange(gAnew, 0u); }
void setHardwareBytes(uint64_t bytes) { gHardwareBytes = bytes; }
std::unique_ptr<Transport> openDevice(std::string* why) {
    const char* e = std::getenv("ARCTURUS_ENGINE_THROUGH_VULKAN");
    if (e != nullptr && *e == '2') return openFar(why);
    if (const char* file = std::getenv("ARCTURUS_ENGINE_CAPTURE")) return openCapture(file, why);
    std::unique_ptr<Link> link = openDriver(driver(), false, why);
    return link != nullptr ? vulkan::openDevice(std::move(link)) : nullptr;
}
bool asked() {
    const char* e = std::getenv("ARCTURUS_ENGINE_THROUGH_VULKAN");
    return e != nullptr && (*e == '1' || *e == '2');
}

}  // namespace arcturus::engine::vulkan::test
#endif

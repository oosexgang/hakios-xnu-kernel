// Vulkan's functions, found one by one: nothing here is linked against a Vulkan library.
//
// SPDX-License-Identifier: MIT
#pragma once

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include "vulkan/stream.hpp"

// (its structures are named by their first field, and the rest are zeros: that is what they are made for)
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

namespace arcturus::engine::vulkan {

#define ARCTURUS_VK_GLOBAL(F) F(EnumerateInstanceVersion) F(CreateInstance)
#define ARCTURUS_VK_INSTANCE(F)                                                                                                                       \
    F(DestroyInstance) F(EnumeratePhysicalDevices) F(GetPhysicalDeviceProperties2) F(GetPhysicalDeviceFeatures2) F(GetPhysicalDeviceMemoryProperties) \
    F(GetPhysicalDeviceQueueFamilyProperties) F(GetPhysicalDeviceFormatProperties) F(GetPhysicalDeviceImageFormatProperties) F(EnumerateDeviceExtensionProperties) F(CreateDevice)              \
    F(GetDeviceProcAddr)
#define ARCTURUS_VK_DEVICE(F)                                                                                                                         \
    F(DestroyDevice) F(GetDeviceQueue) F(AllocateMemory) F(FreeMemory) F(MapMemory) F(CreateBuffer) F(DestroyBuffer) F(GetBufferMemoryRequirements)   \
    F(BindBufferMemory) F(CreateImage) F(DestroyImage) F(GetImageMemoryRequirements) F(BindImageMemory) F(CreateImageView) F(DestroyImageView)        \
    F(CreateSampler) F(DestroySampler) F(CreateShaderModule) F(DestroyShaderModule) F(CreateDescriptorSetLayout) F(DestroyDescriptorSetLayout)        \
    F(CreatePipelineLayout) F(DestroyPipelineLayout) F(CreateRenderPass) F(DestroyRenderPass) F(CreateFramebuffer) F(DestroyFramebuffer)              \
    F(CreatePipelineCache) F(DestroyPipelineCache) F(GetPipelineCacheData) F(MergePipelineCaches) F(CreateGraphicsPipelines) F(CreateComputePipelines) F(DestroyPipeline) F(CreateDescriptorPool)    \
    F(ResetDescriptorPool) F(DestroyDescriptorPool) F(AllocateDescriptorSets) F(UpdateDescriptorSets) F(CreateQueryPool) F(DestroyQueryPool)          \
    F(GetQueryPoolResults) F(CreateCommandPool) F(DestroyCommandPool) F(AllocateCommandBuffers) F(ResetCommandPool) F(BeginCommandBuffer)             \
    F(EndCommandBuffer) F(QueueSubmit) F(DeviceWaitIdle) F(CreateFence) F(DestroyFence) F(ResetFences) F(WaitForFences) F(CmdPipelineBarrier)         \
    F(CmdBeginRenderPass) F(CmdEndRenderPass) F(CmdBindPipeline) F(CmdBindDescriptorSets) F(CmdBindVertexBuffers) F(CmdBindIndexBuffer)              \
    F(CmdPushConstants) F(CmdSetViewport) F(CmdSetScissor) F(CmdSetDepthBias) F(CmdSetBlendConstants) F(CmdSetStencilReference) F(CmdDraw)            \
    F(CmdDrawIndexed) F(CmdDrawIndirect) F(CmdDrawIndexedIndirect) F(CmdDispatch) F(CmdDispatchIndirect) F(CmdCopyBuffer) F(CmdFillBuffer)            \
    F(CmdCopyBufferToImage) F(CmdCopyImageToBuffer) F(CmdCopyImage) F(CmdBlitImage) F(CmdResolveImage) F(CmdClearColorImage) F(CmdResetQueryPool)     \
    F(CmdBeginQuery) F(CmdEndQuery)

// What Android adds (vulkan_android.h), here without its header: an AHardwareBuffer is a pointer
struct ImportHardwareBuffer {
    VkStructureType sType;
    const void* pNext;
    void* buffer;
};
struct HardwareBufferProperties {
    VkStructureType sType;
    void* pNext;
    VkDeviceSize allocationSize;
    uint32_t memoryTypeBits;
};
typedef VkResult(VKAPI_PTR* GetHardwareBufferProperties)(VkDevice device, const void* buffer, HardwareBufferProperties* properties);

struct Functions {
#define ARCTURUS_VK_MEMBER(name) PFN_vk##name name = nullptr;
    ARCTURUS_VK_GLOBAL(ARCTURUS_VK_MEMBER)
    ARCTURUS_VK_INSTANCE(ARCTURUS_VK_MEMBER)
    ARCTURUS_VK_DEVICE(ARCTURUS_VK_MEMBER)
#undef ARCTURUS_VK_MEMBER
};

// Metal's numbers as Vulkan has them; VK_FORMAT_UNDEFINED where there is none
struct Format {
    VkFormat vk = VK_FORMAT_UNDEFINED;
    VkFormat pair = VK_FORMAT_UNDEFINED;   // the same with or without sRGB
    uint32_t bytes = 0, blockW = 1, blockH = 1;
    VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT;
    bool alpha = false;                    // an alpha alone, here a red alone
};
Format formatOf(uint32_t mtlPixelFormat);
VkFormat vertexFormatOf(uint32_t mtlVertexFormat);
VkDescriptorType descriptorOf(Bound kind);
VkBlendFactor blendFactorOf(uint32_t mtlBlendFactor);
const char* nameOf(VkResult r);

}  // namespace arcturus::engine::vulkan

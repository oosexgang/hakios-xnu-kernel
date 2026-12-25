// Between the two halves of the test driver: objects.cpp, which makes things, and commands.cpp, which does the work.
//
// SPDX-License-Identifier: MIT
#pragma once

#include "tests/vulkan/state.hpp"

namespace arcturus::engine::vulkan::test {

Gpu& gpu();
bool isLive(const void* object);
const std::set<VkImage>& images();
const std::set<VkDeviceMemory>& memories();
PixelFormat pixelOf(VkFormat f);

#define ARCTURUS_TEST_COMMANDS(F)                                                                                                                      \
    F(DeviceWaitIdle) F(BeginCommandBuffer) F(EndCommandBuffer) F(QueueSubmit) F(WaitForFences) F(CmdPipelineBarrier) F(CmdBeginRenderPass)            \
    F(CmdEndRenderPass) F(CmdBindPipeline) F(CmdBindDescriptorSets) F(CmdBindVertexBuffers) F(CmdBindIndexBuffer) F(CmdPushConstants)                 \
    F(CmdSetViewport) F(CmdSetScissor) F(CmdSetDepthBias) F(CmdSetBlendConstants) F(CmdSetStencilReference) F(CmdDraw) F(CmdDrawIndexed)              \
    F(CmdDrawIndirect) F(CmdDrawIndexedIndirect) F(CmdDispatch) F(CmdDispatchIndirect) F(CmdCopyBuffer) F(CmdFillBuffer) F(CmdCopyBufferToImage)      \
    F(CmdCopyImageToBuffer) F(CmdCopyImage) F(CmdBlitImage) F(CmdResolveImage) F(CmdClearColorImage) F(CmdResetQueryPool) F(CmdBeginQuery) F(CmdEndQuery)
// (declared as what they are: each of the type Vulkan gives a pointer to it)
#define ARCTURUS_TEST_DECLARE(f) extern const PFN_vk##f f;
ARCTURUS_TEST_COMMANDS(ARCTURUS_TEST_DECLARE)

}  // namespace arcturus::engine::vulkan::test

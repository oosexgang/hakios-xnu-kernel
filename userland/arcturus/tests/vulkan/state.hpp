// What the test driver keeps of each Vulkan object, and of who has written what and who may see it.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "compiler/compiler.hpp"
#include "core/command.hpp"
#include "core/texture.hpp"
#include "vulkan/driver/vk.hpp"

namespace arcturus::engine::vulkan::test {

void complain(const std::string& what);
bool hangs();
void forgetObjects();
// what is allowed, but not done here: the processor draws it no more than Metal does
void cannot(const std::string& what);

// Who wrote a thing last, for whom that has been made visible, and who has read it since: held to the memory model as far as
// one queue goes. What was done since the last barrier is kept by its place in the thing, what came before it for all of it.
class Known {
public:
    struct Access {
        VkPipelineStageFlags stage;   // one
        VkAccessFlags how;
        uint64_t begin = 0, end = ~0ull;
    };
    // COMMAND: whose it is; what one command does at once does not wait for itself
    void use(const Access& a, uint64_t command, const std::string& what);
    void barrier(VkPipelineStageFlags from, VkAccessFlags written, VkPipelineStageFlags to, VkAccessFlags seen);
    // a new layout is written by the barrier itself, which must have waited for everybody before
    void moved(VkPipelineStageFlags from, VkAccessFlags written, VkPipelineStageFlags to, VkAccessFlags seen, const std::string& what);
    // whether the processor sees what was written, once the work is done
    bool shown();

private:
    static constexpr uint32_t kStages = 17;
    struct Recent {
        Access a;
        uint64_t command;
    };
    void settle();
    std::vector<Recent> recent_;
    VkPipelineStageFlags wrote_ = 0, after_ = 0;   // AFTER: who waits for the writers
    VkAccessFlags how_ = 0;
    bool available_ = true;
    VkAccessFlags seen_[kStages] = {};
    VkPipelineStageFlags read_ = 0, afterRead_[kStages] = {};
};

}  // namespace arcturus::engine::vulkan::test

struct VkInstance_T {};
struct VkPhysicalDevice_T {};
struct VkQueue_T {};
struct VkDevice_T {
    explicit VkDevice_T(std::unique_ptr<arcturus::engine::Transport> t) : gpu(std::move(t)) {}
    arcturus::engine::Gpu gpu;
    VkQueue_T queue;
    VkPhysicalDeviceFeatures features{};
    bool takes = false, takesHardware = false, demote = false, sizes = false, rates = false, drawParameters = false, stencils = false, layers = false, mirrors = false;
};
struct VkDeviceMemory_T {
    std::shared_ptr<arcturus::engine::Buffer> buffer;
    uint64_t size;
    uint32_t type;
    std::map<uint64_t, uint64_t> images;   // what is bound in it: where, how much
    bool given = false;                    // it was there before the driver
    arcturus::engine::vulkan::test::Known known;
};
struct VkBuffer_T {
    uint64_t size;
    bool given;            // made for memory that is
    VkBufferUsageFlags usage;
    VkDeviceMemory memory;
    uint64_t offset;
};
struct VkImage_T {
    VkImageCreateInfo is;
    std::vector<VkFormat> formats;
    std::shared_ptr<arcturus::engine::Texture> texture;
    uint64_t size;
    VkDeviceMemory memory;
    uint64_t offset;
    struct Part {
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        arcturus::engine::vulkan::test::Known known;
    };
    std::vector<Part> parts;
    Part& part(uint32_t level, uint32_t layer) { return parts[level * is.arrayLayers + layer]; }
};
struct VkImageView_T {
    VkImage image;
    VkImageViewCreateInfo is;
    VkImageUsageFlags usage;
    std::shared_ptr<arcturus::engine::Texture> texture;   // as a shader sees it, or (an attachment's) the whole image in its format
};
struct VkSampler_T {
    arcturus::engine::Sampler sampler;
};
struct VkShaderModule_T {
    std::vector<uint32_t> words;
    struct Binding {
        uint32_t set, binding;
        bool writes;
    };
    std::vector<Binding> bindings;
    uint32_t model;
    bool pushes;
};
struct VkDescriptorSetLayout_T {
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    const VkDescriptorSetLayoutBinding* at(uint32_t n) const {
        for (const auto& b : bindings) {
            if (b.binding == n) return &b;
        }
        return nullptr;
    }
};
struct VkPipelineLayout_T {
    std::vector<VkDescriptorSetLayout> sets;
    std::vector<VkPushConstantRange> pushes;
};
struct VkRenderPass_T {
    std::vector<VkAttachmentDescription> attachments;
    std::vector<VkAttachmentReference> colors, resolves, inputs;
    VkAttachmentReference depth{VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED};
    bool waitsForItself = false;
    bool serves(const VkRenderPass_T& o) const;   // compatible
};
struct VkFramebuffer_T {
    VkRenderPass_T pass;
    std::vector<VkImageView> views;
    uint32_t width, height;
};
struct VkPipelineCache_T {
    std::set<uint64_t> compiled;   // a number for each pipeline
};
struct VkPipeline_T {
    VkPipelineBindPoint point;
    VkPipelineLayout_T layout;
    std::shared_ptr<arcturus::engine::CompiledStage> stages[2];   // vertex and fragment, or the kernel
    std::vector<VkShaderModule_T::Binding> bindings;
    bool pushes = false;
    uint32_t local[3] = {};
    uint32_t lanes = 32;   // of a kernel's SIMD-group
    arcturus::engine::Program program{};
    arcturus::engine::Draw draw{};                                // what of it the pipeline has
    VkRenderPass_T pass;
    uint32_t vertexBuffers = 0;                                   // by Vulkan's number, and where the engine's draw finds each
    uint8_t vertexSlots[32] = {};
};
struct VkDescriptorPool_T {
    uint32_t setsLeft, sets;
    std::map<VkDescriptorType, uint32_t> left, room;
    std::vector<VkDescriptorSet> given;
};
struct VkDescriptorSet_T {
    VkDescriptorSetLayout_T layout;
    struct Bound {
        VkDescriptorType type;
        VkDescriptorBufferInfo buffer;
        VkDescriptorImageInfo image;
    };
    std::map<uint32_t, Bound> bound;
    bool taken = false;   // by a command: written no more
};
struct VkQueryPool_T {
    std::shared_ptr<arcturus::engine::Buffer> counts;
    std::vector<uint8_t> state;   // 0: not reset, 1: reset, 2: done
};
struct VkCommandPool_T {};
struct VkFence_T {
    bool signalled = false;
};
struct VkCommandBuffer_T {
    std::vector<std::function<void()>> commands;
    enum { kFresh, kRecording, kReady, kGone } state = kFresh;
    // what is bound, as the next draw finds it
    struct Now {
        VkPipeline pipelines[2] = {};
        struct {
            VkDescriptorSet set = VK_NULL_HANDLE;
            VkPipelineLayout_T layout;
        } sets[2][4];
        uint32_t push[32] = {};
        bool pushed = false;
        struct {
            VkBuffer buffer = VK_NULL_HANDLE;
            uint64_t offset = 0;
        } vertices[32], indices;
        VkIndexType indexType = VK_INDEX_TYPE_UINT16;
        VkViewport viewport{};
        VkRect2D scissor{};
        float bias[3] = {}, blend[4] = {};
        uint32_t reference[2] = {};
        uint32_t given = 0;               // of the dynamic state, a bit each
        VkQueryPool pool = VK_NULL_HANDLE;
        uint32_t query = 0;
    } now;
    struct PassItem {
        Now now;
        bool barrier = false;             // (one that lets a fragment stage read what was drawn)
        VkBuffer arguments = VK_NULL_HANDLE;
        uint64_t argumentsAt = 0;
        bool indexed = false;
        uint32_t count = 0, instances = 0, first = 0, firstInstance = 0;
        int32_t baseVertex = 0;
    };
    struct Pass {
        VkRenderPass pass;
        VkFramebuffer frame;
        VkRect2D area;
        std::vector<VkClearValue> clears;
        std::vector<PassItem> items;
    };
    std::shared_ptr<Pass> pass;
};

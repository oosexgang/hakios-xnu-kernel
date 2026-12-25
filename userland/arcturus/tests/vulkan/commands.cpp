// The test driver's commands: written down as they are recorded and done, one after another, when their fence is waited for.
//
// SPDX-License-Identifier: MIT
#if defined(ARCTURUS_ENGINE_MESA) && defined(ARCTURUS_ENGINE_RUST)
#include <algorithm>
#include <cstring>

#include "cpu/cpu.hpp"
#include "tests/spirv/read_back.hpp"
#include "tests/vulkan/objects.hpp"

namespace arcturus::engine::vulkan::test {

// --- who may see what ----------------------------------------------------------------------------------------------------------------------

namespace {

constexpr VkAccessFlags kWrites = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                                  VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
constexpr VkPipelineStageFlags kIndirect = VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, kInput = VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, kVs = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                               kEarly = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT, kFs = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, kLate = VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                               kColor = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, kCs = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, kTransfer = VK_PIPELINE_STAGE_TRANSFER_BIT,
                               kHost = VK_PIPELINE_STAGE_HOST_BIT;
constexpr VkPipelineStageFlags kOrder[] = {kIndirect, kInput, kVs, kEarly, kFs, kLate, kColor};
constexpr VkPipelineStageFlags kEvery = kIndirect | kInput | kVs | kEarly | kFs | kLate | kColor | kCs | kTransfer;

// a wait for a stage is one for those before it, and makes those after it wait
VkPipelineStageFlags before(VkPipelineStageFlags s) {
    if (s & (VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT)) return kEvery | s;
    for (int i = 6; i > 0; i--) s |= s & kOrder[i] ? kOrder[i - 1] : 0;
    return s & kCs ? s | kIndirect : s;
}
VkPipelineStageFlags after(VkPipelineStageFlags s) {
    if (s & (VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT)) return kEvery | s;
    if (s & kIndirect) s |= kCs;
    for (int i = 0; i < 6; i++) s |= s & kOrder[i] ? kOrder[i + 1] : 0;
    return s;
}
std::string n(uint64_t v) { return std::to_string(v); }
std::string hex(uint64_t v) {
    char t[24];
    snprintf(t, sizeof t, "%#llx", static_cast<unsigned long long>(v));
    return t;
}
const char* nameOf(VkPipelineStageFlags s) {
    switch (s) {
    case kIndirect: return "the reading of arguments";
    case kInput: return "the reading of vertices";
    case kVs: return "a vertex stage";
    case kEarly: return "the early tests";
    case kFs: return "a fragment stage";
    case kLate: return "the late tests";
    case kColor: return "the writing of colours";
    case kCs: return "a kernel";
    case kTransfer: return "a copy";
    default: return "the processor";
    }
}

}  // namespace

void Known::use(const Access& a, uint64_t command, const std::string& what) {
    const uint32_t s = uint32_t(__builtin_ctz(a.stage));
    const bool writes = a.how & kWrites;
    if (wrote_ != 0) {
        if ((after_ & a.stage) == 0) complain(what + ": " + nameOf(a.stage) + " does not wait for who wrote it (stages " + hex(wrote_) + ")");
        else if (a.how & ~seen_[s]) complain(what + ": " + nameOf(a.stage) + " waits, and does not see what was written (access " + hex(how_) + ", for " + hex(a.how & ~seen_[s]) + ")");
    }
    if (writes) {
        for (uint32_t r = 0; r < kStages; r++) {
            if ((read_ >> r & 1) && (afterRead_[r] & a.stage) == 0) complain(what + ": " + nameOf(a.stage) + " writes it while " + nameOf(1u << r) + " may still read it");
        }
    }
    for (const Recent& r : recent_) {
        if (r.command == command || r.a.end <= a.begin || a.end <= r.a.begin || (!writes && (r.a.how & kWrites) == 0)) continue;
        complain(what + ": " + nameOf(a.stage) + " with no barrier after " + nameOf(r.a.stage) + " of an earlier command");
        break;
    }
    recent_.push_back({a, command});
}
void Known::settle() {
    VkPipelineStageFlags wrote = 0, read = 0;
    VkAccessFlags how = 0;
    for (const Recent& r : recent_) {
        if (r.a.how & kWrites) wrote |= r.a.stage, how |= r.a.how & kWrites;
        if (r.a.how & ~kWrites) read |= r.a.stage;
    }
    recent_.clear();
    if (wrote != 0) {
        wrote_ = wrote, how_ = how, after_ = 0, available_ = false, read_ = 0;
        memset(seen_, 0, sizeof seen_);
        memset(afterRead_, 0, sizeof afterRead_);
    }
    for (uint32_t s = 0; s < kStages; s++) afterRead_[s] = read >> s & 1 ? 0 : afterRead_[s];
    read_ |= read;
}
void Known::barrier(VkPipelineStageFlags from, VkAccessFlags written, VkPipelineStageFlags to, VkAccessFlags seen) {
    settle();
    const VkPipelineStageFlags first = before(from), second = after(to);
    if (wrote_ != 0) {
        const bool direct = (wrote_ & ~first) == 0;
        if (direct || (after_ & first) != 0) {
            if (direct && (wrote_ & ~from) == 0 && (how_ & ~written) == 0) available_ = true;
            for (uint32_t s = 0; available_ && s < kStages; s++) seen_[s] |= to >> s & 1 ? seen : 0;
            after_ |= second;
        }
    }
    for (uint32_t s = 0; s < kStages; s++) {
        if ((read_ >> s & 1) && ((first >> s & 1) || (afterRead_[s] & first))) afterRead_[s] |= second;
    }
}
void Known::moved(VkPipelineStageFlags from, VkAccessFlags written, VkPipelineStageFlags to, VkAccessFlags seen, const std::string& what) {
    settle();
    const VkPipelineStageFlags first = before(from);
    if (wrote_ != 0) {
        const bool direct = (wrote_ & ~first) == 0;
        if (!direct && (after_ & first) == 0) complain(what + ": a new layout that does not wait for who wrote it (stages " + hex(wrote_) + ")");
        else if (!available_ && ((wrote_ & ~from) != 0 || (how_ & ~written) != 0)) complain(what + ": a new layout of what was written and not made available");
    }
    for (uint32_t s = 0; s < kStages; s++) {
        if ((read_ >> s & 1) && !(first >> s & 1) && (afterRead_[s] & first) == 0) complain(what + ": a new layout while " + nameOf(1u << s) + " may still read it");
    }
    wrote_ = to, how_ = 0, after_ = after(to), available_ = true, read_ = 0;
    for (uint32_t s = 0; s < kStages; s++) seen_[s] = to >> s & 1 ? seen : 0;
}
bool Known::shown() {
    settle();
    return wrote_ == 0 || how_ == 0 || (seen_[__builtin_ctz(kHost)] & VK_ACCESS_HOST_READ_BIT) != 0;
}

namespace {

uint64_t gCommand = 0;   // the one being done

// --- memory ------------------------------------------------------------------------------------------------------------------------------------

struct Bytes {
    uint8_t* at = nullptr;
    VkDeviceMemory memory = nullptr;
    uint64_t offset = 0;
};
Bytes bytesOf(VkBuffer b, uint64_t offset, uint64_t bytes, VkBufferUsageFlags usage, VkPipelineStageFlags stage, VkAccessFlags how, const char* what) {
    if (!isLive(b) || !isLive(b->memory)) return complain(std::string(what) + ": no buffer"), Bytes{};
    if ((b->usage & usage) == 0) complain(std::string(what) + ": a buffer that was not made for it");
    if (offset > b->size || bytes > b->size - offset) return complain(std::string(what) + ": " + n(bytes) + " bytes at " + n(offset) + " of a buffer of " + n(b->size)), Bytes{};
    const uint64_t at = b->offset + offset;
    b->memory->known.use({stage, how, at, at + bytes}, gCommand, what);
    return {static_cast<uint8_t*>(b->memory->buffer->contents()) + at, b->memory, at};
}

struct Rows {
    uint8_t* at = nullptr;
    uint64_t pitch = 0;
    uint32_t width = 0, height = 0;   // of the level, in texels
    uint32_t blockW = 1, blockH = 1, bytes = 0;
};
Rows rowsOf(const VkImage_T& i, VkImageAspectFlags aspect, uint32_t level, uint32_t slice) {
    const Texture& t = *i.texture;
    const TextureLevel l = t.level(level);
    Rows r;
    auto* all = static_cast<uint8_t*>(t.contents());
    r.width = l.width, r.height = l.height;
    if (aspect == VK_IMAGE_ASPECT_STENCIL_BIT) {
        r.at = all + t.stencilOffset(), r.pitch = t.stencilPitch(), r.bytes = 1;
        return r;
    }
    r.at = all + l.offset + slice * t.sliceBytes();
    r.pitch = t.samples() > 1 ? t.bytesPerRow() : l.pitch;
    r.bytes = t.info().bytesPerPixel * t.samples();
    r.blockW = t.info().blockW, r.blockH = t.info().blockH;
    return r;
}
// what nobody promised to keep: gone at once
void spoil(const VkImage_T& i, VkImageAspectFlags aspects, uint32_t level, uint32_t slice, uint32_t width = ~0u, uint32_t height = ~0u, int with = 0xcd) {
    for (const VkImageAspectFlags a : {VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_ASPECT_STENCIL_BIT}) {
        if ((aspects & a) == 0) continue;
        const Rows r = rowsOf(i, a, level, slice);
        const uint32_t w = std::min(width, r.width), h = std::min(height, r.height);
        for (uint32_t y = 0; y < (h + r.blockH - 1) / r.blockH; y++) memset(r.at + y * r.pitch, with, size_t((w + r.blockW - 1) / r.blockW) * r.bytes);
    }
}
uint32_t planesOf(const VkImage_T& i, uint32_t level) { return i.is.imageType == VK_IMAGE_TYPE_3D ? std::max(1u, i.is.extent.depth >> level) : 1; }
std::string nameOf(const VkImage_T& i, uint32_t level, uint32_t layer) {
    return "level " + n(level) + ", layer " + n(layer) + " of an image " + n(i.is.extent.width) + "x" + n(i.is.extent.height) + " of format " + n(i.is.format);
}
VkImage_T::Part* partOf(VkImage i, uint32_t level, uint32_t layer, VkImageLayout layout, const char* what) {
    if (!isLive(i) || !isLive(i->memory)) return complain(std::string(what) + ": no image"), nullptr;
    if (level >= i->is.mipLevels || layer >= i->is.arrayLayers) return complain(std::string(what) + ": outside its image"), nullptr;
    VkImage_T::Part& p = i->part(level, layer);
    if (p.layout != layout) complain(std::string(what) + ": " + nameOf(*i, level, layer) + " is in layout " + n(p.layout) + ", not " + n(layout));
    return &p;
}

// --- barriers --------------------------------------------------------------------------------------------------------------------------------------

struct Barrier {
    VkPipelineStageFlags from, to;
    std::vector<VkMemoryBarrier> memory;
    std::vector<VkImageMemoryBarrier> images;
};
VkAccessFlags accessOf(VkPipelineStageFlags s) {
    VkAccessFlags a = 0;
    if (s & (VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT)) return ~0u;
    if (s & kIndirect) a |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    if (s & kInput) a |= VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
    if (s & (kVs | kFs | kCs)) a |= VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    if (s & kFs) a |= VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
    if (s & (kEarly | kLate)) a |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    if (s & kColor) a |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    if (s & kTransfer) a |= VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    if (s & kHost) a |= VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT;
    return a;
}
void run(const Barrier& b) {
    VkAccessFlags written = 0, seen = 0;
    for (const VkMemoryBarrier& m : b.memory) written |= m.srcAccessMask, seen |= m.dstAccessMask;
    std::map<VkImage_T::Part*, const VkImageMemoryBarrier*> named;
    for (const VkImageMemoryBarrier& i : b.images) {
        const VkImageSubresourceRange& r = i.subresourceRange;
        if (!isLive(i.image) || !isLive(i.image->memory) || r.baseMipLevel + r.levelCount > i.image->is.mipLevels || r.baseArrayLayer + r.layerCount > i.image->is.arrayLayers) {
            complain("a barrier for no part of an image");
            continue;
        }
        const VkFormat f = i.image->is.format;
        const VkImageAspectFlags all = f == VK_FORMAT_D32_SFLOAT ? VK_IMAGE_ASPECT_DEPTH_BIT : f == VK_FORMAT_D32_SFLOAT_S8_UINT ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        if (r.aspectMask != all) complain("a barrier for some of an image's aspects");
        if (i.newLayout == VK_IMAGE_LAYOUT_UNDEFINED) complain("an image moved into no layout");
        static const std::pair<VkImageLayout, VkImageUsageFlags> kNeeds[] = {
            {VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT},
            {VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT},
            {VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT},
            {VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_USAGE_TRANSFER_SRC_BIT},
            {VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_USAGE_TRANSFER_DST_BIT}};
        for (const auto& [layout, usage] : kNeeds) {
            if (i.newLayout == layout && (i.image->is.usage & usage) == 0) complain("an image moved into a layout for a use it was not made with");
        }
        if ((i.srcAccessMask & ~accessOf(b.from)) || (i.dstAccessMask & ~accessOf(b.to))) complain("a barrier for an access its stages do not make");
        for (uint32_t l = r.baseMipLevel; l < r.baseMipLevel + r.levelCount; l++) {
            for (uint32_t k = r.baseArrayLayer; k < r.baseArrayLayer + r.layerCount; k++) {
                VkImage_T::Part& p = i.image->part(l, k);
                if (!named.emplace(&p, &i).second) complain(nameOf(*i.image, l, k) + " twice in one barrier");
                const VkAccessFlags w = written | i.srcAccessMask, s = seen | i.dstAccessMask;
                if (i.oldLayout == i.newLayout) {
                    if (p.layout != i.oldLayout) complain(nameOf(*i.image, l, k) + " is not in the layout a barrier says");
                    p.known.barrier(b.from, w, b.to, s);
                    continue;
                }
                if (i.oldLayout != VK_IMAGE_LAYOUT_UNDEFINED && i.oldLayout != p.layout) complain(nameOf(*i.image, l, k) + " is in layout " + n(p.layout) + ", and moved from " + n(i.oldLayout));
                p.known.moved(b.from, w, b.to, s, nameOf(*i.image, l, k));
                if (i.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
                    for (uint32_t z = 0; z < planesOf(*i.image, l); z++) spoil(*i.image, all, l, i.image->is.imageType == VK_IMAGE_TYPE_3D ? z : k);
                }
                p.layout = i.newLayout;
            }
        }
    }
    if ((written & ~accessOf(b.from)) || (seen & ~accessOf(b.to))) complain("a barrier for an access its stages do not make");
    for (const VkImage i : images()) {
        for (VkImage_T::Part& p : i->parts) {
            if (named.count(&p) == 0) p.known.barrier(b.from, written, b.to, seen);
        }
    }
    for (const VkDeviceMemory m : memories()) m->known.barrier(b.from, written, b.to, seen);
}

// --- what a stage is given ---------------------------------------------------------------------------------------------------------------------------

using Now = VkCommandBuffer_T::Now;

bool alike(const VkDescriptorSetLayout_T& a, const VkDescriptorSetLayout_T& b) {
    return std::equal(a.bindings.begin(), a.bindings.end(), b.bindings.begin(), b.bindings.end(), [](const auto& x, const auto& y) {
        return x.binding == y.binding && x.descriptorType == y.descriptorType && x.descriptorCount == y.descriptorCount && x.stageFlags == y.stageFlags;
    });
}
bool alikeTo(const VkPipelineLayout_T& a, const VkPipelineLayout_T& b, uint32_t set) {
    if (a.sets.size() <= set || b.sets.size() <= set) return false;
    for (uint32_t i = 0; i <= set; i++) {
        if (!alike(*a.sets[i], *b.sets[i])) return false;
    }
    return std::equal(a.pushes.begin(), a.pushes.end(), b.pushes.begin(), b.pushes.end(), [](const auto& x, const auto& y) { return x.stageFlags == y.stageFlags && x.offset == y.offset && x.size == y.size; });
}

struct Given {
    Bindings stage[2];
    std::vector<std::shared_ptr<Texture>> kept;
};
// PASS: the views a pass draws into, for an input attachment to be one of
bool give(const Now& now, uint32_t point, const VkPipeline_T& p, const Buffer& push, uint64_t pushAt, const std::vector<VkImageView>* colors, Given* out) {
    for (Bindings& b : out->stage) {
        b.buffers.resize(32), b.textures.resize(kMaxTextureSlots), b.samplers.resize(kMaxTextureSlots);
        b.buffers[kPushBlock] = {&push, pushAt};
    }
    if (p.pushes && !now.pushed) complain("push constants read that were never said");
    for (const VkShaderModule_T::Binding& b : p.bindings) {
        const auto& at = now.sets[point][b.set];
        if (at.set == VK_NULL_HANDLE || !isLive(at.set)) return complain("nothing bound as set " + n(b.set)), false;
        if (!alikeTo(at.layout, p.layout, b.set)) return complain("set " + n(b.set) + " bound for a pipeline laid out otherwise"), false;
        const auto found = at.set->bound.find(b.binding);
        if (found == at.set->bound.end()) return complain("binding " + n(b.binding) + " of set " + n(b.set) + " was never written"), false;
        const VkDescriptorSet_T::Bound& x = found->second;
        const VkPipelineStageFlags stage = point == 1 ? kCs : b.set < 2 ? kVs : kFs;
        Bindings& to = out->stage[b.set / 2];
        if (b.set % 2 == 0) {
            const bool uniform = b.binding < kDeviceBuffers;
            const Bytes m = bytesOf(x.buffer.buffer, x.buffer.offset, x.buffer.range, uniform ? VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT : VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, stage,
                                    (uniform ? VK_ACCESS_UNIFORM_READ_BIT : VK_ACCESS_SHADER_READ_BIT) | (b.writes ? VK_ACCESS_SHADER_WRITE_BIT : 0), "a shader's buffer");
            if (m.at == nullptr) return false;
            Binding& slot = to.buffers[b.binding % 32];
            if (slot.buffer != nullptr && (slot.buffer != m.memory->buffer.get() || slot.offset != m.offset)) complain("one buffer of Metal's in two places");
            slot = {m.memory->buffer.get(), m.offset};
        } else if (b.binding >= kInputAttachments) {
            const uint32_t c = b.binding - kInputAttachments;
            if (colors == nullptr || c >= colors->size() || (*colors)[c] != x.image.imageView) complain("an input attachment that is not the pass's colour " + n(c));
        } else if (b.binding >= kSamplers) {
            if (!isLive(x.image.sampler)) return complain("no sampler"), false;
            to.samplers[b.binding - kSamplers] = &x.image.sampler->sampler;
        } else {
            const VkImageView v = x.image.imageView;
            if (!isLive(v)) return complain("no view"), false;
            const bool stored = b.binding >= kStorageImages;
            if ((v->usage & (stored ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT)) == 0) complain("a view bound that is not for it");
            if (stored ? x.image.imageLayout != VK_IMAGE_LAYOUT_GENERAL : x.image.imageLayout != VK_IMAGE_LAYOUT_GENERAL && x.image.imageLayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                complain("a view bound in a layout that is not for it");
            }
            const VkImageSubresourceRange& r = v->is.subresourceRange;
            const bool deep = v->image->is.imageType == VK_IMAGE_TYPE_3D;
            for (uint32_t l = r.baseMipLevel; l < r.baseMipLevel + r.levelCount; l++) {
                for (uint32_t k = deep ? 0 : r.baseArrayLayer; k < (deep ? 1 : r.baseArrayLayer + r.layerCount); k++) {
                    if (VkImage_T::Part* part = partOf(v->image, l, k, x.image.imageLayout, "a shader's image")) {
                        part->known.use({stage, VK_ACCESS_SHADER_READ_BIT | (b.writes ? VK_ACCESS_SHADER_WRITE_BIT : 0u)}, gCommand, nameOf(*v->image, l, k));
                    }
                }
            }
            to.textures[b.binding % kStorageImages] = v->texture.get();
        }
    }
    return true;
}

void take(const Now& now, uint32_t point) {
    for (const auto& s : now.sets[point]) {
        if (s.set != VK_NULL_HANDLE) s.set->taken = true;
    }
}

// --- a dispatch ----------------------------------------------------------------------------------------------------------------------------------------

void dispatch(const Now& now, const uint32_t* groups, VkBuffer args, uint64_t argsAt) {
    const VkPipeline p = now.pipelines[1];
    if (!isLive(p) || p->point != VK_PIPELINE_BIND_POINT_COMPUTE) return complain("a dispatch with no pipeline");
    std::string why;
    const auto push = newBuffer(gpu(), sizeof now.push, &why);
    memcpy(push->contents(), now.push, sizeof now.push);
    Given given;
    if (!give(now, 1, *p, *push, 0, nullptr, &given)) return;
    Bytes from;
    if (args != VK_NULL_HANDLE && (from = bytesOf(args, argsAt, 12, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, kIndirect, VK_ACCESS_INDIRECT_COMMAND_READ_BIT, "a dispatch's arguments")).at == nullptr) return;
    if (groups != nullptr && (groups[0] == 0 || groups[1] == 0 || groups[2] == 0)) return;
    cpu::Recorder r;
    if (!r.dispatch(p->stages[0]->stage.k, groups, from.memory != nullptr ? from.memory->buffer.get() : nullptr, from.offset, p->local, given.stage[0], &why)) return complain("a dispatch: " + why);
    r.run();
}

// --- a pass -------------------------------------------------------------------------------------------------------------------------------------------------

using Pass = VkCommandBuffer_T::Pass;
using Item = VkCommandBuffer_T::PassItem;

LoadAction loadOf(VkAttachmentLoadOp o) { return o == VK_ATTACHMENT_LOAD_OP_CLEAR ? LoadAction::kClear : o == VK_ATTACHMENT_LOAD_OP_LOAD ? LoadAction::kLoad : LoadAction::kDontCare; }

void drawOne(const Item& item, const Pass& at, RenderPass* pass, const std::vector<VkImageView>& colors, const Buffer& pushes, uint64_t pushAt, bool* undrawn, cpu::Recorder* r) {
    const Now& now = item.now;
    if (now.pool != VK_NULL_HANDLE) {
        if (now.pool->state[now.query] != 1) complain("a count begun that was not reset");
        now.pool->state[now.query] = 2;
    }
    const VkPipeline p = now.pipelines[0];
    if (!isLive(p) || p->point != VK_PIPELINE_BIND_POINT_GRAPHICS) return complain("a draw with no pipeline");
    if (!p->pass.serves(*at.pass)) return complain("a draw with a pipeline made for another pass");
    if (now.given != 31) return complain("a draw without its viewport, scissor, bias, blend colour or stencil reference");
    Given given;
    if (!give(now, 0, *p, pushes, pushAt, &colors, &given)) return;
    Draw d = p->draw;
    for (uint32_t i = 0; i < 32; i++) {
        if ((p->vertexBuffers >> i & 1) == 0) continue;
        const auto& v = now.vertices[i];
        if (v.buffer == VK_NULL_HANDLE) return complain("a draw with nothing as vertex buffer " + n(i));
        const Bytes m = bytesOf(v.buffer, v.offset, 0, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, kInput, VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT, "vertices");
        if (m.at == nullptr) return;
        m.memory->known.use({kInput, VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT, m.offset, ~0ull}, gCommand, "vertices");
        given.stage[0].buffers[p->vertexSlots[i]] = {m.memory->buffer.get(), m.offset};
    }
    if (item.indexed) {
        const uint32_t size = now.indexType == VK_INDEX_TYPE_UINT16 ? 2 : 4;
        if (now.indices.buffer == VK_NULL_HANDLE || now.indices.offset % size != 0) return complain("a draw with no indices");
        const uint64_t first = now.indices.offset + uint64_t(item.first) * size;
        const Bytes m = bytesOf(now.indices.buffer, first, uint64_t(item.count) * size, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, kInput, VK_ACCESS_INDEX_READ_BIT, "indices");
        if (m.at == nullptr) return;
        d.indexBuffer = m.memory->buffer.get(), d.indexOffset = m.offset, d.indexType = size == 2 ? 0 : 1;
    }
    if (item.arguments != VK_NULL_HANDLE) {
        const Bytes m = bytesOf(item.arguments, item.argumentsAt, item.indexed ? 20 : 16, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, kIndirect, VK_ACCESS_INDIRECT_COMMAND_READ_BIT, "a draw's arguments");
        if (m.at == nullptr) return;
        d.indirect = m.memory->buffer.get(), d.indirectOffset = m.offset;
    } else {
        if (item.count == 0 || item.instances == 0) return;
        d.vertexCount = item.count, d.instanceCount = item.instances, d.vertexStart = item.first, d.baseVertex = item.baseVertex, d.baseInstance = item.firstInstance;
    }
    const VkViewport& v = now.viewport;
    if (!(v.height < 0)) complain("a viewport that is not turned over");
    if (v.minDepth < 0 || v.minDepth > 1 || v.maxDepth < 0 || v.maxDepth > 1) complain("a viewport of depths beyond 0 and 1");
    d.viewport = {v.x, double(v.y) + v.height, v.width, -double(v.height), v.minDepth, v.maxDepth};
    d.scissor = {uint32_t(now.scissor.offset.x), uint32_t(now.scissor.offset.y), now.scissor.extent.width, now.scissor.extent.height};
    if (now.scissor.offset.x < 0 || now.scissor.offset.y < 0) return complain("a scissor that begins before its pass");
    Program program = p->program;
    if (d.scissor.width == 0 || d.scissor.height == 0) d.scissor = {}, program.rasterizes = false;   // (the engine's nothing is everything)
    d.bias = d.bias.constant != 0 ? DepthBias{now.bias[0], now.bias[2], now.bias[1]} : DepthBias{};
    memcpy(d.blendColor, now.blend, sizeof d.blendColor);
    d.stencil.frontReference = now.reference[0], d.stencil.backReference = now.reference[1];
    if (now.pool != VK_NULL_HANDLE) {
        d.visibility = now.pool->counts.get(), d.visibilityMode = 2, d.visibilityOffset = 8 * now.query, d.visibilityReset = true;
    }
    std::string why;
    bool opened;
    if (!r->draw(program, *pass, d, given.stage[0], given.stage[1], &opened, &why)) return cannot("a draw: " + why);
    // (the next one finds what this one drew)
    *undrawn = false;
    pass->load = LoadAction::kLoad;
    for (ColorAttachment& c : pass->more) c.load = LoadAction::kLoad;
    pass->depthLoad = pass->stencilLoad = LoadAction::kLoad;
}

void run(const Pass& at) {
    const VkRenderPass_T& kind = *at.pass;
    if (!isLive(at.pass) || !isLive(at.frame)) return complain("a pass with no pass or no framebuffer");
    if (!at.frame->pass.serves(kind)) complain("a framebuffer made for another pass");
    if (at.area.offset.x != 0 || at.area.offset.y != 0 || at.area.extent.width != at.frame->width || at.area.extent.height != at.frame->height) complain("a pass over a part of its framebuffer");
    const std::vector<VkImageView>& views = at.frame->views;
    struct Used {
        VkImageView view;
        const VkAttachmentDescription* is;
        VkImageAspectFlags aspects;
        uint32_t level, slice;
    };
    std::vector<Used> used;
    auto use = [&](const VkAttachmentReference& r, bool depth, bool loads) {
        const VkImageView v = views[r.attachment];
        const VkAttachmentDescription& a = kind.attachments[r.attachment];
        const VkImageSubresourceRange& s = v->is.subresourceRange;
        const bool deep = v->image->is.imageType == VK_IMAGE_TYPE_3D;
        const uint32_t layer = deep ? 0 : s.baseArrayLayer;
        if (VkImage_T::Part* p = partOf(v->image, s.baseMipLevel, layer, r.layout, "an attachment")) {
            const std::string what = nameOf(*v->image, s.baseMipLevel, layer) + " drawn into";
            if (depth) {
                for (const auto stage : {kEarly, kLate}) p->known.use({stage, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT}, gCommand, what);
            } else {
                p->known.use({kColor, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | (loads ? VK_ACCESS_COLOR_ATTACHMENT_READ_BIT : 0u)}, gCommand, what);
            }
        }
        const VkImageAspectFlags aspects = !depth ? VK_IMAGE_ASPECT_COLOR_BIT : a.format == VK_FORMAT_D32_SFLOAT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        used.push_back({v, &a, aspects, s.baseMipLevel, s.baseArrayLayer});
        return v;
    };
    RenderPass pass;
    pass.load = LoadAction::kDontCare;
    std::vector<VkImageView> colors(kMaxColorOutputs, VK_NULL_HANDLE);
    for (uint32_t c = 0; c < kind.colors.size(); c++) {
        const VkAttachmentReference& r = kind.colors[c];
        if (r.attachment == VK_ATTACHMENT_UNUSED) continue;
        const VkAttachmentDescription& a = kind.attachments[r.attachment];
        colors[c] = use(r, false, true);
        ColorAttachment to;
        to.texture = colors[c]->texture.get(), to.level = used.back().level, to.slice = used.back().slice;
        to.load = loadOf(a.loadOp), to.store = StoreAction::kStore;
        const uint8_t element = to.texture->info().element;
        for (uint32_t k = 0; k < 4 && r.attachment < at.clears.size(); k++) {
            const VkClearColorValue& v = at.clears[r.attachment].color;
            to.clearColor[k] = element == kElemUint ? double(v.uint32[k]) : element == kElemInt ? double(v.int32[k]) : double(v.float32[k]);
        }
        if (c < kind.resolves.size() && kind.resolves[c].attachment != VK_ATTACHMENT_UNUSED) {
            const VkImageView into = use(kind.resolves[c], false, false);
            to.resolve = into->texture.get(), to.resolveLevel = used.back().level, to.resolveSlice = used.back().slice;
        }
        if (c > 0) {
            pass.more[c - 1] = to;
            continue;
        }
        pass.color0 = to.texture, pass.level = to.level, pass.slice = to.slice, pass.load = to.load, pass.store = to.store;
        memcpy(pass.clearColor, to.clearColor, sizeof pass.clearColor);
        pass.resolve = to.resolve, pass.resolveLevel = to.resolveLevel, pass.resolveSlice = to.resolveSlice;
    }
    if (kind.depth.attachment != VK_ATTACHMENT_UNUSED) {
        const VkImageView v = use(kind.depth, true, true);
        const VkAttachmentDescription& a = *used.back().is;
        pass.depth = v->texture.get(), pass.depthLevel = used.back().level, pass.depthSlice = used.back().slice;
        pass.depthLoad = loadOf(a.loadOp), pass.depthStore = StoreAction::kStore;
        const VkClearDepthStencilValue c = kind.depth.attachment < at.clears.size() ? at.clears[kind.depth.attachment].depthStencil : VkClearDepthStencilValue{};
        pass.clearDepth = c.depth;
        if (used.back().aspects & VK_IMAGE_ASPECT_STENCIL_BIT) {
            pass.stencil = pass.depth, pass.stencilLoad = loadOf(a.stencilLoadOp), pass.stencilStore = StoreAction::kStore;
            pass.clearStencil = c.stencil;
        }
    }
    const uint32_t w = at.area.extent.width, h = at.area.extent.height;
    pass.width = w, pass.height = h;
    auto forget = [&](bool atEnd) {
        for (const Used& u : used) {
            const bool stencil = u.aspects & VK_IMAGE_ASPECT_STENCIL_BIT;
            VkImageAspectFlags gone = 0;
            if (atEnd ? u.is->storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE : u.is->loadOp == VK_ATTACHMENT_LOAD_OP_DONT_CARE) gone |= u.aspects & ~VK_IMAGE_ASPECT_STENCIL_BIT;
            if (stencil && (atEnd ? u.is->stencilStoreOp == VK_ATTACHMENT_STORE_OP_DONT_CARE : u.is->stencilLoadOp == VK_ATTACHMENT_LOAD_OP_DONT_CARE)) gone |= VK_IMAGE_ASPECT_STENCIL_BIT;
            spoil(*u.view->image, gone, u.level, u.slice, w, h);
        }
    };
    forget(false);
    cpu::Recorder r;
    std::string why;
    const auto pushes = newBuffer(gpu(), std::max<size_t>(1, at.items.size()) * 256, &why);
    bool undrawn = true, settled = true;
    for (size_t i = 0; i < at.items.size(); i++) {
        const Item& item = at.items[i];
        if (item.barrier) {
            if (!kind.waitsForItself) complain("a barrier in a pass that has no dependency on itself");
            settled = true;
            continue;
        }
        const VkPipeline p = item.now.pipelines[0];
        const bool fetches = isLive(p) && std::any_of(p->bindings.begin(), p->bindings.end(), [](const auto& b) { return b.set == 3 && b.binding >= kInputAttachments; });
        if (fetches && !settled) complain("a draw that reads what was drawn, with no barrier after it");
        settled = false;
        memcpy(static_cast<uint8_t*>(pushes->contents()) + 256 * i, item.now.push, sizeof item.now.push);
        drawOne(item, at, &pass, colors, *pushes, 256 * i, &undrawn, &r);
    }
    if (undrawn && !r.clear(pass, &why)) cannot("a pass: " + why);
    r.run();
    forget(true);
}

// --- copies ------------------------------------------------------------------------------------------------------------------------------------------------------

struct Region {
    uint32_t width, height;   // in blocks
    uint8_t* at;
};
bool regionOf(const Rows& r, VkOffset3D o, VkExtent3D e, Region* out) {
    const uint32_t x = uint32_t(o.x), y = uint32_t(o.y);
    if (o.x < 0 || o.y < 0 || e.width == 0 || e.height == 0 || uint64_t(x) + e.width > r.width || uint64_t(y) + e.height > r.height) return false;
    if (x % r.blockW != 0 || y % r.blockH != 0 || (e.width % r.blockW != 0 && x + e.width != r.width) || (e.height % r.blockH != 0 && y + e.height != r.height)) return false;
    *out = {(e.width + r.blockW - 1) / r.blockW, (e.height + r.blockH - 1) / r.blockH, r.at + y / r.blockH * r.pitch + uint64_t(x / r.blockW) * r.bytes};
    return true;
}
uint32_t sliceOf(const VkImage_T& i, uint32_t layer, int32_t z) { return i.is.imageType == VK_IMAGE_TYPE_3D ? uint32_t(z) : layer; }

void copyRows(VkBuffer b, VkImage i, VkImageLayout layout, const VkBufferImageCopy& c, bool up) {
    const char* what = up ? "rows into an image" : "rows out of an image";
    const VkImageSubresourceLayers& s = c.imageSubresource;
    VkImage_T::Part* p = partOf(i, s.mipLevel, s.baseArrayLayer, layout, what);
    if (p == nullptr) return;
    if ((i->is.usage & (up ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) == 0) complain(std::string(what) + " that was not made for it");
    if (s.layerCount != 1 || c.imageExtent.depth != 1 || uint32_t(c.imageOffset.z) >= planesOf(*i, s.mipLevel)) return complain(std::string(what) + ": this driver copies one slice at a time");
    p->known.use({kTransfer, up ? VkAccessFlags(VK_ACCESS_TRANSFER_WRITE_BIT) : VkAccessFlags(VK_ACCESS_TRANSFER_READ_BIT)}, gCommand, what);
    const Rows r = rowsOf(*i, s.aspectMask, s.mipLevel, sliceOf(*i, s.baseArrayLayer, c.imageOffset.z));
    Region to;
    if (!regionOf(r, c.imageOffset, c.imageExtent, &to)) return complain(std::string(what) + ": a region that is none of it");
    const uint64_t length = c.bufferRowLength != 0 ? c.bufferRowLength : c.imageExtent.width;
    if (length < c.imageExtent.width || c.bufferOffset % r.bytes != 0 || (s.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT && c.bufferOffset % 4 != 0) || length % r.blockW != 0) complain(std::string(what) + ": at offset " + n(c.bufferOffset) + ", " + n(length) + " texels apart");
    const uint64_t pitch = (length + r.blockW - 1) / r.blockW * r.bytes, row = uint64_t(to.width) * r.bytes;
    const Bytes m = bytesOf(b, c.bufferOffset, (to.height - 1) * pitch + row, up ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : VK_BUFFER_USAGE_TRANSFER_DST_BIT, kTransfer,
                            up ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT, what);
    if (m.at == nullptr) return;
    for (uint32_t y = 0; y < to.height; y++) {
        uint8_t *image = to.at + y * r.pitch, *rows = m.at + y * pitch;
        memcpy(up ? image : rows, up ? rows : image, size_t(row));
    }
}

struct Two {
    VkImage from, to;
    VkImageLayout fromLayout, toLayout;
};
bool useTwo(const Two& t, const VkImageSubresourceLayers& a, const VkImageSubresourceLayers& b, const char* what) {
    VkImage_T::Part *p = partOf(t.from, a.mipLevel, a.baseArrayLayer, t.fromLayout, what), *q = partOf(t.to, b.mipLevel, b.baseArrayLayer, t.toLayout, what);
    if (p == nullptr || q == nullptr) return false;
    if (a.layerCount != 1 || b.layerCount != 1 || a.aspectMask != b.aspectMask) return complain(std::string(what) + ": of more layers than one, or other aspects"), false;
    if (!(t.from->is.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || !(t.to->is.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) complain(std::string(what) + ": an image that was not made for it");
    p->known.use({kTransfer, VK_ACCESS_TRANSFER_READ_BIT}, gCommand, what);
    q->known.use({kTransfer, VK_ACCESS_TRANSFER_WRITE_BIT}, gCommand, what);
    return true;
}
void copyImage(const Two& t, const VkImageCopy& c) {
    if (!useTwo(t, c.srcSubresource, c.dstSubresource, "a copy")) return;
    for (const VkImageAspectFlags a : {VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_ASPECT_STENCIL_BIT}) {
        if ((c.srcSubresource.aspectMask & a) == 0) continue;
        const Rows from = rowsOf(*t.from, a, c.srcSubresource.mipLevel, sliceOf(*t.from, c.srcSubresource.baseArrayLayer, c.srcOffset.z));
        const Rows to = rowsOf(*t.to, a, c.dstSubresource.mipLevel, sliceOf(*t.to, c.dstSubresource.baseArrayLayer, c.dstOffset.z));
        Region x, y;
        if (from.bytes != to.bytes || from.blockW != to.blockW || from.blockH != to.blockH || t.from->is.samples != t.to->is.samples || !regionOf(from, c.srcOffset, c.extent, &x) ||
            !regionOf(to, c.dstOffset, c.extent, &y)) {
            return complain("a copy between images it does not fit");
        }
        if (from.at == to.at && c.srcOffset.x < c.dstOffset.x + int32_t(c.extent.width) && c.dstOffset.x < c.srcOffset.x + int32_t(c.extent.width) &&
            c.srcOffset.y < c.dstOffset.y + int32_t(c.extent.height) && c.dstOffset.y < c.srcOffset.y + int32_t(c.extent.height)) {
            complain("a copy of a region onto itself");
        }
        for (uint32_t k = 0; k < x.height; k++) memmove(y.at + k * to.pitch, x.at + k * from.pitch, size_t(x.width) * from.bytes);
    }
}
void blit(const Two& t, const VkImageSubresourceLayers& a, const VkOffset3D* from, const VkImageSubresourceLayers& b, const VkOffset3D* to, bool linear, const char* what) {
    if (!useTwo(t, a, b, what)) return;
    // (one that runs backwards is a mirror)
    bool across = false, down = false;
    auto rect = [&](const VkImage_T& i, const VkImageSubresourceLayers& s, const VkOffset3D* o) {
        across ^= o[1].x < o[0].x, down ^= o[1].y < o[0].y;
        const auto [x0, x1] = std::minmax(o[0].x, o[1].x);
        const auto [y0, y1] = std::minmax(o[0].y, o[1].y);
        return render::BlitRect{uint32_t(x0), uint32_t(y0), uint32_t(x1 - x0), uint32_t(y1 - y0), sliceOf(i, s.baseArrayLayer, o[0].z)};
    };
    const render::BlitRect source = rect(*t.from, a, from), target = rect(*t.to, b, to);
    cpu::Recorder r;
    std::string why;
    if (!r.blit(*t.from->texture, a.mipLevel, source, *t.to->texture, b.mipLevel, target, linear, across && down ? 2 : across ? 4 : down ? 5 : 0, &why)) complain(std::string(what) + ": " + why);
    r.run();
}

// --- the commands ------------------------------------------------------------------------------------------------------------------------------------------------------

VkCommandBuffer gSubmitted = nullptr;

template <typename F>
void put(VkCommandBuffer c, bool inPass, F&& f) {
    if (c->state != VkCommandBuffer_T::kRecording) complain("a command outside of recording");
    if ((c->pass != nullptr) != inPass) complain(inPass ? "a draw outside a pass" : "a command that has no place in a pass");
    c->commands.push_back(std::forward<F>(f));
}
void draw(VkCommandBuffer c, Item i) {
    if (c->pass == nullptr) return complain("a draw outside a pass");
    take(c->now, 0);
    i.now = c->now;
    c->pass->items.push_back(std::move(i));
}

VKAPI_ATTR VkResult VKAPI_CALL beginCommandBuffer(VkCommandBuffer c, const VkCommandBufferBeginInfo*) {
    if (c->state != VkCommandBuffer_T::kFresh) complain("a command buffer begun again without being reset");
    return c->state = VkCommandBuffer_T::kRecording, VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL endCommandBuffer(VkCommandBuffer c) {
    if (c->state != VkCommandBuffer_T::kRecording || c->pass != nullptr) complain("a command buffer ended in the middle");
    return c->state = VkCommandBuffer_T::kReady, VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL queueSubmit(VkQueue, uint32_t count, const VkSubmitInfo* s, VkFence f) {
    if (count != 1 || s->commandBufferCount != 1 || gSubmitted != nullptr) complain("more submitted than this driver takes");
    if (s->pCommandBuffers[0]->state != VkCommandBuffer_T::kReady) complain("a command buffer submitted that is not ready");
    if (f == VK_NULL_HANDLE || f->signalled) complain("a fence that is none, or was not reset");
    gSubmitted = s->pCommandBuffers[0];
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL deviceWaitIdle(VkDevice) {
    if (gSubmitted == nullptr) return VK_SUCCESS;
    for (const auto& go : gSubmitted->commands) {
        gCommand++;
        go();
    }
    gSubmitted->state = VkCommandBuffer_T::kGone;
    gSubmitted = nullptr;
    for (const VkDeviceMemory m : memories()) {
        if (m->type != 0 && !m->known.shown()) complain("memory written and not made visible to the processor");
    }
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL waitForFences(VkDevice d, uint32_t count, const VkFence* f, VkBool32, uint64_t) {
    if (count != 1 || (gSubmitted == nullptr && !f[0]->signalled)) complain("a wait for a fence nothing was submitted with");
    if (hangs()) return VK_TIMEOUT;
    deviceWaitIdle(d);
    return f[0]->signalled = true, VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL cmdPipelineBarrier(VkCommandBuffer c, VkPipelineStageFlags from, VkPipelineStageFlags to, VkDependencyFlags flags, uint32_t memories, const VkMemoryBarrier* m,
                                              uint32_t buffers, const VkBufferMemoryBarrier*, uint32_t images, const VkImageMemoryBarrier* i) {
    if (from == 0 || to == 0) complain("a barrier of no stage");
    if (buffers != 0) complain("this driver knows no barrier of a buffer alone");
    if (c->pass != nullptr) {
        if (images != 0 || memories != 1 || from != kColor || to != kFs || flags != VK_DEPENDENCY_BY_REGION_BIT || m->srcAccessMask != VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT ||
            m->dstAccessMask != VK_ACCESS_INPUT_ATTACHMENT_READ_BIT) {
            complain("a barrier in a pass that is not one from its colours to its fragments");
        }
        Item item;
        item.barrier = true;
        c->pass->items.push_back(item);
        return;
    }
    put(c, false, [b = Barrier{from, to, {m, m + memories}, {i, i + images}}] { run(b); });
}
VKAPI_ATTR void VKAPI_CALL cmdBeginRenderPass(VkCommandBuffer c, const VkRenderPassBeginInfo* b, VkSubpassContents) {
    if (c->pass != nullptr) complain("a pass in a pass");
    c->pass = std::make_shared<Pass>(Pass{b->renderPass, b->framebuffer, b->renderArea, {b->pClearValues, b->pClearValues + b->clearValueCount}, {}});
}
VKAPI_ATTR void VKAPI_CALL cmdEndRenderPass(VkCommandBuffer c) {
    if (c->pass == nullptr) return complain("a pass ended that was not begun");
    put(c, true, [p = c->pass] { run(*p); });
    c->pass = nullptr;
}
VKAPI_ATTR void VKAPI_CALL cmdBindPipeline(VkCommandBuffer c, VkPipelineBindPoint point, VkPipeline p) { c->now.pipelines[point] = p; }
VKAPI_ATTR void VKAPI_CALL cmdBindDescriptorSets(VkCommandBuffer c, VkPipelineBindPoint point, VkPipelineLayout l, uint32_t first, uint32_t count, const VkDescriptorSet* s, uint32_t dynamic,
                                                 const uint32_t*) {
    if (dynamic != 0 || first + count > 4 || first + count > l->sets.size()) return complain("sets bound where there are none");
    auto& sets = c->now.sets[point];
    for (uint32_t i = 0; i < count; i++) {
        if (!isLive(s[i]) || !alike(s[i]->layout, *l->sets[first + i])) complain("a set bound as another");
        sets[first + i] = {s[i], *l};
    }
    // (those whose layouts below are now others are gone, and all after them)
    for (uint32_t i = 0; i < 4; i++) {
        if ((i < first && sets[i].set != VK_NULL_HANDLE && !alikeTo(sets[i].layout, *l, i)) || (i >= first + count && sets[i].set != VK_NULL_HANDLE && !alikeTo(sets[i].layout, *l, first + count - 1))) sets[i] = {};
    }
}
VKAPI_ATTR void VKAPI_CALL cmdBindVertexBuffers(VkCommandBuffer c, uint32_t first, uint32_t count, const VkBuffer* b, const VkDeviceSize* o) {
    if (first + count > 32) return complain("a vertex buffer past the last");
    for (uint32_t i = 0; i < count; i++) c->now.vertices[first + i].buffer = b[i], c->now.vertices[first + i].offset = o[i];
}
VKAPI_ATTR void VKAPI_CALL cmdBindIndexBuffer(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, VkIndexType t) { c->now.indices.buffer = b, c->now.indices.offset = o, c->now.indexType = t; }
VKAPI_ATTR void VKAPI_CALL cmdPushConstants(VkCommandBuffer c, VkPipelineLayout l, VkShaderStageFlags stages, uint32_t at, uint32_t bytes, const void* v) {
    const bool fits = std::any_of(l->pushes.begin(), l->pushes.end(), [&](const VkPushConstantRange& r) { return r.stageFlags == stages && at >= r.offset && at + bytes <= r.offset + r.size; });
    if (!fits || at % 4 != 0 || bytes % 4 != 0 || at + bytes > 128) return complain("push constants outside their range");
    memcpy(reinterpret_cast<uint8_t*>(c->now.push) + at, v, bytes);
    c->now.pushed = true;
}
VKAPI_ATTR void VKAPI_CALL cmdSetViewport(VkCommandBuffer c, uint32_t, uint32_t, const VkViewport* v) { c->now.viewport = *v, c->now.given |= 1; }
VKAPI_ATTR void VKAPI_CALL cmdSetScissor(VkCommandBuffer c, uint32_t, uint32_t, const VkRect2D* s) { c->now.scissor = *s, c->now.given |= 2; }
VKAPI_ATTR void VKAPI_CALL cmdSetDepthBias(VkCommandBuffer c, float constant, float clamp, float slope) { c->now.bias[0] = constant, c->now.bias[1] = clamp, c->now.bias[2] = slope, c->now.given |= 4; }
VKAPI_ATTR void VKAPI_CALL cmdSetBlendConstants(VkCommandBuffer c, const float v[4]) { memcpy(c->now.blend, v, 16), c->now.given |= 8; }
VKAPI_ATTR void VKAPI_CALL cmdSetStencilReference(VkCommandBuffer c, VkStencilFaceFlags faces, uint32_t v) {
    if (faces & VK_STENCIL_FACE_FRONT_BIT) c->now.reference[0] = v;
    if (faces & VK_STENCIL_FACE_BACK_BIT) c->now.reference[1] = v, c->now.given |= 16;
}
VKAPI_ATTR void VKAPI_CALL cmdDraw(VkCommandBuffer c, uint32_t count, uint32_t instances, uint32_t first, uint32_t firstInstance) {
    Item i;
    i.count = count, i.instances = instances, i.first = first, i.firstInstance = firstInstance;
    draw(c, i);
}
VKAPI_ATTR void VKAPI_CALL cmdDrawIndexed(VkCommandBuffer c, uint32_t count, uint32_t instances, uint32_t first, int32_t base, uint32_t firstInstance) {
    Item i;
    i.indexed = true, i.count = count, i.instances = instances, i.first = first, i.baseVertex = base, i.firstInstance = firstInstance;
    draw(c, i);
}
void drawIndirect(VkCommandBuffer c, VkBuffer b, uint64_t at, uint32_t count, bool indexed) {
    if (count != 1 || at % 4 != 0) complain("this driver draws one set of arguments at a time");
    Item i;
    i.indexed = indexed, i.arguments = b, i.argumentsAt = at;
    draw(c, i);
}
VKAPI_ATTR void VKAPI_CALL cmdDrawIndirect(VkCommandBuffer c, VkBuffer b, VkDeviceSize at, uint32_t count, uint32_t) { drawIndirect(c, b, at, count, false); }
VKAPI_ATTR void VKAPI_CALL cmdDrawIndexedIndirect(VkCommandBuffer c, VkBuffer b, VkDeviceSize at, uint32_t count, uint32_t) { drawIndirect(c, b, at, count, true); }
VKAPI_ATTR void VKAPI_CALL cmdDispatch(VkCommandBuffer c, uint32_t x, uint32_t y, uint32_t z) {
    take(c->now, 1);
    put(c, false, [now = c->now, x, y, z] {
        const uint32_t groups[3] = {x, y, z};
        dispatch(now, groups, VK_NULL_HANDLE, 0);
    });
}
VKAPI_ATTR void VKAPI_CALL cmdDispatchIndirect(VkCommandBuffer c, VkBuffer b, VkDeviceSize at) {
    take(c->now, 1);
    put(c, false, [now = c->now, b, at] { dispatch(now, nullptr, b, at); });
}
VKAPI_ATTR void VKAPI_CALL cmdCopyBuffer(VkCommandBuffer c, VkBuffer from, VkBuffer to, uint32_t count, const VkBufferCopy* r) {
    put(c, false, [from, to, all = std::vector<VkBufferCopy>(r, r + count)] {
        for (const VkBufferCopy& x : all) {
            if (x.size == 0) complain("a copy of nothing");
            const Bytes a = bytesOf(from, x.srcOffset, x.size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, kTransfer, VK_ACCESS_TRANSFER_READ_BIT, "a copy's source");
            const Bytes b = bytesOf(to, x.dstOffset, x.size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, kTransfer, VK_ACCESS_TRANSFER_WRITE_BIT, "a copy's target");
            if (a.at == nullptr || b.at == nullptr) continue;
            if (a.at < b.at + x.size && b.at < a.at + x.size) complain("a copy of bytes onto themselves");
            memmove(b.at, a.at, size_t(x.size));
        }
    });
}
VKAPI_ATTR void VKAPI_CALL cmdFillBuffer(VkCommandBuffer c, VkBuffer b, VkDeviceSize at, VkDeviceSize bytes, uint32_t v) {
    put(c, false, [b, at, bytes, v] {
        if (at % 4 != 0 || bytes % 4 != 0 || bytes == 0) return complain("a fill of what is no words");
        const Bytes m = bytesOf(b, at, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, kTransfer, VK_ACCESS_TRANSFER_WRITE_BIT, "a fill");
        for (uint64_t i = 0; m.at != nullptr && i < bytes; i += 4) memcpy(m.at + i, &v, 4);
    });
}
VKAPI_ATTR void VKAPI_CALL cmdCopyBufferToImage(VkCommandBuffer c, VkBuffer b, VkImage i, VkImageLayout l, uint32_t count, const VkBufferImageCopy* r) {
    put(c, false, [b, i, l, all = std::vector<VkBufferImageCopy>(r, r + count)] {
        for (const VkBufferImageCopy& x : all) copyRows(b, i, l, x, true);
    });
}
VKAPI_ATTR void VKAPI_CALL cmdCopyImageToBuffer(VkCommandBuffer c, VkImage i, VkImageLayout l, VkBuffer b, uint32_t count, const VkBufferImageCopy* r) {
    put(c, false, [b, i, l, all = std::vector<VkBufferImageCopy>(r, r + count)] {
        for (const VkBufferImageCopy& x : all) copyRows(b, i, l, x, false);
    });
}
VKAPI_ATTR void VKAPI_CALL cmdCopyImage(VkCommandBuffer c, VkImage from, VkImageLayout fl, VkImage to, VkImageLayout tl, uint32_t count, const VkImageCopy* r) {
    put(c, false, [t = Two{from, to, fl, tl}, all = std::vector<VkImageCopy>(r, r + count)] {
        for (const VkImageCopy& x : all) copyImage(t, x);
    });
}
VKAPI_ATTR void VKAPI_CALL cmdBlitImage(VkCommandBuffer c, VkImage from, VkImageLayout fl, VkImage to, VkImageLayout tl, uint32_t count, const VkImageBlit* r, VkFilter f) {
    put(c, false, [t = Two{from, to, fl, tl}, all = std::vector<VkImageBlit>(r, r + count), f] {
        for (const VkImageBlit& x : all) blit(t, x.srcSubresource, x.srcOffsets, x.dstSubresource, x.dstOffsets, f == VK_FILTER_LINEAR, "a scaled copy");
    });
}
VKAPI_ATTR void VKAPI_CALL cmdResolveImage(VkCommandBuffer c, VkImage from, VkImageLayout fl, VkImage to, VkImageLayout tl, uint32_t count, const VkImageResolve* r) {
    put(c, false, [t = Two{from, to, fl, tl}, all = std::vector<VkImageResolve>(r, r + count)] {
        for (const VkImageResolve& x : all) {
            const int32_t w = int32_t(x.extent.width), h = int32_t(x.extent.height);
            const VkOffset3D a[2] = {x.srcOffset, {x.srcOffset.x + w, x.srcOffset.y + h, 1}}, b[2] = {x.dstOffset, {x.dstOffset.x + w, x.dstOffset.y + h, 1}};
            if (t.from->is.format != t.to->is.format || t.from->is.samples == 1 || t.to->is.samples != 1) complain("a resolve between images it is not for");
            blit(t, x.srcSubresource, a, x.dstSubresource, b, false, "a resolve");
        }
    });
}
VKAPI_ATTR void VKAPI_CALL cmdClearColorImage(VkCommandBuffer c, VkImage i, VkImageLayout l, const VkClearColorValue* v, uint32_t count, const VkImageSubresourceRange* r) {
    put(c, false, [i, l, v = *v, all = std::vector<VkImageSubresourceRange>(r, r + count)] {
        if ((v.uint32[0] | v.uint32[1] | v.uint32[2] | v.uint32[3]) != 0) complain("this driver clears an image to zeros alone");
        for (const VkImageSubresourceRange& x : all) {
            for (uint32_t level = x.baseMipLevel; level < x.baseMipLevel + x.levelCount; level++) {
                for (uint32_t k = x.baseArrayLayer; k < x.baseArrayLayer + x.layerCount; k++) {
                    VkImage_T::Part* p = partOf(i, level, k, l, "a clear");
                    if (p == nullptr) continue;
                    p->known.use({kTransfer, VK_ACCESS_TRANSFER_WRITE_BIT}, gCommand, "a clear");
                    for (uint32_t z = 0; z < planesOf(*i, level); z++) spoil(*i, VK_IMAGE_ASPECT_COLOR_BIT, level, sliceOf(*i, k, int32_t(z)), ~0u, ~0u, 0);
                }
            }
        }
    });
}
VKAPI_ATTR void VKAPI_CALL cmdResetQueryPool(VkCommandBuffer c, VkQueryPool q, uint32_t first, uint32_t count) {
    put(c, false, [q, first, count] {
        if (!isLive(q) || first + count > q->state.size()) return complain("counts reset that are not there");
        std::fill_n(q->state.begin() + first, count, uint8_t(1));
        memset(static_cast<uint64_t*>(q->counts->contents()) + first, 0, 8 * size_t(count));
    });
}
VKAPI_ATTR void VKAPI_CALL cmdBeginQuery(VkCommandBuffer c, VkQueryPool q, uint32_t k, VkQueryControlFlags) {
    if (c->now.pool != VK_NULL_HANDLE) complain("a count in a count");
    c->now.pool = q, c->now.query = k;
}
VKAPI_ATTR void VKAPI_CALL cmdEndQuery(VkCommandBuffer c, VkQueryPool q, uint32_t k) {
    if (c->now.pool != q || c->now.query != k) complain("a count ended that was not begun");
    c->now.pool = VK_NULL_HANDLE;
}

}  // namespace

const PFN_vkBeginCommandBuffer BeginCommandBuffer = beginCommandBuffer;
const PFN_vkEndCommandBuffer EndCommandBuffer = endCommandBuffer;
const PFN_vkQueueSubmit QueueSubmit = queueSubmit;
void forget() { gSubmitted = nullptr, forgetObjects(); }

const PFN_vkDeviceWaitIdle DeviceWaitIdle = deviceWaitIdle;
const PFN_vkWaitForFences WaitForFences = waitForFences;
#define COMMAND(name) const PFN_vkCmd##name Cmd##name = cmd##name;
COMMAND(PipelineBarrier) COMMAND(BeginRenderPass) COMMAND(EndRenderPass) COMMAND(BindPipeline) COMMAND(BindDescriptorSets) COMMAND(BindVertexBuffers) COMMAND(BindIndexBuffer)
COMMAND(PushConstants) COMMAND(SetViewport) COMMAND(SetScissor) COMMAND(SetDepthBias) COMMAND(SetBlendConstants) COMMAND(SetStencilReference) COMMAND(Draw) COMMAND(DrawIndexed)
COMMAND(DrawIndirect) COMMAND(DrawIndexedIndirect) COMMAND(Dispatch) COMMAND(DispatchIndirect) COMMAND(CopyBuffer) COMMAND(FillBuffer) COMMAND(CopyBufferToImage)
COMMAND(CopyImageToBuffer) COMMAND(CopyImage) COMMAND(BlitImage) COMMAND(ResolveImage) COMMAND(ClearColorImage) COMMAND(ResetQueryPool) COMMAND(BeginQuery) COMMAND(EndQuery)

}  // namespace arcturus::engine::vulkan::test

bool VkRenderPass_T::serves(const VkRenderPass_T& o) const {
    auto same = [&](const VkAttachmentReference& a, const VkAttachmentReference& b) {
        const bool none = a.attachment == VK_ATTACHMENT_UNUSED;
        if (none || b.attachment == VK_ATTACHMENT_UNUSED) return none == (b.attachment == VK_ATTACHMENT_UNUSED);
        const VkAttachmentDescription &x = attachments[a.attachment], &y = o.attachments[b.attachment];
        return x.format == y.format && x.samples == y.samples;
    };
    auto all = [&](const std::vector<VkAttachmentReference>& a, const std::vector<VkAttachmentReference>& b) {
        for (size_t i = 0; i < std::max(a.size(), b.size()); i++) {
            constexpr VkAttachmentReference kNone{VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED};
            if (!same(i < a.size() ? a[i] : kNone, i < b.size() ? b[i] : kNone)) return false;
        }
        return true;
    };
    // (a pass of one subpass: its resolves do not count)
    return all(colors, o.colors) && all(inputs, o.inputs) && same(depth, o.depth) && waitsForItself == o.waitsForItself;
}
#endif
